# OpenXRay PR #1331 Commit `a021e5281` Sub-Plan

Commit: `a021e5281b078de00ce4b34809ce7003699815dd`  
Title: `Removed direct access to d3d11 context`

Status: complete locally.

## Purpose

This commit is the DX11 context-routing foundation for the real command-list work that comes later in PR #1331.

Upstream does not submit deferred command lists yet in this commit. Instead, it removes most backend/runtime assumptions that every draw, state apply, constant-buffer flush, and compute dispatch talks directly to `HW.pContext`.

The important upstream intent is:

- `CHW` owns an indexed D3D context pool
- the immediate context has a dedicated ID
- R4 creates deferred contexts for worker command-list recording
- `CBackend` stores the D3D context ID it should use
- backend runtime code calls `HW.get_context(context_id)`
- state managers, SRV managers, constant buffers, and compute helpers become context-aware
- immediate-only systems keep using the immediate context explicitly

## Current Local Status

Phase 1 of PR #1331 is complete locally:

- graph contexts own `CBackend cmd_list`
- `RCache` is immediate-context compatibility
- many binder/render helpers now accept `CBackend&`
- selected context-aware dsgraph render paths already use `dsgraph.cmd_list`

But local DX10/DX11 runtime code still largely assumes direct immediate-context access through `HW.pContext`. That is fine for the phase 1 serial path, but it blocks R4 deferred command-list recording.

## Local Adaptation Notes

OpenXRay's upstream paths are named `xrRenderDX11`, while this repo keeps many DX10/DX11 shared backend files under `src/Layers/xrRenderDX10`.

Expected local mappings:

- `src/Layers/xrRenderDX11/dx11HW.*` -> `src/Layers/xrRenderDX10/dx10HW.*`
- `src/Layers/xrRenderDX11/dx11R_Backend_Runtime.h` -> `src/Layers/xrRenderDX10/dx10R_Backend_Runtime.h`
- `src/Layers/xrRenderDX11/dx11ConstantBuffer.*` -> `src/Layers/xrRenderDX10/dx10ConstantBuffer.*`
- `src/Layers/xrRenderDX11/dx11r_constants_cache.*` -> `src/Layers/xrRenderDX10/dx10r_constants_cache.*`
- `src/Layers/xrRenderDX11/StateManager/*` -> `src/Layers/xrRenderDX10/StateManager/*`
- R4-only render phases remain under `src/Layers/xrRenderPC_R4`

Important guard rule:

- shared renderer code should use `#if RENDER == R_R4`
- DX11-only backend code may use the local existing DX11 guards
- R3/DX10 must not allocate or depend on deferred contexts

Also, do not silently conflate CPU dsgraph context IDs with D3D deferred-context IDs. They may share numeric values later, but this phase should keep the concept explicit through `CBackend::context_id`.

## Sub-Phase 1 - Context ID Model and Guards

Status: complete locally.

Goal: introduce the minimum data model needed to route backend calls to a selected D3D context.

Tasks:

- Add an immediate D3D context ID equivalent to upstream `CHW::IMM_CTX_ID`.
- Add a total D3D context count that includes worker contexts plus the immediate context.
- Add `CBackend::context_id`, defaulting to the immediate context ID.
- Add `CHW::get_context(u32 context_id)` with bounds verification.
- Keep new D3D context-pool definitions R4/DX11-only where needed.
- Confirm non-R4 builds do not need deferred-context symbols.

Validation:

- `rg "context_id" src/Layers/xrRender src/Layers/xrRenderDX10 src/Layers/xrRenderPC_R4`
- `rg "IMM_CTX_ID|get_context" src/Layers`

Local result:

- `CHW` now exposes D3D context IDs:
  - DX11/R4: `RenderContext::WorkerContextCount` worker IDs plus `IMM_CTX_ID`
  - DX10/R3: immediate-only ID
- `CHW::get_context(u32 context_id)` verifies the ID and currently returns the immediate context.
- `CBackend::context_id` exists for DX11 and defaults to `CHW::IMM_CTX_ID`.
- `RenderContext` provides shared context counts, while CPU graph IDs and D3D context IDs remain separate concepts.
- No deferred contexts are created yet; that belongs to Sub-Phase 2.

## Sub-Phase 2 - DX11 Context Pool Lifetime

Status: complete locally.

Goal: create and release the actual DX11 context objects for R4.

Tasks:

- Store the immediate context in the context pool at the immediate ID.
- For R4 only, create deferred contexts for worker IDs with `CreateDeferredContext`.
- Release all pooled contexts during device destroy.
- Preserve existing `HW.pContext` compatibility for immediate-only code while this port is incomplete.
- Avoid changing DX10/R3 device creation behavior.

Immediate-only compatibility:

- `HW.pContext` may remain as the immediate context pointer for old paths.
- New backend-controlled paths should use `HW.get_context(cmd_list.context_id)`.

Validation:

- inspect `dx10HW.cpp` device creation/destruction paths
- check that deferred-context creation is compiled only for R4/DX11
- user-side R3 and R4 compile

Local result:

- DX11/R4 stores the immediate context in `CHW::d3d_contexts_pool[CHW::IMM_CTX_ID]`.
- DX11/R4 creates deferred contexts for all `CHW::D3DWorkerContextCount` worker IDs.
- `CHW::get_context(context_id)` now returns the indexed DX11 context from the pool.
- Device destroy releases `pAnnotation`, every pooled context, then nulls the immediate `pContext` alias.
- DX10/R3 remains immediate-only and does not create deferred contexts.

## Sub-Phase 3 - Backend Runtime Context Routing

Status: complete locally.

Goal: backend runtime methods use the backend's selected D3D context instead of hard-coded immediate context access.

Tasks:

- Replace backend-runtime `HW.pContext` usage with `HW.get_context(context_id)` for:
  - vertex/index buffer binding
  - input layout binding
  - primitive topology
  - draw and draw-indexed calls
  - scissor rects
  - viewport
  - constant buffer binding
  - render target/depth target binding
  - compute dispatch where it belongs to `CBackend`
- Keep `CBackend::OnFrameEnd()` immediate-state cleanup on the immediate context.
- Keep immediate compatibility paths untouched unless they are clearly backend-owned.

Validation:

- `rg "HW\\.pContext" src/Layers/xrRender/R_Backend* src/Layers/xrRenderDX10`
- manually classify remaining matches as either backend-owned or immediate-only

Local result:

- `CBackend::context_id` is now available for DX10/DX11 shared backend code.
- DX10/R3 keeps immediate-only behavior through `CHW::IMM_CTX_ID == 0`.
- DX10/DX11 backend runtime calls now route through `HW.get_context(context_id)` for:
  - shader binding
  - vertex/index buffer binding
  - input layout binding
  - primitive topology
  - draw and dispatch calls
  - scissor and viewport state
  - direct render target/depth target application
  - constant buffer binding performed by `set_Constants`
- `CBackend::OnFrameEnd()` clears immediate context state through `HW.get_context(CHW::IMM_CTX_ID)`.
- State manager/SRV apply routing and `constants.flush(context_id)` are intentionally left for Sub-Phase 4 and Sub-Phase 5.

## Sub-Phase 4 - State Manager and Resource State Cache Plumbing

Status: complete locally.

Goal: state application uses the same D3D context as the owning backend command list.

Tasks:

- Add `context_id` parameters to state application methods:
  - sampler state cache apply
  - shader resource state cache apply
  - DX state object apply
  - state manager apply
- Route those methods through `HW.get_context(context_id)`.
- Update backend runtime calls:
  - `SRVSManager.Apply(context_id)`
  - `StateManager.Apply(context_id)`
  - `state->Apply(context_id)`
- Keep state object creation/cache lookup ownership unchanged unless the local code requires a small signature fix.

Validation:

- `rg "Apply\\(" src/Layers/xrRenderDX10/StateManager`
- `rg "SRVSManager\\.Apply|StateManager\\.Apply|state->Apply" src/Layers`

Local result:

- `dx10SamplerStateCache::*ApplySamplers` now takes `context_id` and applies samplers through `HW.get_context(context_id)`.
- `dx10ShaderResourceStateCache::Apply` now takes `context_id` and applies SRVs through the selected context.
- `dx10StateManager::Apply` now takes `context_id` and applies rasterizer/depth-stencil/blend state through the selected context.
- `dx10State::Apply` now takes `context_id` and forwards it to sampler application.
- DX10/DX11 backend runtime now calls `SRVSManager.Apply(context_id)` and `StateManager.Apply(context_id)`.
- `CBackend::set_States` calls `state->Apply(context_id)` for DX10/DX11 and keeps the old no-argument apply for DX9.
- `dx10State::Apply` still updates state-manager data through `RCache`, matching upstream `a021e5281`; wider backend-owned state routing belongs to later PR #1331 commits.

## Sub-Phase 5 - Constant Buffer and Constant Cache Routing

Status: complete locally.

Goal: constant flushing binds buffers through the selected D3D context.

Tasks:

- Add `context_id` to constant buffer flush:
  - local `dx10ConstantBuffer::Flush`
  - local `R_constants::flush`
  - local `R_constants::flush_cache`
- Route constant-buffer binding through `HW.get_context(context_id)`.
- Update backend runtime to call `constants.flush(context_id)`.
- Update compute dispatch constant flushing to use the dispatch backend's `context_id`.

Validation:

- `rg "Flush\\(" src/Layers/xrRenderDX10 src/Layers/xrRenderPC_R4`
- `rg "flush_cache|constants\\.flush" src/Layers`

Local result:

- `dx10ConstantBuffer::Flush` now takes `context_id`.
- DX11 constant buffer `Map`/`Unmap` now uses `HW.get_context(context_id)`.
- DX10 keeps immediate behavior and explicitly ignores the context ID.
- `R_constants::flush` and `flush_cache` now take `context_id`.
- DX10/DX11 backend runtime now calls `constants.flush(context_id)`.
- R4 `ComputeShader::Dispatch(CBackend& cmd_list, ...)` derives `context_id` from `cmd_list`, flushes constant buffers through that context, and routes CS binds/dispatch through `HW.get_context(context_id)`.
- `R_constants::flush_cache` still walks `RCache` constant-buffer arrays, matching upstream `a021e5281`; broader backend-owned constant-buffer array ownership belongs to later PR #1331 phases.

## Sub-Phase 6 - Compute Shader Context Routing

Status: complete locally.

Goal: R4 compute dispatches use the command list/backend they were passed in phase 1.

Tasks:

- In `ComputeShader::Dispatch(CBackend& cmd_list, ...)`, derive `context_id` from `cmd_list.context_id`.
- Flush constants using that context ID.
- Route `CSSet*` and `Dispatch` calls through `HW.get_context(context_id)`.
- Keep immediate-only UAV/SRV clears explicit until render-target ownership moves later.

Validation:

- `rg "ComputeShader::Dispatch" src/Layers/xrRenderPC_R4`
- `rg "CSSet|Dispatch\\(" src/Layers/xrRenderPC_R4 src/Layers/xrRenderDX10`

Local result:

- `ComputeShader::Dispatch(CBackend& cmd_list, ...)` derives `context_id` from `cmd_list.context_id`.
- Direct constant buffer flushes in `ComputeShader::Dispatch` use that context ID.
- CS constant-buffer, SRV, sampler, UAV, and dispatch calls route through `HW.get_context(context_id)`.
- This was implemented during Sub-Phase 5 because compute dispatch depends on the new constant-buffer flush signature.
- Remaining direct compute-style calls in R4 render target phases, such as HDAO UAV/SRV setup, are immediate/render-target work and are left for Sub-Phase 7/Sub-Phase 8 classification.

## Sub-Phase 7 - Immediate-Only Operations Audit

Status: complete locally.

Goal: places that must stay immediate should say so in code and should not accidentally use a worker context.

Upstream keeps these immediate in this commit:

- `QueryHelper` begin/end/get-data
- screenshots and texture save/copy/map/unmap paths
- ImGui initialization/render backend setup
- staging/stream buffer map/unmap paths
- video texture updates
- D3DX texture filtering/save/debug helpers
- render-target resolves
- direct HDAO UAV/SRV immediate clears
- known AMD accumulator workaround paths

Tasks:

- Replace ambiguous direct `HW.pContext` usage in these systems with `HW.get_context(CHW::IMM_CTX_ID)` where this improves clarity.
- Add short comments only where future backend ownership is expected.
- Do not move these systems into worker contexts in this commit.

Validation:

- `rg "Map\\(|Unmap\\(|GetData|Begin\\(|End\\(" src/Layers/xrRender src/Layers/xrRenderDX10 src/Layers/xrRenderPC_R4`
- screenshot, ImGui, query, and video paths remain immediate-only

Local result:

- `QueryHelper` query begin/end/get-data routes through `HW.get_context(CHW::IMM_CTX_ID)`.
- DX11 ImGui viewport setup and backend initialization use the immediate context explicitly.
- Screenshot load/save/copy/map/unmap paths use the immediate context explicitly.
- Dynamic vertex/index stream `Map`/`Unmap` calls use the immediate context, with a note that stream upload ownership still needs a later split.
- Staging texture promotion, Theora/AVI texture updates, and debug texture save helpers use the immediate context.
- R4 async screenshot copy, MSAA resolves, HDAO immediate UAV/SRV/RT cleanup, build-texture mip copy/filter, and the AMD MSAA accumulator workaround use the immediate context.
- Remaining direct `HW.pContext` calls in R4 target phases are regular render-target clear/copy/viewport operations and are intentionally left for Sub-Phase 8.

## Sub-Phase 8 - R4 Render Target and Render Phase Call Sites

Status: complete locally.

Goal: adapt the R4 call sites touched by upstream without pulling in later command-list submission work.

Tasks:

- Audit and adapt direct context use in:
  - `r4_rendertarget_build_textures.cpp`
  - `r4_rendertarget_phase_combine.cpp`
  - `r4_rendertarget_phase_hdao.cpp`
  - R2/R4 accumulator paths touched by upstream
- Keep operations immediate if upstream did so.
- For backend-owned calls, use the passed `CBackend&` or immediate `RCache` explicitly.
- Audit hardcoded sun cascade counts touched by upstream and replace with local cascade count constants where equivalent.

Validation:

- `rg "HW\\.pContext" src/Layers/xrRenderPC_R4 src/Layers/xrRender_R2`
- `rg "\\b3\\b" src/Layers/xrRender* | rg "cascade|sun|smap"` as a focused manual audit, not a blind replacement

Local result:

- R4 render-target/render-phase direct context calls now route through backend-owned clears or explicit `HW.get_context(CHW::IMM_CTX_ID)` where OpenXRay still uses direct resource operations.
- Local SSFX/HDR/Rain/SSAO/Bloom/SMap additions were included because they are R4 render-target phase equivalents not present in upstream.
- Local shared postprocess, device-render, dsgraph helper, DX10 fluid, and sample render-phase direct context calls were also audited; clear operations use `CBackend::ClearRT/ClearZB`, while copy/viewport operations remain explicit immediate-context calls until the later render-phase command-list API.
- Shared R4 volumetric light viewport calls in `lights_render.cpp` use the immediate context explicitly.
- The upstream R2 accumulator DX11 workaround has no local R2 equivalent; this repository's `xrRenderPC_R2` path is still DX9-style there.
- The upstream `lights_queue.reserve(R__NUM_SUN_CASCADES)` intent is already covered locally by `MaxLightBatchSize = CDSGraphManagerPool::WorkerContextCount`, which follows the shared context-count model instead of a hardcoded `3`.

Context-ID audit:

- At upstream `a021e5281`, `context_id` is used for backend-owned calls only: `CBackend`, state managers, constants, and helpers that already receive a `CBackend&`.
- Direct render-target/resource operations in this commit stay on `CHW::IMM_CTX_ID`; upstream even marks some of them with `TODO: id`.
- Do not substitute these render-phase calls with `RCache.context_id` in this phase. `RCache` still means immediate command list here, so that would be equivalent today but would hide the required later API change.
- Upstream commit `5204d1462` (`R4: Use of different command list in render phases`) is the point where render-target APIs start accepting `CBackend& cmd_list`; that later phase is where these operations should move from explicit immediate context to `cmd_list.context_id`.

## Sub-Phase 9 - Local Graph/Command Context Integration

Status: complete locally.

Goal: make command-list backends ready to receive worker D3D context IDs later, without changing rendering behavior yet.

Tasks:

- Keep all existing graph command lists on immediate context by default.
- Add a clear assignment point where later render tasks can set `cmd_list.context_id` for R4 worker recording.
- Reset command-list context IDs when graph contexts are cleared/released.
- Document that phase 2 only routes context access; it does not record/finish/execute deferred command lists.

Validation:

- `CDSGraphManager::clear()` or equivalent invalidation resets backend state safely
- no render task assumes deferred command-list execution exists yet

Local result:

- `CDSGraphManager::set_command_context(u32 context_id)` is the explicit assignment point for a graph command list's D3D context.
- `CDSGraphManager::reset_command_context()` restores the command list to `CHW::IMM_CTX_ID`.
- DX10 explicitly verifies immediate-only command context assignment; only DX11/R4 may accept worker D3D context IDs later.
- Graph initialization, destruction, and `clear()` keep command lists on the immediate context for this phase.
- `CBackend::Invalidate()` preserved `context_id` at the end of this sub-phase; Phase 3 (`24f4dba5b`) supersedes this and resets it to `CHW::IMM_CTX_ID`.
- No deferred command-list submission was added. Worker D3D context assignment is still reserved for later PR #1331 render-task phases.

## Recommended Implementation Order

1. Sub-Phase 1: add context IDs and guarded accessors.
2. Sub-Phase 2: add R4 deferred context creation/destruction.
3. Sub-Phase 3: route backend runtime methods.
4. Sub-Phase 4: route state managers and resource state caches.
5. Sub-Phase 5: route constant-buffer flushing.
6. Sub-Phase 6: route compute dispatch.
7. Sub-Phase 7: make immediate-only operations explicit.
8. Sub-Phase 8: adapt R4 render target/render phase call sites.
9. Sub-Phase 9: prepare graph command-list context assignment for later phases.

Reason for this order:

- backend runtime routing is easier to validate before broad render-phase changes
- state/constant cache signatures are compile-wide changes, so they should happen after the context model is stable
- immediate-only paths should be classified after the main backend-owned paths are obvious

## What Not To Do In This Commit

- Do not submit deferred command lists.
- Do not call `FinishCommandList` or `ExecuteCommandList`.
- Do not parallelize sun/rain rendering.
- Do not route visual `Render()` internals through worker contexts yet.
- Do not convert every `HW.pContext` blindly.
- Do not enable R4 `mt_render` drawing behavior based only on this phase.
- Do not make R3/DX10 allocate deferred contexts.

Those belong to later PR #1331 commits, especially `24f4dba5b`, `5204d1462`, `509c1bf70`, and `4502a7b92`.

## Completion Criteria

This commit is fully ported when:

- R4 has an indexed context pool with immediate and deferred contexts
- `CBackend` has a `context_id` defaulting to immediate
- backend-owned runtime calls use `HW.get_context(context_id)`
- state managers and SRV/sampler caches apply through the selected context
- constant buffers flush through the selected context
- compute dispatch uses the passed backend's context
- direct `HW.pContext` use is limited to immediate-only paths or documented compatibility
- R1/R2/R3 behavior remains immediate-context-only
- no command-list submission or parallel rendering behavior has been introduced yet

## Final Validation Checklist

No local compile will be run by Codex; user will compile.

Search checks before handoff:

- `rg "HW\\.pContext" src/Layers/xrRender src/Layers/xrRenderDX10 src/Layers/xrRenderPC_R4`
- `rg "get_context\\(" src/Layers`
- `rg "context_id" src/Layers`
- `rg "Flush\\(u32 context_id|flush\\(u32 context_id" src/Layers`
- `rg "Apply\\(u32 context_id" src/Layers`
- `rg "CreateDeferredContext|FinishCommandList|ExecuteCommandList" src/Layers`

Runtime areas to watch after compile:

- R4 startup and device reset
- R3 startup, to catch accidental deferred-context leakage
- screenshots and async screenshots
- ImGui/debug UI
- occlusion/HOM behavior
- HDAO and compute-heavy effects
- rain and video texture updates
- level reload and game exit
