# OpenXRay PR #1331 Port Plan

Upstream PR: https://github.com/OpenXRay/xray-16/pull/1331
Local repo: E:\openXray

Reference merge commit: `dfa2bdc3fe34f3e000468b6adaed2fe919244c6b`

Theme: final command-list renderer transition after the #1317/#1321/#1322 groundwork. This PR removes the practical dependency on one global immediate `RCache`, routes render work through per-context backend state, adds real DX11 deferred contexts for R4, and then parallelizes sun/rain shadow-map rendering around those command lists.

Original PR comment:
```
This adds support for parallel cascades command lists recording (DX11 only)
There is still room for improvement:
(1) - currently, render task waits for all cascades to be calculated before being kicked-off. This can be optimized by spawning a rendering task for each cascade separately
(2) - lights aren't rendered in parallel, but they can. I didn't add it because of two reasons: in CSM caching (which I plan to add soon) we will have only one spare smap slice; some of the tasks are just few draw calls, and it will be inefficient to parallelize them without any balancing. I will think about lights scheduling a bit later.

NOTE:

    GL render is quite broken, so this is a draft PR until I will stabilize it
    Backend class requires an urgent refactoring. At least, RT management should be moved into CBackend. I didn't do it because it is not in the scope of this PR

I've added set_pass_targets to the CBackend class as the only method which should be used instead of explicit RT/ZB setters and that bunch of ugly u_setrt functions.    
```

## Upstream Commit Series

PR-local commits in chronological order:

1. `73b423eb9` - `Removed global RCache instance`
2. `a021e5281` - `Removed direct access to d3d11 context`
3. `24f4dba5b` - `Added render task`
4. `5204d1462` - `R4: Use of different command list in render phases`
5. `3e73ad78f` - `R4: Support for RT/DS arrays`
6. `7af402afa` - `R4: Contexts annotations`
7. `509c1bf70` - `R4: Parallel sun and rain`
8. `5ec73384d` - `R1: Build fixed`
9. `990b139d4` - `R2: Build fixed`
10. `e6767de26` - `RGL: Build fixed`
11. `68decad6c` - `Game exit stabilization`
12. `9b85ab227` - `Don't affect global xforms on wallmarks rendering`
13. `1a1f004a8` - `Fix for CSM on old renderers`
14. `e7cf2d7ad` - `R4: Reset state on lights rendering`
15. `4502a7b92` - `R4: Parallel cascades rendering + stabilization`
16. `dfb964679` - `Code cleanup`
17. `ad4cbc9b5` - `set_pass_targets introduced`
18. `01b770350` - `Stabilization commit`
19. `9ccf11e25` - `Lock in occlusion queries management`
20. `8beba3c7c` - `Coding style fixes`
21. `bd7808b7f` - `R2: Old cascades code aligned with changes`
22. `bc3b0feda` - `Base resource class reworked. Redundant lock removed`
23. `2dca91763` - `Proper initialization of CMatrix and CConstant`

## What Upstream Actually Does

OpenXRay converts the renderer from "one global backend cache plus CPU dsgraph contexts" into "each render context owns a `CBackend` command list." The important flow is:

- `RCache` becomes a compatibility macro for the immediate context command list.
- `R_dsgraph_structure` owns `CBackend cmd_list`.
- `D3DXRenderBase` owns a context pool and initializes every command list.
- R4 creates one DX11 immediate context plus several deferred contexts.
- Backend runtime calls use `HW.get_context(context_id)` instead of direct `HW.pContext`.
- Render target, state-manager, constant-buffer, texture, and RT/DS helpers become context-aware.
- Sun and rain shadow-map render phases can record into worker command lists. Sun accumulation is appended to each cascade command list before submission; rain retains its established submission boundary.
- Several late commits stabilize old renderers, CSM fallback, occlusion queries, resource reference counting, and shader constant initialization.

## Do We Need This PR?

Yes, but it is the riskiest renderer PR so far and should be ported in smaller local phases than upstream used.

Our repo already has important preparation from PR #1317:

- CPU-side `CDSGraphManagerPool` contexts.
- phase-local rendering state.
- main/rain/sun calculation separation.
- parallel sun cascade gathering.
- renderable locking.
- current `mt_calculate` and `mt_render` console controls.

At the start of this port, our repo still had the global `CBackend RCache` in `src/Layers/xrRender/R_Backend.cpp` / `R_Backend.h`, and many paths still called `HW.pContext` directly. The completed port removes that limitation.

Recommended scope:

- port backend ownership and command-list context plumbing first
- keep R1/R2/R3 on immediate command-list behavior
- enable real deferred contexts only for `RENDER == R_R4`
- defer broad parallel render expansion until serial command-list routing is stable
- treat OpenXRay GL-only changes as non-applicable unless a local GL target exists

## Local Architecture Notes

OpenXRay's `D3DXRenderBase` is closest to our `IRenderDeviceRender` plus `dxRenderDeviceRender` split from PR #1321.

Local adaptation should use:

- `src/Include/xrRender/RenderDeviceRender.h` for public renderer-device interface hooks.
- `src/Layers/xrRender/dxRenderDeviceRender.h/.cpp` for command-list/context pool lifetime.
- `src/Layers/xrRender/r__dsgraph_manager.h/.cpp` for CPU dsgraph context allocation.
- `src/Layers/xrRender/R_Backend.h` and backend runtime headers for command-list state.
- `src/Layers/xrRenderPC_R4` for DX11 deferred-context-specific execution.

Important local difference:

- Our `CDSGraphManagerPool` currently documents that graph context IDs are CPU-only and must not identify D3D contexts.
- PR #1331 will require either adding a separate render-command context ID to `CBackend`, or carefully extending the pool so CPU graph IDs and DX11 command IDs are mapped without becoming the same concept accidentally.
- Prefer a separate R4-only command-list allocation layer in `dxRenderDeviceRender`, then attach a `CBackend` command ID to each graph context when recording is needed.

## Implementation Phases

The phases below preserve upstream commit order, while grouping tiny build/style fixes with their relevant feature checkpoint.

### 1. `73b423eb9` - Remove the Global Backend Instance

Status: complete locally. See `OPENXRAY_PR_1331_PHASE1_PROGRESS.md` and `OPENXRAY_PR_1331_73B423EB9_SUBPLAN.md`.

Upstream change:

- removes the exported global `CBackend RCache`
- changes `RCache` into a macro for `RImplementation.get_imm_context().cmd_list`
- adds `CBackend cmd_list` to each dsgraph context
- routes render mode helpers through an explicit `CBackend&`
- moves light-material state fields into `CBackend`
- initializes backend sub-objects from the owning `CBackend`

Local relevance:

- directly relevant and foundational
- our repo still has `extern ECORE_API CBackend RCache` and `CBackend RCache`
- our dsgraph contexts currently do not own a backend command list

Local action:

- add `CBackend cmd_list` to `CDSGraphManager`
- expose immediate command list from `CDSGraphManagerPool::get_immediate_context()`
- replace the global instance with a compatibility macro only after the immediate context exists everywhere
- add public `CBackend& get_imm_command_list()` or equivalent to `IRenderDeviceRender` / `dxRenderDeviceRender` if needed by engine code
- update `rmNear`, `rmFar`, and `rmNormal` style helpers to accept `CBackend&`
- update backend helper classes (`xforms`, `tree`, `hemi`, DX state managers) so they operate on their owning backend instead of assuming global `RCache`

Decision for this commit:

- follow the intent strictly
- keep the macro temporarily for compatibility
- do not attempt to convert every `RCache` call manually in one pass

### 2. `a021e5281` - Remove Direct DX11 Immediate Context Access

Status: complete locally. See `OPENXRAY_PR_1331_A021E5281_SUBPLAN.md`.

Upstream change:

- adds `CHW::get_context(context_id)`
- creates DX11 deferred contexts
- stores context ID in `CBackend`
- replaces backend runtime `HW.pContext` calls with `HW.get_context(context_id)`
- keeps query readback on the immediate context
- updates state managers, SRV managers, constant buffers, screenshots, ImGui, and compute helpers to route through the correct context

Local relevance:

- directly relevant for R4 only
- the pre-port code had many direct `HW.pContext` calls in R4 and shared DX11 code
- DX10/R3 must not be accidentally pulled into DX11 deferred-context behavior

Local action:

- under `#if RENDER == R_R4`, add an R4-only DX11 context pool:
  - immediate context ID
  - worker/deferred context IDs
  - `get_context(id)`
  - create/release deferred contexts in device lifetime
- add `CBackend::context_id`
- update DX11 backend runtime to use the backend's `context_id`
- keep `QueryHelper` on immediate context
- update `ComputeShader`, screenshots, state managers, constant buffers, and resource apply code incrementally
- leave R1/R2/R3 on existing immediate device behavior

Decision for this commit:

- follow strictly for R4
- guard with `RENDER == R_R4` where code is shared
- do not require R3/DX10 to create deferred contexts

### 3. `24f4dba5b` - Render Task Lifecycle

Status: complete locally.

Upstream change:

- changes render phases from `calculate()`/`wait()` to `run()`/`sync()`
- lets a render phase create a calculate task and optional render task
- separates `calculate`, `render`, and `flush`
- invalidates command-list state when graph contexts reset

Local relevance:

- our code already has separated calculation and render phases
- this commit is still relevant because `flush()` becomes the point where worker command lists are submitted and resources are restored

Local action:

- audit current `CRender::Calculate` and `CRender::Render`
- align local phase names only if it reduces confusion
- add explicit `flush` hooks for rain and sun command-list submission
- ensure graph context reset invalidates the attached `cmd_list`
- keep main render on immediate context at first

Local result:

- added explicit `sync_rain`, `sync_sun_cascades`, and empty `flush_*` hooks
- raw rain/sun render functions no longer own calculation waits
- render loops call the sync wrappers, matching upstream's `sync()` lifecycle split
- added the R4 sun render-task lifecycle hook, but guarded actual scheduling because sun rendering still reaches shared `RCache`/constant-buffer paths
- `sync_sun_cascades()` renders inline even when `o.mt_render` is enabled until later command-list routing phases make worker rendering safe
- `sync_rain()` also renders inline; rain worker rendering is deferred for the same shared backend/render-target safety reason
- `CBackend::Invalidate()` restores `context_id` to `CHW::IMM_CTX_ID`
- `flush_sun_cascades()` is the post-render lifecycle hook; it remains empty until later command-list submission commits
- rain/main remain on the sync-only path, matching this commit's behavior for those phases

Decision for this commit:

- follow behavior, not necessarily names
- keep the draw-task hook present but inactive; `o.mt_render` must not spawn worker rendering until later command-list submission phases

### 4. `5204d1462` - Pass Command Lists Through Render Phases

Status: complete locally as serial command-list plumbing. See `OPENXRAY_PR_1331_5204D1462_SUBPLAN.md`.

Upstream change:

- initializes/destroys every context command list
- calls frame begin/end on every command list
- changes many render target and draw helpers to accept `CBackend& cmd_list`
- updates visuals, particles, detail rendering, skeletons, dsgraph rendering, lights, and R4 render target phases to use the provided command list
- removes backend-owned global DX11 state managers that were still effectively global after #1321

Local relevance:

- directly relevant and large
- this is the phase that makes worker command lists practical
- this must be adapted around our existing `dxRenderDeviceRender` from #1321

Local action:

- in `dxRenderDeviceRender`, iterate command lists for:
  - `OnDeviceCreate`
  - `OnDeviceDestroy`
  - `SetupStates`
  - `Begin` / `End`
  - `SetCacheXform` and `SetCacheXform_prev`
- convert render target APIs to accept `CBackend&`:
  - `u_setrt`
  - `phase_smap_*`
  - `phase_accumulator`
  - `phase_rain`
  - `draw_rain`
  - `accum_direct_*`
  - light marker helpers
- convert renderable/visual methods that currently rely on global `RCache` to either:
  - use the graph's `cmd_list`, or
  - keep using immediate `RCache` only when known immediate-only
- update `DetailManager::Render`, dsgraph render methods, skeleton rendering, wallmarks, particles, and light visibility to accept/use explicit command list

Decision for this commit:

- split locally into several mechanical patches
- keep old `RCache` macro as escape hatch during conversion
- do not enable parallel draw at this commit stage
- OpenXRay already creates real DX11 deferred contexts here, but this commit does not yet submit them with `FinishCommandList` / `ExecuteCommandList`
- local port intentionally keeps rendering serial and treats `r2_mt_render` as gated until later command-list execution/resource-isolation commits are ported

### 5. `3e73ad78f` - R4 RT/DS Array Support

Status: implemented locally as R4/DX11 array-view infrastructure.

Upstream change:

- lets `CRT::create` create texture arrays
- adds slice read/write selection for render targets and depth-stencil targets
- creates SRVs and DSVs for all slices and per-slice access
- prepares these for cascaded shadow maps so later commits can bind separate slices

Local relevance:

- directly relevant for parallel R4 sun cascades
- not needed for R1/R2/R3
- local `CRT` / `CTexture` now supports all-slice and per-slice DX11 SRV/DSV selection

Local action:

- add optional `slices_num` to `CRT::create` and `resptrcode_crt::create`
- for R4/DX11:
  - create texture arrays when `slices_num > 1`
  - create all-slice and per-slice SRVs
  - create all-slice and per-slice DSVs for depth textures
  - add `set_slice_read(slice)` and `set_slice_write(slice)`
- keep DX9/DX10 compatible overloads intact
- keep `rt_smap_depth` single-slice at this commit; switching cascade rendering to array slices needs the later call-site work that chooses read/write slices

Decision for this commit:

- follow for R4
- add compatibility overloads so existing call sites keep compiling
- preserve the existing `useUAV` overload from this repo while adding the slice-count overload

### 6. `7af402afa` - Context Annotations

Status: implemented locally.

Upstream change:

- makes PIX/GPU event wrappers context-aware
- annotates dsgraph render sections through the command list

Local relevance:

- useful for profiling and debugging after deferred contexts exist
- not functionally required for first stable render

Local action:

- add `CBackend::gpu_mark_begin/end`
- route DX11 annotation through the backend's context annotation object
- add `PIX_EVENT_CTX(cmd_list, name)` helper equivalent
- keep existing `PIX_EVENT` for immediate-only paths

Decision for this commit:

- implement after command-list routing compiles
- use it to verify worker contexts in GPU captures
- final state: annotations are backend-owned and queried from each backend's mapped DX11 context, including deferred sun/rain contexts
- note: upstream `7af402afa` changes `dxPixEventWrapper` to call `CBackend::gpu_mark_begin/end`, but those methods are actually introduced later by `509c1bf70`; local port pulled a guarded implementation forward so this phase compiles independently

### 7. `509c1bf70` - Parallel Sun and Rain Recording

Status: complete locally, with a deferred SSFX grass-shadow artifact documented in `OPENXRAY_PR_1331_509C1BF70_SUBPLAN.md`.

Upstream change:

- allocates command-list contexts for rain and sun
- records rain/sun shadow-map passes on worker command lists
- submits command lists in `flush`
- keeps accumulation on immediate context
- exposes immediate command list to engine/UI/font paths
- removes some direct context state from HW and moves it behind backend/context APIs
- defines `CBackend::gpu_mark_begin/end` for the backend-owned annotation path that `7af402afa` already started using

Local relevance:

- directly relevant
- our current rain was intentionally kept serial earlier to reduce confusion
- with real command lists, this can be reintroduced in a controlled way

Local action:

- first implement serial explicit-command-list sun/rain
- then enable R4-only worker command-list allocation when `o.mt_render` is true
- rain:
  - record shadow-map draw into worker command list
  - submit in `flush`
  - perform rain accumulation/draw on immediate command list
- sun:
  - record each cascade into its own worker command list
  - initially submit before cascade accumulation during worker enablement
  - move `accum_direct_cascade` onto the cascade command list in Phase 12 before final submission
- keep `r2_mt_render` visible only for R4

Decision for this commit:

- follow but gate aggressively
- default can remain serial until runtime profiling proves the path is stable

### 8. `5ec73384d`, `990b139d4`, `e6767de26` - Renderer Build Fixes

Status: complete locally as an audit-only compatibility checkpoint.

Upstream change:

- fixes R1, R2, and GL after explicit command-list changes
- limits `r2_mt_render` to R4
- adapts old renderers that cannot use deferred contexts

Local relevance:

- R1/R2/R3 compatibility is important
- GL changes are likely not applicable unless our tree has an active GL target

Local action:

- after each major phase, audit:
  - R1 paths still use immediate command list
  - R2/R3 paths compile without deferred-context symbols
  - `r2_mt_render` is only exposed/effective on R4
  - shared headers do not require DX11-only types outside R4

Decision for these commits:

- treat as compatibility checkpoints
- skip GL-only edits if no local GL target exists

Local result:

- No source changes were required; user validation confirms all current renderer projects compile.
- `5ec73384d` mainly repairs R1 after shared backend signatures changed. Local R1 already passes its immediate `CBackend&` through target-size, viewport, constant-binding, graph, and detail-render paths, so copying upstream's temporary `RCache` substitutions would undo the explicit-backend port.
- `990b139d4` mainly repairs R2 signatures and supplies immediate-only fallbacks for APIs introduced by R4. Local R2 already exposes the matching `CBackend&` render-target helpers and keeps scalar target dimensions, which is appropriate because it has no deferred contexts.
- Local R3 remains a single-context DX10 renderer with `CHW::IMM_CTX_ID == 0`; it uses the explicit backend APIs without requiring DX11 deferred-context state.
- `r2_mt_render` is registered and copied into renderer options only for `RENDER == R_R4`.
- Shared `CBackend` context IDs, annotations, compute submission, RT slices, and deferred submission remain guarded by `USE_DX10`/`USE_DX11` as appropriate.
- `e6767de26` is not applicable because this repository has no `xrRenderGL` or `xrRenderPC_GL` target.
- Later old-renderer CSM behavior remains Phase 10 work; this checkpoint only confirms that current R1/R2/R3 interfaces do not inherit R4 deferred-context requirements.

### 9. `68decad6c` and `9b85ab227` - Exit and Wallmark Stabilization

Status: complete locally.

Upstream change:

- removes a DX11 texture release path that could hurt exit stability
- prevents wallmark rendering from disturbing global transforms

Local relevance:

- wallmark xform pollution is relevant once render phases use independent command lists
- exit stabilization should be checked against our existing texture lifetime code

Local action:

- audit `dx11SH_Texture.cpp` destruction against upstream
- update `WallmarksEngine.cpp` so wallmark rendering saves/restores or uses command-list-local transforms
- avoid mutating immediate `RCache.xforms` from worker-rendered wallmark paths

Decision for these commits:

- port the wallmark fix if local code still mutates global xforms
- port exit fix only if the same release pattern exists locally

Local result:

- Ported `9b85ab227`: wallmark rendering now applies its shifted projection and view through the immediate `CBackend` without modifying `Device.mProject` or `Device.mView`.
- The immediate backend is restored from the unchanged Device matrices after wallmark rendering.
- `68decad6c` does not require a matching source change in this tree. Sequence and GIF textures assign borrowed `m_pSRView` aliases, so clearing those aliases after their owners are released and before the common release path prevents a second release.
- DX11 array textures also use explicit alias checks before releasing `m_pSRView`, `srv_all`, and per-slice SRVs; removing the common release as upstream did would leak independently owned non-array views here.
- The local `_RELEASE` macro and buffer statistics helpers already tolerate null volumetric buffers, so upstream's explicit R2 null checks are redundant.
- Runtime validation remains shutdown, level unload, and wallmark-heavy scenes; compilation was intentionally left to the user.

### 10. `1a1f004a8` - CSM Fallback for Old Renderers

Status: complete locally; runtime validation remains for R2/R3 CSM.

Upstream change:

- introduces `support_rt_arrays`
- uses RT/DS array path only where supported
- keeps old cascade accumulation behavior for renderers without RT arrays
- changes sun cascades to fixed-size array in the new path

Local relevance:

- directly relevant because only R4/DX11 deferred contexts can rely on RT arrays
- R2/R3 must keep old CSM behavior

Local action:

- add `o.support_rt_arrays`
- set it true only for R4/DX11 with RT array implementation
- branch sun render:
  - if arrays supported, render cascades first, then accumulate after command-list submission
  - if not supported, accumulate each cascade before moving to the next
- keep `r2_mt_render` disabled for non-R4

Decision for this commit:

- follow closely
- this is the main guard preventing old-renderer regressions

Local result:

- Added `o.support_rt_arrays` to R2, R3, and R4 renderer options.
- R2 and R3 set the capability to `false`; R4 sets it to `true` and uses it to choose the `rt_smap_depth` slice count.
- Replaced dynamically sized sun-cascade vectors with fixed-size `xr_array` storage based on `light::DirectionalDataCount`.
- Consolidated cascade accumulation in `CRender::accumulate_cascade()`.
- R2/R3 now render one cascade into their single shadow map, release/invalidate the graph context, and accumulate that cascade immediately through the immediate backend before rendering the next cascade.
- R4 retains the array path: all cascades record into separate slices first. Phase 10 initially submitted before immediate accumulation; Phase 12 later appends accumulation to each deferred command list before its single submission.
- Old-renderer `phase_smap_direct*` calls now receive the actual cascade index instead of always receiving `SE_SUN_FAR`.
- Min/max shadow-map generation is restricted to `SE_SUN_NEAR`, matching upstream instead of repeating for every fallback cascade.
- `r2_mt_render` remains exposed and effective only for R4.
- The local explicit `RCache.Invalidate()` behavior is preserved. Phase 12 performs the immediate-backend invalidation after the cascade submissions because graph execution changes device state outside that backend cache.
- Compilation was intentionally not run per user request.

### 11. `e7cf2d7ad`, `4502a7b92`, `dfb964679` - Parallel Cascade Stabilization

Status: complete locally (source validation only; compilation intentionally left to the user).

Upstream change:

- resets state around light rendering
- parallelizes sun cascade render recording
- stabilizes per-context depth views and min/max shadow-map generation
- removes final context cleanup from the wrong place
- does minor cleanup

Local relevance:

- relevant after phases 4-10
- must not be attempted before command lists, RT arrays, and fallback guards exist

Local action:

- add state reset where light rendering leaves stale state
- only parallelize cascade rendering after serial command-list sun path is stable
- keep min/max SM generation on immediate context unless proven safe on worker context
- verify context release/submission order:
  - worker records shadow map
  - worker command list submitted
  - immediate context invalidated
  - submitted worker context released
  - immediate generates near min/max data and accumulates the cascade

Decision for these commits:

- followed after the serial deferred-context validation point
- `r2_mt_render` remains the runtime gate for parallel cascade recording; RT-array support is also required

Local result:

- R4 sun cascade recording uses `xr_parallel_for` when `r2_mt_render 1` and RT arrays are supported; the serial path remains active for `r2_mt_render 0` and for R2/R3.
- Shadow depth-slice selection is stored per D3D backend context. Worker sun/rain paths and shadow-light setup resolve the DSV through `cmd_list.context_id`.
- `CRT::pZRT` is retained as an immediate-context compatibility alias for legacy immediate-only render-target call sites. Worker paths never mutate or consume this alias.
- Shadowed-light rendering resets the immediate D3D state and invalidates the matching backend cache before continuing, corresponding to `e7cf2d7ad`.
- The global shadow-light slice write was removed from `render_lights`; `phase_smap_spot` now selects slice 0 for its own command context.
- The temporary upstream constant-table lock was ported with an owned `xrCriticalSection` and copy-safe construction. It can be removed once constant tables are immutable or fully backend-owned.
- Phase 11 submitted sun command lists before immediate min/max generation and cascade accumulation. Phase 12 supersedes that temporary boundary: both operations are now appended to the owning cascade backend before its single submission.
- The final `set_slice_read(-1)` / `set_slice_write(-1)` cleanup was removed because context-local write selection is overwritten by the next pass and must not race across workers.
- The R2 near-cascade clear rectangle now indexes `L->X.D[sub_phase]`, corresponding to `dfb964679`.
- `dx10State` already had a non-`explicit` constructor, and R4 target height already used `cmd_list.context_id`; no additional local changes were needed for those cleanup hunks.
- Context release remains in cascade accumulation after submission. The upstream `cleanup_contexts()` relocation has no direct call-site equivalent here: worker leases are released explicitly, graph storage is cleared when a context is leased again, and end-of-frame backend-state cleanup is already centralized in `CDSGraphManagerPool::on_frame_end()`.
- `git diff --check` passes. The project was not compiled per the standing request.

### 12. `ad4cbc9b5` and `01b770350` - `set_pass_targets` and Stabilization

Status: complete locally.

Upstream change:

- moves render-target binding and viewport sizing into `CBackend::set_pass_targets`
- tracks current RT width/height per command list
- reduces repeated `u_setrt` boilerplate
- applies stabilization in direct accumulation paths

Local relevance:

- highly useful once `CBackend` is command-list-owned
- our target size queries and render target state are still global-ish in many places

Local result:

- Added `curr_rt_width`, `curr_rt_height`, and `CBackend::set_pass_targets` for DX9 and the shared DX10/DX11 backend runtime.
- `set_pass_targets` derives dimensions from the primary color target, or the depth target when no color target is present, binds up to three color targets plus depth, and establishes the full-target viewport on the same backend.
- DX11 depth binding resolves the DSV through `cmd_list.context_id`; it does not use the immediate-context compatibility alias.
- R2/R3/R4 spot shadow setup, R3/R4 direct shadow setup, R4 rain setup, and R4 sun cascade setup now use the helper. Atlas and rain passes still apply their custom viewport after the full-target viewport.
- R2 retains direct `IDirect3DDevice9::Clear` calls because this codebase has no DX9 implementation of `CBackend::ClearZB`; target binding and viewport ownership still go through the backend helper.
- The broad `CRenderTarget::u_setrt` API was not rewritten. Upstream only introduces `set_pass_targets` at the shadow-pass call sites in this commit, and legacy immediate passes still depend on the existing overloads.
- R4 min/max generation and direct cascade accumulation now record on the same cascade backend as shadow rendering. The command list is submitted once after accumulation, then its graph lease is released.
- The immediate backend is invalidated once after all cascade submissions before restoring world/view/project transforms.
- R2/R3 retain their existing immediate accumulation path.
- Existing R4 spot-light `ClearState` and backend invalidation ordering is preserved before target binding; this is a local safety requirement established during earlier stabilization.
- The existing MSAA accumulator workaround still performs one immediate `OMSetRenderTargets` call while the first cascade backend is being recorded. This matches the upstream state at `01b770350` (including its context-routing TODO) and is left for a later focused cleanup.
- Static signature/call-site checks and `git diff --check` pass. The project was not compiled per the standing request.

Decision for these commits:

- ported with local DX9 clear handling and the existing R4 state-reset safeguards preserved

### 13. `9ccf11e25` - Occlusion Query Locking

Status: complete locally.

Upstream change:

- adds a lock around occlusion query begin/end/get management

Local relevance:

- relevant because query management may be touched from multiple render/task paths after command-list work

Local result:

- Added an owned `xrCriticalSection` to `R_occlusion`.
- `occq_begin`, `occq_end`, and `occq_get` now hold an `xrCriticalSectionGuard` across query-handle validation, query API access, and pool/used/free-ID bookkeeping.
- The lock in `occq_get` intentionally remains held during the bounded GPU-result wait, matching upstream and preventing another thread from recycling the same query while its result is pending.
- The recovery path in `occq_begin` can still call `occq_destroy` and `occq_create` safely because those helpers do not acquire the same lock recursively.
- `occq_create` and `occq_destroy` remain lifecycle operations expected to run while rendering is stopped. `occq_refresh` and `occq_stats` have no local callers and were left unchanged, matching the upstream commit scope.
- Query API routing is otherwise unchanged; this phase only serializes management of the shared query containers and handles.
- Static call-site checks and `git diff --check` pass. The project was not compiled per the standing request.

Decision for this commit:

- ported using the repository-native `xrCriticalSection` / `xrCriticalSectionGuard` pair

### 14. `8beba3c7c` and `bd7808b7f` - Style and Old Cascade Alignment

Status: complete locally.

Upstream change:

- style-only command-list signature cleanup
- aligns old cascade code with the newer command-list and CSM changes

Local relevance:

- `8beba3c7c` is mechanical reference-style churn; its only non-whitespace addition is an upstream target-size TODO already superseded by this port's command-list-aware target API
- the dedicated upstream `render_sun_old` path and `oldshadowcascades` option do not exist locally; R2 uses the shared cascade implementation
- two R2 compatibility helpers still contained behavior addressed by `bd7808b7f`

Local action:

- skip pure style churn
- use `X.D[sub_phase]` rather than cascade zero in R2 `accum_direct`
- route R2 `phase_smap_direct` target setup through `CBackend::set_pass_targets`, retaining explicit `set_ZB` for the raw non-HW DX9 depth surface
- keep the unified local sun lifecycle unchanged; its non-array R2/R3 fallback already renders and accumulates each cascade in order

Decision for these commits:

- do not port style churn
- port the two applicable R2 cascade/target alignments
- skip the unavailable `render_sun_old` lifecycle hunks rather than recreating a retired parallel implementation
- project compilation remains delegated to the user; static verification only

### 15. `bc3b0feda` and `2dca91763` - Resource Refcount and Initialization Cleanup

Status: complete locally.

Upstream change:

- replaces `xr_resource::dwReference` with atomic `ref_count`
- restores/ensures virtual destructor
- removes a temporary constant-table lock after base resource refcounting is made thread-aware
- makes `CMatrix`, `CConstant`, and `WaveForm` use proper member initializers instead of `memset(this, 0, ...)`
- disables broken static geometry parallel collection

Local relevance:

- the local resource count was already atomic, but still used the old `dwReference` API and lacked polymorphic base destruction
- `CMatrix` and `CConstant` still cleared their complete object storage, which is invalid once `xr_resource` has a virtual destructor and also overwrote already-constructed base members
- the constant-table lock added during cascade stabilization now matches the temporary lock removed by `bc3b0feda`
- local dsgraph construction has no static-geometry `parallel_for` path to disable

Local action:

- renamed the atomic resource counter to `ref_count` across the intrusive pointer, resource managers, and local direct users
- retained the local relaxed increment/acquire-release decrement ordering and zero-on-copy semantics instead of copying a live intrusive count
- restored the virtual `xr_resource` destructor and explicitly initialized local `xr_resource_flagged` members
- replaced whole-object initialization in `CMatrix` and `CConstant` with member initializers and moved `WaveForm` defaults to its members
- removed the temporary `R_constant_table` critical section and made lookup methods const
- applied the upstream `i_Sampler` const-correctness and removed the unused `sbones_array` declaration
- confirmed static geometry collection is already serial locally

Decision for these commits:

- ported with the repository's existing atomic type and memory-order policy
- no static-geometry change was required
- project compilation remains delegated to the user; static verification only

## Proposed Local Milestones

### Milestone A - Context-Owned Backend, Serial Rendering

Includes phases 1-4 in serial mode only.

Completion criteria:

- no global `CBackend RCache` instance remains
- immediate `RCache` macro/function resolves to immediate context `cmd_list`
- graph contexts own backend state
- immediate backend creation/setup runs through `dxRenderDeviceRender`; worker backend creation/setup and non-R1 teardown run exactly once through `CDSGraphManagerPool`
- R1/R2/R3/R4 still render with no parallel draw enabled

### Milestone B - R4 Deferred Context Infrastructure

Includes phases 2, 5, 6, and required parts of 8.

Completion criteria:

- R4 creates and destroys DX11 deferred contexts
- backend runtime uses `HW.get_context(context_id)`
- direct `HW.pContext` usage is limited to immediate-only operations or intentionally documented exceptions
- RT/DS arrays compile and work for R4
- non-R4 renderers do not see DX11 deferred-context symbols

### Milestone C - R4 Sun/Rain Command List Recording

Includes phases 7, 10, 11, and 12.

Completion criteria:

- serial explicit-command-list sun/rain path is stable
- R4 `mt_render` can record rain and sun cascade shadow maps into worker command lists
- sun command lists submit after command-list-owned accumulation; immediate state is invalidated before subsequent immediate rendering
- RT array path is used only when supported
- old renderers use fallback CSM behavior

### Milestone D - Stabilization and Thread-Safety Cleanup

Includes phases 9, 13, 14, and 15.

Completion criteria:

- wallmarks do not leak xform state
- occlusion query management is locked
- resource refcounts are thread-safe if needed
- constant/matrix/waveform initialization no longer depends on unsafe whole-object memset
- old cascade code is either absent or aligned with command-list signatures

## Validation Checklist

User-side compile and runtime validation:

- R1, R2/R3, and R4 compile
- R4 launches with `r2_mt_render 0`
- R4 launches with `r2_mt_render 1`
- `r2_mt_calculate 0/1`
- `r2_mt_calculate_lights 0/1`
- sun on/off
- rain on/off
- sunshafts on/off
- MSAA on/off
- level reload
- game exit
- screenshot and async screenshot
- ImGui/debug UI if enabled
- HUD model and first-person body visibility stable
- no shadow flicker on HUD model
- no CSM regression on R2/R3

Code checks:

- `rg "CBackend RCache" src`
- `rg "extern.*RCache" src`
- `rg "HW\\.pContext" src/Layers/xrRender src/Layers/xrRenderPC_R4`
- `rg "r2_mt_render" src/Layers/xrRender/xrRender_console.cpp`
- `rg "set_slice_read|set_slice_write" src/Layers`
- `rg "set_pass_targets" src/Layers`

Expected end state:

- no real global backend instance
- only intentional immediate-context compatibility remains
- direct `HW.pContext` usage is rare and documented
- R4 sun/rain always record and submit deferred command lists; runtime `mt_render` controls whether recording runs on worker threads
- non-R4 renderers do not allocate deferred contexts

## Risk Notes

- This PR touches almost every render path. A large one-shot port would be painful to debug; keep serial validation points.
- `RCache` as a macro is convenient but dangerous. It should mean "immediate command list" only, not "current worker command list."
- `CDSGraphManagerPool` IDs and DX11 deferred-context IDs should not be silently conflated in our repo. If they share numeric values, document and enforce the mapping.
- RT/DS arrays are R4/DX11-only. Shared renderer code must guard them with `RENDER == R_R4`.
- Constant/resource refcount changes are cross-cutting; do them after command-list routing is stable.
- Parallel sun/rain draw should remain easy to disable while testing.

## Completion Criteria

The PR #1331 port is complete when:

- backend state is context-owned rather than globally owned
- R4 has real deferred contexts and can submit command lists
- sun/rain shadow-map recording can use worker command lists when enabled
- old renderers keep immediate-context fallback behavior
- RT/DS arrays are correctly guarded and used for R4 CSM
- resource/query/thread-safety stabilization commits are either ported or explicitly judged not applicable
- image remains stable across sun, rain, HUD, MSAA, level reload, and game exit testing

## Final Acceptance Audit

Static source audit completed on 2026-08-06 against OpenXRay merge commit `dfa2bdc3fe34f3e000468b6adaed2fe919244c6b`.

- Milestones A-D meet their source-level completion criteria.
- `RCache` resolves to the immediate graph backend; no global `CBackend RCache` object remains.
- R4 owns one immediate and four deferred DX11 contexts with an explicit graph-to-DX11 context mapping.
- Sun and rain use deferred command lists in serial mode and worker-thread recording when `r2_mt_render` is enabled.
- R2/R3 retain immediate-context behavior and do not allocate DX11 deferred contexts.
- Backend creation/setup now initializes the immediate backend through `dxRenderDeviceRender` and worker backends through `CDSGraphManagerPool`, avoiding duplicate initialization.
- Context-aware render-target, constant, texture, state, annotation, RT/DS array, wallmark, occlusion, and resource-lifetime changes are present.
- The accepted residual issue is the view-dependent SSFX grass-shadow artifact with `ps_ssfx_grass_shadows.x > 0` and `r2_mt_render 1`, documented in `OPENXRAY_PR_1331_509C1BF70_SUBPLAN.md` for later investigation:
  -  R4 worker recording has a remaining local SSFX grass-shadow artifact:
    - trigger: `r2_mt_render 1` with `ps_ssfx_grass_shadows.x > 0`
    - symptom: a subset of detail shadows flickers or is missing depending on camera angle; ordinary sun shadows remain stable
    - stable controls: `r2_mt_render 0` and `ps_ssfx_grass_shadows.x == 0`
    - `r2_mt 0` does not remove the artifact, which rules out the HOM worker path as its cause
    - attempted HOM ordering and detail-state experiments did not resolve it and were reverted
    - revisit after the later parallel-cascade stabilization phases; likely audit points are the local detail-only mutable render state and the camera-SSA-dependent `var_id == 0` bucket that is currently omitted during `PHASE_SMAP`
    - OpenXRay does not contain this repo's SSFX grass-shadow extension, so this needs a local adaptation rather than a strict upstream copy
- Compilation and final runtime coverage remain user-owned; this audit intentionally performs static checks only.
