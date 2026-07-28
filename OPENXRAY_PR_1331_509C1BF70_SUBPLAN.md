# OpenXRay PR #1331 Commit `509c1bf70` Sub-Plan

Commit: `509c1bf707281bb31e108e2e1ed18640c732af73`  
Title: `R4: Parallel sun and rain`

Status: complete locally, with one deferred grass-shadow validation issue.

## Purpose

This is the first upstream commit where command-list recording becomes functional instead of mostly structural. Earlier PR #1331 phases gave render paths explicit `CBackend&` ownership and created DX11 deferred contexts; this commit starts finishing and executing command lists for sun and rain shadow-map work.

The important upstream intent is:

- worker graph contexts can own real DX11 deferred command lists
- sun and rain shadow-map passes can record into non-immediate command lists
- `flush()` submits recorded command lists to the immediate context before accumulation
- accumulation and post-shadow work stay on the immediate command list
- constant buffers become per-context so worker command lists do not share mutable constant buffer contents
- render-target width/height becomes per-command-list state
- RT/DS array slices are used for sun cascades
- UI/font/immediate systems ask for target size through the immediate command list
- backend GPU annotation ownership moves from `CHW` to `CBackend`

## Upstream File Scope

OpenXRay changes these areas in this commit:

- command-list lifetime and context allocation:
  - `D3DXRenderBase.cpp`
  - `D3DXRenderBase.h`
  - `R_Backend.h`
  - `R_Backend_Runtime.cpp`
- per-context constants/resources:
  - `ResourceManager.h`
  - `r_constants.cpp`
  - `r_constants.h`
  - `dx11ConstantBuffer.cpp`
  - `dx11ResourceManager_Resources.cpp`
  - `dx11r_constants.cpp`
  - `dx11R_Backend_Runtime.h`
  - `ComputeShader.cpp`
  - `ComputeShader.h`
- direct DX11 context/annotation ownership:
  - `dx11HW.cpp`
  - `dx11HW.h`
- R4 target state:
  - `r4_rendertarget.h`
  - `r4_rendertarget_u_set_rt.cpp`
  - `r4_rendertarget_accum_direct.cpp`
  - `r4_rendertarget_phase_hdao.cpp`
  - `dx11SH_RT.cpp`
- sun/rain/lights/main render flow:
  - `r2.cpp`
  - `r2.h`
  - `r2_R_calculate.cpp`
  - `r2_R_lights.cpp`
  - `r3_R_rain.cpp`
  - `r3_rendertarget_phase_rain.cpp`
  - `render_phase_sun.cpp`
  - `r2_rendertarget.cpp`
  - `r2_rendertarget_phase_PP.cpp`
- immediate UI/font target-size users:
  - `Render.h`
  - `GameFont.cpp`
  - `HUDCrosshair.cpp`
  - `ui_base.cpp`
- graph/HUD projection cleanup:
  - `r__dsgraph_render.cpp`

## Local Adaptation Notes

Local equivalents differ from OpenXRay naming:

- `D3DXRenderBase` maps to our `dxRenderDeviceRender` plus `CDSGraphManagerPool`/`CRender` ownership.
- OpenXRay `xrRenderDX11` maps mostly to local shared `xrRenderDX10` files for DX10/DX11 backend code, with R4-specific files under `xrRenderPC_R4`.
- `RCache` is already a compatibility route to the immediate backend in this port stage.
- Earlier local phases intentionally kept `r2_mt_render` from spawning worker draw tasks because command-list submission and per-context resource isolation were not ready.

Important guard rules:

- Real deferred-context submission is R4/DX11-only.
- R1/R2/R3 should keep immediate behavior and should not see DX11 deferred context requirements.
- Do not remove the current serial stability gate until per-context constants, RT dimensions, and slice binding are in place.
- Keep an easy off switch: `r2_mt_render 0` must remain the stable baseline.
- Keep explicit comments where local behavior intentionally differs from upstream's immediate parallel enablement.

## Sub-Phase 1 - Completion Boundary and Safety Gate

Status: complete locally.

Goal: define exactly when this commit is allowed to turn worker draw back on locally.

Tasks:

- [x] Audit current local Phase 4 state:
  - `start_sun_render_task()` is guarded
  - `sync_sun_cascades()` renders inline
  - `sync_rain()` renders inline
  - `flush_sun_cascades()` and `flush_rain()` exist
- [x] Add a phase note that this commit is not complete merely by adding `submit()`.
- [x] Require these prerequisites before enabling worker draw:
  - per-context constant buffers
  - per-context target dimensions
  - sun shadow-map depth array slice binding
  - command-list submit and immediate invalidation
  - R4-only runtime guard
- [x] Preserve serial behavior after each mechanical sub-phase until the final worker-enable slice.

Local result:

- `o.mt_render` still mirrors the `r2_mt_render` cvar on R4, but a comment now documents that it is only a requested worker-render mode until the rest of phase 7 prerequisites are complete.
- `start_sun_render_task()` remains an intentionally disabled lifecycle hook and now lists the concrete prerequisites that must land before removing the early return.
- R4 `sync_rain()` remains inline-only and now carries the same phase 7 safety-boundary comment.
- No behavior changed in this sub-phase; it only prevents accidental worker-draw enablement while later mechanical pieces are being ported.

Validation:

- `rg "start_sun_render_task|sync_sun_cascades|sync_rain|flush_sun_cascades|flush_rain" src/Layers`
- `rg "mt_render" src/Layers/xrRender src/Layers/xrRenderPC_R4`

## Sub-Phase 2 - Backend Submit and Annotation Ownership

Status: complete locally.

Goal: let a non-immediate `CBackend` finish its deferred context and execute it on the immediate context.

Tasks:

- [x] Add or align `CBackend::submit()` for R4/DX11:
  - verify `context_id != CHW::IMM_CTX_ID`
  - call `FinishCommandList(false, &command_list)` on the backend context
  - call `ExecuteCommandList(command_list, false)` on the immediate context
  - release the temporary `ID3D11CommandList`
- [x] Move DX11 annotation ownership to backend command lists:
  - store `ID3DUserDefinedAnnotation* pAnnotation` in `CBackend`
  - query it from `HW.get_context(context_id)` during `CBackend::OnDeviceCreate()`
  - release it during `CBackend::OnDeviceDestroy()`
- [x] Remove or bypass old `CHW::BeginPixEvent` / `CHW::EndPixEvent` style ownership if local code still has it.
- [x] Keep defensive null checks if local debug/runtime combinations can return no annotation interface.

Local note:

- We already pulled `gpu_mark_begin/end` forward during Phase 6 so context-aware PIX wrappers compile. This sub-phase should align that implementation with backend-owned annotation storage rather than leaving it tied only to `HW.pAnnotation`.

Local result:

- `CBackend::submit()` now finishes a non-immediate DX11 context and executes the resulting command list on the immediate context.
- The temporary `ID3D11CommandList` is released after `ExecuteCommandList`, avoiding the leak present in the raw upstream snippet.
- `CBackend` now owns `ID3DUserDefinedAnnotation* pAnnotation`.
- `CBackend::gpu_mark_begin/end` now use the backend-owned annotation pointer and tolerate null annotations.
- `CBackend::OnDeviceCreate()` queries annotations through `HW.get_context(context_id)` and preserves `context_id` across `Invalidate()`, because local `Invalidate()` still resets the backend to the immediate context.
- `CDSGraphManagerPool::on_device_create()` assigns each DX11 graph backend its mapped command context before `OnDeviceCreate()`, so worker annotations query their own D3D context. Graph worker IDs are mapped to D3D worker IDs by subtracting `ContextSunCascade0`; the graph immediate context maps to `CHW::IMM_CTX_ID`.
- `CHW` no longer owns or releases the immediate annotation pointer.
- Worker draw remains disabled by Sub-Phase 1; this only makes backend submission/annotation ownership available for later slices.

Validation:

- `rg "submit\\(|FinishCommandList|ExecuteCommandList" src/Layers`
- `rg "pAnnotation|BeginPixEvent|EndPixEvent|gpu_mark_begin|gpu_mark_end" src/Layers`

## Sub-Phase 3 - Context Allocation Semantics

Status: complete locally.

Goal: distinguish graph contexts that get a deferred command list from graph contexts that intentionally render through the immediate backend.

Tasks:

- [x] Add/adapt `alloc_context(bool alloc_cmd_list = true)` behavior:
  - `true`: graph backend `context_id` maps to the graph/deferred context
  - `false`: graph backend `context_id` stays `CHW::IMM_CTX_ID`
- [x] Ensure allocated graph contexts reset their dsgraph data when acquired, not only when released.
- [x] Ensure `release_context()` no longer clears state before the caller has submitted or consumed the graph.
- [x] Set every backend command list's `context_id` before `OnDeviceCreate()` for R4 worker contexts.
- [x] Document local mapping between `CDSGraphManagerPool::WorkerContextCount` and DX11 context count if shared.

Use cases:

- sun/rain should allocate true worker command lists only after final enablement
- shadowed light batching should use immediate command list allocation where upstream uses `alloc_context(false)`

Local result:

- `CDSGraphManagerPool::allocate_context(..., bool alloc_cmd_list = true)` now exists for both automatic and explicit graph-context allocation.
- Allocation still clears the dsgraph data on acquire, then assigns the command context selected by `alloc_cmd_list`.
- `release_context()` no longer clears the dsgraph context; clearing is now owned by the next acquire or final destroy path, matching the upstream lifecycle where release must not erase a command list before the caller can submit/consume it.
- DX11 graph-worker IDs map to D3D worker IDs by subtracting `ContextSunCascade0`; graph immediate maps to `CHW::IMM_CTX_ID`.
- DX10/non-DX11 renderers always map graph backends to `CHW::IMM_CTX_ID`.
- Current sun, rain, and shadowed-light call sites pass `alloc_cmd_list = false` so existing serial rendering still records through the immediate backend until Sub-Phase 13 enables worker draw deliberately.

Validation:

- `rg "alloc_context\\(" src/Layers`
- `rg "context_id = .*CHW::IMM_CTX_ID|cmd_list.context_id" src/Layers`

## Sub-Phase 4 - Per-Context Constant Buffers

Status: complete locally.

Goal: prevent worker command lists from writing into the same mutable constant buffers as the immediate backend.

Tasks:

- [x] Change DX11 constant buffer registry from one vector to one vector per render context:
  - upstream shape: `v_constant_buffer[R__NUM_CONTEXTS]`
- [x] Change constant table storage from one `m_CBTable` to `m_CBTable[R__NUM_CONTEXTS]`.
- [x] Change `_CreateConstantBuffer` / `_DeleteConstantBuffer` to accept `context_id`.
- [x] During shader reflection parse, create equivalent constant buffers for every context.
- [x] During constant table merge/clear, iterate every context table.
- [x] Update `CBackend::set_Constants()` to use `C->m_CBTable[context_id]`.
- [x] Update `dx11ConstantBuffer` destruction to unregister from every context vector.
- [x] Keep non-DX11 paths unchanged.

Local result:

- DX11 `R_constant_table` now stores `m_CBTable[RenderContext::ContextCount]`; DX10 keeps the previous single `m_CBTable`.
- DX11 resource manager constant-buffer storage now uses `v_constant_buffer[RenderContext::ContextCount]`; DX10 keeps the previous single vector.
- DX11 `_CreateConstantBuffer` / `_DeleteConstantBuffer` now take `context_id` and operate on the matching context vector.
- Shader reflection creates a matching constant buffer entry for every DX11 render context.
- Constant-table copy, merge, and clear now iterate all DX11 context tables.
- `CBackend::set_Constants()` binds buffers from the active backend `context_id`.
- `dx10ConstantBuffer` destruction unregisters from all DX11 context vectors. The DX11 delete path intentionally tolerates misses because each physical buffer object belongs to one context vector, while the destructor does not store that owner id.
- `ComputeShader::Dispatch()` now flushes and binds buffers from the dispatch backend's context table. `ComputeShader::set_c()` broadcasts explicit values to every context copy for now; Sub-Phase 5 will clean this up with a backend-explicit API.
- R1/R2/R3 and DX10 paths keep the old single-buffer behavior.

Risk:

- This is the most important correctness piece before worker recording. Without it, sun/rain worker draws can corrupt immediate constants or read stale buffers.

Validation:

- `rg "m_CBTable" src/Layers`
- `rg "_CreateConstantBuffer|_DeleteConstantBuffer|v_constant_buffer" src/Layers`
- `rg "RCache\\.m_.*Constants|RCache\\.m_a.*Constants" src/Layers`

## Sub-Phase 5 - Compute Shader Constant Routing

Status: complete locally.

Goal: align R4 compute helper constants with per-context constant tables.

Tasks:

- [x] Change `ComputeShader::set_c` overloads to take `CBackend& cmd_list`.
- [x] Update compute constant writes to use `m_ctable->m_CBTable[cmd_list.context_id]`.
- [x] Update `ComputeShader::Dispatch(CBackend&, ...)` to flush and bind buffers from the current backend context table.
- [x] Update R4 call sites to pass the active backend explicitly.

Local result:

- R4 `ComputeShader::set_c` now requires an explicit `CBackend&`.
- Compute constant writes now update only the active backend's context table instead of broadcasting to every context.
- `ComputeShader::Dispatch(CBackend&, ...)` was already context-local after Sub-Phase 4 and still flushes/binds from `cmd_list.context_id`.
- No active local R4 compute shader call sites currently use `ComputeShader::set_c` or `Dispatch`, so there were no caller migrations in this sub-phase.

Validation:

- `rg "ComputeShader.*set_c|\\.set_c\\(" src/Layers/xrRenderPC_R4 src/Layers/xrRender`
- `rg "ComputeShader::Dispatch|\\.Dispatch\\(" src/Layers`

## Sub-Phase 6 - Per-Context Render Target Size

Status: complete locally.

Goal: make viewport and target-size queries backend-context-local.

Tasks:

- [x] For R4 target state, store width/height per context:
  - upstream shape: `dwWidth[R__NUM_CONTEXTS]`, `dwHeight[R__NUM_CONTEXTS]`
- [x] Update `CRenderTarget::u_setrt(CBackend&, ...)` to write width/height into `cmd_list.context_id`.
- [x] Allow DSV array dimensions when deriving size from a depth view.
- [x] Add backend-aware `IRender_Target::get_width/get_height(CBackend&)` and keep the old no-arg getters as immediate-context compatibility fallbacks.
- [x] Update render mode helpers:
  - `rmNear(CBackend&)`
  - `rmFar(CBackend&)`
  - `rmNormal(CBackend&)`
- [x] Defer immediate target-size user migration to Sub-Phase 11, where UI/font/debug call sites are updated together.

Local result:

- R4 `CRenderTarget` now stores `dwWidth[RenderContext::ContextCount]` and `dwHeight[RenderContext::ContextCount]`.
- R4 `u_setrt(CBackend&, ...)` writes dimensions into the active backend context slot.
- R4 DSV-derived dimensions now accept texture2D, texture2D array, texture2D MS, and texture2D MS array views.
- R4 `rmNear`, `rmFar`, and `rmNormal` use `Target->get_width(cmd_list)` / `Target->get_height(cmd_list)`.
- `IRender_Target` now exposes backend-aware `get_width/get_height(CBackend&)`.
- R1/R2/R3 implement the backend-aware getters by returning their existing scalar target size.
- The public no-backend `IRender_Target::get_width/get_height` API remains temporarily as an immediate-context compatibility fallback. Call-site migration is deferred to Sub-Phase 11, where UI/font/debug users are updated deliberately.

Local caution:

- We previously removed no-backend render-target helper overloads in Phase 4. If no-backend `get_width/get_height` still exist locally, this is the point to remove or demote them so new code cannot accidentally read stale global dimensions.

Validation:

- `rg "get_width\\(|get_height\\(" src`
- `rg "dwWidth|dwHeight" src/Layers/xrRenderPC_R4 src/Layers/xrRenderPC_R3 src/Layers/xrRenderPC_R2`

## Sub-Phase 7 - Sun Shadow-Map Array Slice Path

Status: complete locally.

Goal: switch R4 sun shadow maps from sequential single-depth behavior to array-slice recording.

Tasks:

- [x] Create `rt_smap_depth` with `R__NUM_SUN_CASCADES` slices for R4/DX11 where supported.
- [x] Add/verify `CRT::set_slice_read` and `CRT::set_slice_write` validation.
- [x] Add `render_sun::begin_smap_pass(cascade_ind, translucent_shadows)`:
  - normal shadow pass selects `rt_smap_depth->set_slice_write(cascade_ind)`
  - binds the depth target through the cascade backend
  - clears only the selected slice
  - translucent pass keeps the current color target behavior
- [x] Add `render_sun::end_smap_pass()` to reset read/write slice selection to all slices.
- [x] Do not apply RT array slices to old renderers until the later CSM fallback commit adds the proper guard.

Local result:

- R4 `rt_smap_depth` is now created with `light::DirectionalDataCount` slices.
- R4 local `CRender::begin_smap_pass()` / `end_smap_pass()` mirror upstream's sun smap slice selection while fitting the current `CRender`-based sun path.
- The current local inline sun path sets `rt_smap_depth->set_slice_read(cascade_ind)` before `accum_direct_cascade()`. Upstream does this later in `render_sun::flush()`; our placement is temporary until Sub-Phase 8 moves accumulation to flush.
- `CRT::set_slice_read()` / `set_slice_write()` now verify valid slice ranges and initialized views.
- Rain and shadowed lights are pinned to slice 0 for now so they keep their legacy single-smap behavior until their later command-list/slice phases.

Validation:

- `rg "rt_smap_depth.*create|set_slice_read|set_slice_write|begin_smap_pass|end_smap_pass" src/Layers`

## Sub-Phase 8 - Sun Render and Flush Submission

Status: complete locally.

Goal: record cascade shadow-map rendering into cascade command lists and submit before immediate accumulation.

Tasks:

- [x] Refactor `render_sun::render()`:
  - for each cascade, get its graph context
  - call `begin_smap_pass(cascade_ind, false)`
  - set world/view/project xforms on the cascade backend
  - render graph priority 0
  - if translucent shadows are present, call `begin_smap_pass(cascade_ind, true)` and render graph priority 1 plus sorted geometry
- [x] Move min/max shadow-map generation to `flush()` on the immediate backend.
- [x] Refactor `render_sun::flush()`:
  - early return if inactive
  - get immediate command list
  - create min/max shadow map on immediate command list if needed
  - for each cascade:
    - submit the cascade backend if it is a deferred context
    - invalidate immediate backend cache after submission
    - release the graph context
    - set `rt_smap_depth->set_slice_read(cascade_ind)`
    - run `accum_direct_cascade()` on the immediate backend
  - reset slice selection with `end_smap_pass()`
  - restore immediate xforms
- [x] Preserve local comments explaining why immediate invalidation is required at the boundary.

Local result:

- R4 `render_sun_cascade()` now records only the cascade shadow-map pass.
- R4 `render_sun_cascades()` no longer releases cascade contexts; ownership is handed to `flush_sun_cascades()`.
- R4 `flush_sun_cascades()` now creates min/max shadow maps on `GMBase.cmd_list`, conditionally submits deferred cascade backends, invalidates the immediate backend, releases cascade contexts, selects the cascade read slice, and accumulates through the immediate backend.
- Non-R4 renderers keep the previous inline accumulation/release path.
- Worker draw remains gated in `start_sun_render_task()`; this sub-phase changes the lifecycle shape but still runs inline until Sub-Phase 13 validates deferred recording and Sub-Phase 14 enables worker draw.

Staging:

- First implement with inline render and no worker scheduling.
- Then enable task scheduling only after per-context constants and target sizes are validated.

Validation:

- `rg "render_sun::render|render_sun::flush|accum_direct_cascade|create_minmax_SM" src/Layers`
- runtime visual check: sun on, rain off, `r2_mt_render 0`
- runtime visual check: sun on, rain off, `r2_mt_render 1` after final enablement

## Sub-Phase 9 - Rain Render and Flush Submission

Status: complete.

Goal: record the rain shadow-map pass into the rain command list and keep rain accumulation on immediate.

Tasks:

- [Upstream] In `render_rain::init()`, set:
  - `o.mt_calc_enabled = RImplementation.o.mt_calculate`
  - `o.mt_draw_enabled = RImplementation.o.mt_render`
- [Local] There is no `render_rain::init()` object yet; rain context preallocation remains in `CRender::Calculate`. At this sub-phase it stayed immediate-backed; Sub-Phase 13 later switched R4 rain to a real deferred command list.
- [Done] Keep rain context preallocation.
- [Done] In `render_rain()`:
  - get the rain graph context
  - if normal shadow-map queues are non-empty, record `phase_smap_direct()` and `render_graph(0)` through rain `cmd_list`
  - do not release context here; release after submit in `flush()`
- [Done] In `flush_rain()`:
  - submit rain backend when the rain backend is a real DX11 deferred context
  - release rain graph context
  - invalidate immediate backend cache
  - restore immediate xforms
  - run `phase_rain()` and `draw_rain()` on immediate backend
  - update `RainLight.frame_render`
- [Done] Keep serial inline path at this stage; Sub-Phase 14 later enables worker recording.

Result:

- `render_rain()` now records only the rain shadow-map graph work and leaves context lifetime to `flush_rain()`.
- `flush_rain()` conditionally submits non-immediate DX11 rain command lists, releases the rain graph context, restores immediate backend state, performs rain accumulation on `GMBase.cmd_list`, updates `RainLight.frame_render`, and clears `m_rain_pending`.
- At this stage, `sync_rain()` still executed render and flush inline. Sub-Phase 14 later enables worker recording while preserving this render/flush boundary.

Validation:

- `rg "render_rain::init|render_rain::render|render_rain::flush|phase_rain|draw_rain" src/Layers`
- runtime visual check: rain on, sun off, `r2_mt_render 0`
- runtime visual check: rain on, sun off, `r2_mt_render 1` after final enablement

## Sub-Phase 10 - Shadowed Light Context Rules

Status: complete.

Goal: keep light rendering stable while sun/rain get real worker recording.

Tasks:

- [Done] Set shadowed light smap read/write slice to 0 before light shadow rendering.
- [Done] Use `alloc_context(false)` or local equivalent for shadowed light graph batches so they remain immediate-backed at this stage.
- [Done] Keep comment that later light batching can render into separate smap array slices, but this commit does not parallelize lights.
- [Done] Remove temporary deferred-context `ClearState()` hacks if they only existed before real submit.
- [Done] Invalidate immediate command list after shadowed light batches before unshadowed light accumulation.

Result:

- `render_lights()` now pins `rt_smap_depth` read/write slices to 0 before shadowed-light smap batches under `USE_DX11`, matching OpenXRay's shared shadowed-light smap slot rule.
- Shadowed-light graph batches already allocate with `alloc_cmd_list = false`, so they remain immediate-backed at this stage.
- The earlier R4 helper-local slice pin in `phase_smap_spot_clear()` was removed; slice ownership now lives at the shadowed-light render entry like upstream.
- The existing `cmd_list.Invalidate()` after shadowed-light batch flush remains required because these batches still render through immediate-backed contexts before accumulation.

Validation:

- `rg "render_lights|flush_lights|alloc_context\\(false\\)|SHADOWED_LIGHT" src/Layers`

## Sub-Phase 11 - Immediate Command List API Users

Status: complete.

Goal: ensure engine/UI systems that need target dimensions use the immediate backend explicitly.

Tasks:

- [Done] Ensure public renderer interface exposes `get_imm_command_list()` or local equivalent.
- [Done] Update font and UI code that reads target dimensions:
  - game font DI-to-pixel conversion
  - HUD crosshair size calculations
  - UI postprocess setup
  - monster debug or other debug UI if local code has equivalent calls
- [Done] Keep these systems immediate-only; do not pass worker graph backends into UI/font code.
- [Done] Remove no-arg `IRender_Target::get_width()` / `get_height()` from the interface and implementations once all callers pass an explicit immediate command list.

Result:

- `IRender_interface::get_imm_command_list()` now exposes the immediate backend for explicit target-size reads.
- `IRender_Target` now only exposes `get_width(CBackend&)` / `get_height(CBackend&)`.
- Game font, HUD crosshair, HUD target, UI postprocess, monster debug, renderer SSA setup, render-mode viewport helpers, and R4 target-local size reads now pass an explicit backend.
- R2/R3/R4 render-mode helpers pass their active `cmd_list`; UI/game/debug code passes `::Render->get_imm_command_list()`.

Validation:

- `rg "getTarget\\(\\)->get_width|getTarget\\(\\)->get_height" src/xrEngine src/xrGame src/Layers`
- `rg "get_imm_command_list" src`
- `rg "get_width\\(\\)|get_height\\(\\)" src/xrEngine src/xrGame src/Layers -g "*.h" -g "*.cpp"`

## Sub-Phase 12 - HUD Projection and Graph Transform Cleanup

Status: complete.

Goal: avoid mutating global `Device.mProject`/`Device.mFullTransform` when a graph backend only needs local HUD projection state.

Tasks:

- [Done] Update HUD transform helper to use local/backend projection state.
- [Done] Set the local projection on the active `cmd_list`.
- [Done] Restore the previous projection only in the backend command list.
- [Done] Avoid changing `Device.mFullTransform` in this helper.
- [Done] Keep global device matrices for frame-level camera state, not temporary graph draw modes.

Result:

- `CHudInitializer` now saves/restores the active backend view/projection instead of writing temporary HUD/Cam state into `Device.mView`, `Device.mProject`, or `Device.mFullTransform`.
- HUD and camera-attached modes set `Device` HUD/Cam matrices into the active `cmd_list` only.
- `CHudInitializer::GetFullTransform()` exposes the currently selected local full transform for callers that need it without mutating global device state.
- HUD particle texgen now uses the initializer's local full transform, preserving HUD particle behavior after removing global `Device.mFullTransform` mutation.

Validation:

- `rg "mFullTransform|mProject" src/Layers/xrRender/r__dsgraph_render.cpp`
- `rg "Device\\.m(View|Project|FullTransform)\\.set|Device\\.m(View|Project|FullTransform)\\s*=" src/Layers/xrRender/CHudInitializer.cpp`

## Sub-Phase 13 - Serial Deferred Sun/Rain Validation

Status: complete.

Goal: switch R4 sun/rain graph contexts from immediate-backed recording to real DX11 deferred contexts while keeping render recording inline, so deferred-context correctness is validated separately from worker scheduling.

Tasks:

- [Done] Allocate sun cascade and rain graph contexts with real deferred command lists for R4/DX11.
- [Done] Keep sun and rain render recording inline on the main render thread in this sub-phase, regardless of `r2_mt_render`.
- [Done] Submit those deferred command lists in `flush_sun_cascades()` / `flush_rain()` before immediate accumulation.
- [Done] Keep immediate-backed graph contexts only for non-R4 renderers and other explicitly serial paths.
- [Done] Keep the existing `start_sun_render_task()` safety gate and do not add rain worker scheduling yet.
- [Done] Keep `r2_mt_render` ineffective for actual worker recording until Sub-Phase 14.
- [Done] Leave light rendering serial/immediate-backed.

Result:

- R4 sun cascade contexts now allocate with `alloc_cmd_list = true`, so they map to DX11 deferred context IDs while still recording inline through `sync_sun_cascades()`.
- R4 rain now allocates its auxiliary graph context with `alloc_cmd_list = true`, so rain smap recording also validates the deferred-context path inline.
- Non-R4 sun/rain allocations remain immediate-backed.
- `start_sun_render_task()` remains gated; `r2_mt_render` does not start worker rendering yet.
- Existing `flush_sun_cascades()` / `flush_rain()` submit non-immediate command lists and invalidate the immediate backend before accumulation.
- Shadowed lights remain serial/immediate-backed via their existing `alloc_cmd_list = false` allocation.

Validation:

- user-side compile
- `rg "alloc_cmd_list|alloc_rain_cmd_list|cmd_list\\.submit|start_sun_render_task|sync_rain" src/Layers/xrRender src/Layers/xrRenderPC_R4`
- runtime smoke with R4/DX11 deferred contexts but inline recording:
  - `r2_mt_render 0`, sun on/off, rain on/off
  - `r2_mt_render 1`, sun on/off, rain on/off; behavior should still be inline in this sub-phase
  - level reload
  - game exit
  - HUD model and first-person body visibility
  - shadow stability with moving camera

## Sub-Phase 14 - Worker Draw Enablement

Status: complete.

Goal: enable OpenXRay-style parallel recording for R4 sun/rain after the serial deferred-context path is proven stable.

Tasks:

- [Done] Revisit `start_sun_render_task()` and `sync_sun_cascades()`:
  - if R4/DX11 and `o.mt_render` is enabled, schedule sun render work
  - otherwise keep inline deferred command-list recording
  - wait before `flush_sun_cascades()`
- [Done] Revisit `sync_rain()`:
  - if R4/DX11 and `o.mt_render` is enabled, schedule rain render work
  - otherwise keep inline deferred command-list recording
  - wait before `flush_rain()`
- [Done] Ensure command-list submission is always completed before immediate accumulation.
- [Done] Keep `r2_mt_render` disabled or ineffective for non-R4 renderers.
- [Done] Leave light rendering serial/immediate-backed.

Result:

- R4 `start_sun_render_task()` now starts sun cascade recording on `sun_render_task` when `r2_mt_render` is enabled.
- `sync_sun_cascades()` waits for the sun render task before `flush_sun_cascades()`; otherwise it records inline.
- R4 rain now has `rain_render_task`, `m_rain_render_task_started`, `start_rain_render_task()`, and `wait_rain_render_task()`.
- Rain calculation starts rain render work after `calculate_rain()` when `r2_mt_render` is enabled.
- `sync_rain()` waits for rain render work before `flush_rain()`; otherwise it records inline.
- Global/discard wait paths wait rain calculation before rain render, so the render task cannot be missed if calculation started it.
- Non-R4 rain/sun paths remain unchanged by the worker draw gate.
- Shadowed lights remain serial/immediate-backed.
- Pool device-create/setup now includes the immediate graph backend, matching OpenXRay's all-context initialization and keeping immediate-backed shadow-light graph backends valid.
- `CBackend::set_Constants()` now uses call-local constant-buffer reference arrays, matching OpenXRay. The previous static scratch arrays were shared by parallel render threads and could release buffers still referenced by another backend.
- Detail rendering is serialized across immediate/deferred passes because this codebase mutates shared wind, fade, and per-instance state while rendering. Grass mode is written directly to each backend's constant cache instead of toggling the global `m_blender_mode.w`, which could leak into unrelated main-thread draws during worker recording.
- Sun grass-shadow recording now explicitly treats `ps_ssfx_grass_shadows.x == 0` as disabled. Previously cascade 0 still passed the numeric limit and was suppressed only accidentally when the serial main detail pass cleared visibility first, making worker recording produce an extra dark near-cascade shadow.

Validation:

- user-side compile
- `rg "m_rain_render_task_started|rain_render_task|start_rain_render_task|wait_rain_render_task|start_sun_render_task|phase 14" src/Layers/xrRender src/Layers/xrRenderPC_R4`
- runtime smoke:
  - `r2_mt_render 0`, sun on/off, rain on/off
  - `r2_mt_render 1`, sun on/off, rain on/off
  - level reload
  - game exit
  - HUD model and first-person body visibility
  - shadow stability with moving camera

## Sub-Phase 15 - Immediate Backend Access Cleanup

Status: complete.

Goal: standardize explicit immediate backend access after deferred sun/rain recording is stable.

Tasks:

- [Done] Prefer `::Render->get_imm_command_list()` for call sites that intentionally need the immediate backend and do not already receive a `CBackend&`.
- [Done] Prefer an existing `CBackend& cmd_list` parameter when a function is already backend-explicit.
- [Done] Audit remaining `RCache` uses and convert target-size, viewport, and immediate-only helper calls where doing so does not create noisy churn.
- [Done] Audit direct `GMBase.cmd_list` uses and keep only narrow renderer-internal ownership cases, such as `get_imm_command_list()` implementations or places where replacing it would obscure graph-manager ownership.
- [Done] Keep worker graph code using its passed/owned `cmd_list`; do not replace worker backends with `get_imm_command_list()`.

Result:

- Main R1/R2/R3/R4 render paths now acquire their immediate backend through `get_imm_command_list()` and reuse it for detail rendering.
- Sun and rain flush/accumulation paths explicitly acquire the immediate backend after deferred recording.
- R4 HDAO and postprocess target-size helpers now use an explicit immediate `CBackend&` instead of the `RCache` compatibility macro.
- `GetRCache()` now delegates to `RImplementation.get_imm_command_list()`, so compatibility users and explicit users resolve through the same accessor.
- Direct `GMBase.cmd_list` access remains only inside renderer-specific `get_imm_command_list()` implementations, where it expresses backend ownership.
- Worker dsgraph rendering continues to use each graph's own `cmd_list`.
- No-argument `IRender_Target::get_width()` / `get_height()` overloads remain removed; all target-size queries pass a backend explicitly.

Validation:

- `rg "RCache|get_imm_command_list|GMBase\\.cmd_list" src/Layers src/xrEngine src/xrGame`
- user-side compile
- runtime smoke with `r2_mt_render 0` and `r2_mt_render 1`

## Recommended Implementation Order

1. Sub-Phase 1: safety boundary and comments.
2. Sub-Phase 2: backend submit and annotation ownership.
3. Sub-Phase 3: context allocation semantics.
4. Sub-Phase 4: per-context constant buffers.
5. Sub-Phase 5: compute shader constant routing.
6. Sub-Phase 6: per-context render target size.
7. Sub-Phase 7: sun shadow-map array slice path.
8. Sub-Phase 8: sun render/flush submission, still serial.
9. Sub-Phase 9: rain render/flush submission, still serial.
10. Sub-Phase 10: shadowed light context rules.
11. Sub-Phase 11: immediate command-list API users.
12. Sub-Phase 12: HUD projection cleanup.
13. Sub-Phase 13: serial deferred sun/rain validation.
14. Sub-Phase 14: R4 worker draw enablement.
15. Sub-Phase 15: immediate backend access cleanup.

## Completion Criteria

This phase can be considered complete locally when:

- R4 `CBackend::submit()` finishes deferred command lists and executes them on the immediate context.
- DX11 constant buffers and shader constant tables are per-context.
- R4 render-target width/height queries are backend-context-local.
- Sun shadow-map depth uses array slices for cascades.
- Sun cascade shadow-map recording can submit before immediate accumulation.
- Rain shadow-map recording can submit before immediate rain accumulation.
- UI/font/debug target-size code uses the immediate command list explicitly.
- Lights remain serial/immediate-backed unless a later phase deliberately parallelizes them.
- `r2_mt_render 0` remains stable.
- `r2_mt_render 1` no longer crashes and only enables R4 sun/rain worker recording.
- Intentional immediate-backend users are standardized on `get_imm_command_list()` where practical.

## Known Deferred Work

- R4 worker recording has a remaining local SSFX grass-shadow artifact:
  - trigger: `r2_mt_render 1` with `ps_ssfx_grass_shadows.x > 0`
  - symptom: a subset of detail shadows flickers or is missing depending on camera angle; ordinary sun shadows remain stable
  - stable controls: `r2_mt_render 0` and `ps_ssfx_grass_shadows.x == 0`
  - `r2_mt 0` does not remove the artifact, which rules out the HOM worker path as its cause
  - attempted HOM ordering and detail-state experiments did not resolve it and were reverted
  - revisit after the later parallel-cascade stabilization phases; likely audit points are the local detail-only mutable render state and the camera-SSA-dependent `var_id == 0` bucket that is currently omitted during `PHASE_SMAP`
  - OpenXRay does not contain this repo's SSFX grass-shadow extension, so this needs a local adaptation rather than a strict upstream copy
- Old-renderer CSM fallback is handled by later commit `1a1f004a8`.
- Parallel cascade stabilization is handled by later commits `e7cf2d7ad` and `4502a7b92`.
- `set_pass_targets` cleanup is handled by later commit `ad4cbc9b5`.
- Occlusion query locking and resource refcount cleanup are handled by later stabilization commits.
