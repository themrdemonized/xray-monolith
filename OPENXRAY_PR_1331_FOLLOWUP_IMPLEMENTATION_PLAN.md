# OpenXRay PR #1331 Follow-Up Stabilization Plan

Upstream range: `fc6ad72e13da13d2b6053becc21d82ba652e5ed4..02a65d0b8304593d43d09caf93d14e60f8eb210e`

Reference endpoint: `02a65d0b8304593d43d09caf93d14e60f8eb210e` - `Enabled parallel rendering by default`

Local prerequisite: completed `OPENXRAY_PR_1331_IMPLEMENTATION_PLAN.md`

Theme: close the remaining correctness gaps between the completed local #1331 port and the later OpenXRay state that enabled parallel calculation and rendering by default.

## Scope

The endpoint commit does not contain a renderer fix. It only changes:

```cpp
ps_r2_mt_calculate = 1;
ps_r2_mt_render = 1;
```

This follow-up must therefore validate the relevant fixes accumulated before that switch instead of porting `02a65d0b8` immediately.

Required work:

- restore occlusion-query capacity parity with the #1331 context count
- port on-demand occlusion-query growth so exhaustion cannot destroy active queries
- verify graph reset and shadow-map array lifetime behavior
- verify current-frame detail visibility and validate the MT grass-shadow ordering fix
- verify shadow-light task captures and serial fallback behavior
- run a serial/parallel stability matrix before changing defaults

Deliberate local policy:

- `r2_mt_calculate_lights` remains a separate local control and stays disabled by default
- R1/R2/R3 remain immediate-context renderers
- real deferred command-list recording remains R4-only
- do not enable `r2_mt_render` by default until the grass-shadow ordering fix passes the full runtime matrix

## Relevant Upstream Commits

Required or directly relevant:

1. `481d4dc8e` - `Fixed resources leak in renderers`
2. `41cd172e2` - `xrRender_R4: properly support both multisampled and array SRVs/UAVs/DSVs`
3. `4383e548b` - `DetailManager.cpp: use the latest data from current frame to create grass frustum`
4. `3a5155740` - `dx11SH_RT.cpp: specify n_slices when resetting CRT`
5. `4987250c5` - `r__occlusion.cpp: create queries on-demand`
6. `2495753ee` - `Fix crashes due to dangling reference`
7. `f1d9682a2` - `r2_R_lights.cpp: call task function directly`
8. `02a65d0b8` - `Enabled parallel rendering by default`

Relevant but not required for correctness in this follow-up:

- `18a42d33a` - sun calculation container reservations; performance-only
- `136bf5e3d` - earlier HOM dispatch after camera update
- `2d5310ba1` - earlier detail calculation dispatch after camera update
- `094014697` - Tracy/global-HW deferred-context initialization cleanup
- `a74f6dc93` - stops rain settings from being overwritten every frame; the offending assignments are absent locally

## Implementation Phases

### 1. Graph Reset and Shadow-Map Array Baseline

Upstream commits: `481d4dc8e`, `41cd172e2`, `3a5155740`

Status: implementation and source audit complete; runtime validation pending.

Goal: prove that pooled graph reuse and R4 shadow-map arrays preserve no stale allocations, views, slices, or backend state across frames and device reset.

Tasks:

- Confirm `RGraph.clear()` releases graph storage when a context is destroyed/reset, while render-time queue clearing can retain capacity intentionally.
- Confirm every leased `CDSGraphManager` invalidates its `CBackend` before reuse.
- Confirm `CRT::reset_end()` recreates the target with its original `n_slices`.
- Confirm the sun shadow-map texture creates:
  - one all-slices SRV/DSV where required
  - one per-slice SRV/DSV for every cascade
  - per-context writable slice state
- Confirm sun/rain command-list submission restores the immediate backend's readable slice and invalidates stale bindings.
- Compare the local SRV/DSV descriptor setup with `41cd172e2`.
- Keep full MSAA-array support optional unless a local render target actually combines `SampleCount > 1` with `n_slices > 1`.

Local result:

- `CDSGraphManager::clear()` calls `RGraph.clear()` with the default freeing policy, which uses `clear_and_free()` for retained render queues. Render-time queue consumption can still request the non-freeing specialization intentionally.
- Context allocation clears the leased graph, invalidates its backend, then assigns the requested command-context ID before capture begins.
- `CRT::reset_end()` already preserves `n_slices`, and R4 creates the sun shadow map with three slices and `SampleCount == 1` when render-target arrays are supported.
- R4 already owns all-slices and per-slice DSVs, per-context writable DSV selection, and all-slices/per-slice SRVs for the cascade array.
- `CTexture` now also creates a slice-0 SRV for the single-slice fallback. This matches upstream behavior and makes unconditional `set_slice_read(0)` calls valid when render-target arrays are unavailable.
- Sun and rain submissions invalidate the immediate backend after executing deferred command lists. Sun selects the required cascade SRV before accumulation; rain explicitly restores slice 0 before recording its shadow pass.
- Full multisampled-array SRV/DSV support from `41cd172e2` is not ported in this phase because the local sun shadow target always uses `SampleCount == 1`; no local target currently combines multiple samples with multiple slices.

Validation:

- R4 with MSAA off and on
- repeated `vid_restart`
- repeated level load/unload
- shadow-map size changes
- verify all three sun cascades after restart
- inspect the D3D11 debug layer for invalid view-dimension or bound-resource warnings

Completion criteria:

- no stale graph packets survive context reuse
- all cascade slices are recreated and selected correctly
- no regression when `mt_render` is disabled
- no required non-MSAA array behavior remains missing

### 2. Current-Frame Detail Visibility and Grass Shadow Consistency

Upstream commits: `4383e548b`, with scheduling context from `136bf5e3d` and `2d5310ba1`

Status: complete.

Goal: ensure detail visibility, instance animation, shadow rendering, and the active camera all consume one coherent frame snapshot.

Tasks:

- Trace when these values are captured relative to detail calculation and sun command-list recording:
  - `vCameraPosition`
  - `vCameraPosition_saved`
  - `mFullTransform`
  - `mFullTransform_saved`
  - detail visibility lists
  - grass-bender and wind animation data
- Verify that `mFullTransform_saved` is the current frame's stable render snapshot, not the previous frame, at every detail task entry point.
- Remove the unused `View_old` path only after confirming it has no intended fallback role.
- Compare `mt_render 0` and `mt_render 1` detail visibility for the same fixed camera and frame.
- Check whether main, sun, rain, or light detail rendering mutates shared visibility lists or animation constants after another context has started recording.
- Keep `m_render_guard` or replace it only when per-pass detail state is isolated.
- Determine whether `details_clear()` can race with any deferred detail draw or remove items needed by another cascade.
- Use the OpenXRay current-transform change as behavioral guidance, not as a blind one-line replacement.

Local result:

- The local `mFullTransform_saved` and `vCameraPosition_saved` values are written from the current camera immediately before `PreRenderPostTransformsThread` dispatches detail calculation. They are therefore the current frame's stable render snapshot, unlike the stale saved transform corrected by upstream `4383e548b`.
- Removed the unused `View_old`/live-transform frustum. Detail visibility now explicitly consumes the captured current-frame camera and full-transform snapshot.
- Detail calculation captures the frame's wind strength plus current/previous grass-bender constants once. DX10/DX11 detail recording no longer reads live camera, transform, or bender data independently from each sun cascade or the main pass.
- Grass-bender constant uploads now dirty the complete fixed two-by-16 vector layout. The previous active-count-sized range did not cover the second array stored at offset 16 and could leave direction entries stale.
- Per-instance alpha now advances once during the frame's visibility calculation instead of once per render pass. Parallel cascade ordering can no longer change fade state or make main and shadow passes consume different alpha values.
- DX10/DX11 wind animation timing and previous-frame constants now advance once per frame. Every main/sun/light detail command list records the same animation snapshot regardless of which pass acquires `m_render_guard` first.
- Changed the per-instance fade rejection from `break` to `continue`; one faded blade no longer drops every later blade in the same visible slot.
- The camera-SSA `var_id == 0` bucket is no longer omitted during `PHASE_SMAP`. Cheap/still details now cast shadows instead of disappearing as camera angle changes their visibility bucket.
- `m_render_guard` remains required and protects shared pass fade/light state, animation state, visibility consumption, and `details_clear()` across immediate and deferred recording.
- Sun recording is synchronized before `details_clear()`, shadowed-light details are rendered before that clear on the immediate path, and the current rain path does not render details. No current pass can clear detail lists while another cascade is consuming them.
- Runtime isolation confirmed that ordinary early sun geometry recording is stable, but sun detail recording must not precede the current frame's main detail pass. R4 now gates only sun `Details->Render()` with a scheduler-aware `concurrency::event`; the main pass signals it after its detail attempt, while discard/reset cancels and releases waiters safely. Early sun geometry recording remains enabled, and waiting cascade contexts yield to other PPL work instead of spinning or blocking scheduler threads.
- User runtime validation confirmed that the ordering fix eliminates the grass-shadow flicker with both `r2_mt_render 1` and `r2_mt_render_sun_task 1`. A profiler capture confirms that ordinary cascade geometry records early, only sun detail rendering waits for the main detail pass, and cascade workers resume afterward.
- Static checks and `git diff --check` pass.

Validation:

- `ps_ssfx_grass_shadows.x = 0`, `1`, and a higher configured value
- low and high camera angles against the same grass patch
- stationary camera and slow rotation
- all three sun cascades
- `mt_render 0/1` with identical weather and time of day
- capture detail-list counts and frame IDs when visual comparison is ambiguous

Completion criteria:

- no look-angle-dependent missing grass-shadow fragments
- no flicker unique to `mt_render 1`
- grass-shadow intensity responds identically to `ps_ssfx_grass_shadows.x` in serial and parallel modes
- detail rendering remains race-free for sun, rain, main, and shadowed lights

### 3. Occlusion Query Capacity and On-Demand Growth

Upstream commit: `4987250c5`

Baseline dependency: #1331 already scaled `occq_size` by `R__NUM_PARALLEL_CONTEXTS`; the local port currently does not.

Status: implementation and source audit complete; runtime validation pending.

Goal: prevent parallel contexts from exhausting the fixed query pool and invalidating queries still owned by other render work.

Tasks:

- Replace the fixed `2 * 768` capacity with a context-scaled baseline using the local shared context definition, preferably `RenderContext::WorkerContextCount`.
- Keep query creation/destruction and `used`/`pool`/`fids` mutation under `xrCriticalSection`.
- Port upstream on-demand query creation when `pool` is empty.
- Reserve `used` and `pool` in stable increments before growth can reallocate them.
- Do not call `occq_destroy()`/`occq_create()` from `occq_begin()` while other query IDs may still be live.
- Preserve local DX9/DX10/DX11 query helper abstractions and renderer guards.
- Keep a throttled warning only when creating another query actually fails.
- Include active query count and current capacity in the warning.
- Verify teardown still releases both pooled and used queries exactly once.

Local result:

- The initial pool now scales `2 * 768` by `RenderContext::WorkerContextCount`; the current three sun contexts plus auxiliary context produce a 6144-query R4 baseline.
- `occq_begin()` no longer destroys and recreates `HWOCC` when the free pool is empty. It reserves `used`, `pool`, and `fids` in 768-entry increments, creates one query through the existing `QueryHelper`, and allocates it without disturbing live IDs.
- Query creation failure invalidates only the requesting ID. A warning is emitted at most once per 40 frames and reports both active queries and the currently allocated query capacity.
- Initial creation, destruction, refresh, statistics, allocation, completion, and collection now share `render_lock`; all `used`/`pool`/`fids` mutation is serialized.
- Monotonic query ordering is preserved across on-demand growth and reset only after teardown.
- Teardown still releases every non-null entry in `used` and every entry in `pool` exactly once; returned queries have their `used` pointer cleared before their ID enters `fids`.
- Static checks and `git diff --check` pass. Runtime validation remains user-owned.

Validation:

- dense scenes with many visible shadowed lights
- `mt_render 0/1`
- `r2_mt_calculate 0/1`
- local `r2_mt_calculate_lights 0/1`, while retaining `0` as the default
- repeated camera movement through portals and high-occlusion scenes
- repeated level unload and shutdown under the debugger
- no `Too many occlusion queries` warnings under ordinary load

Completion criteria:

- query exhaustion never destroys live queries
- no stale or out-of-range query IDs
- no light flicker caused by query-pool exhaustion
- no query leaks at level unload or renderer shutdown

### 4. Shadow-Light Task Lifetime and Serial Fallback

Upstream commits: `2495753ee`, `f1d9682a2`

Status: implementation and source audit complete; runtime validation pending.

Goal: prove that no light calculation task captures a dead stack object, reused batch entry, or released graph context.

Tasks:

- Audit every capture in `lights_render.cpp`.
- Confirm each `ShadowLightBatchEntry` remains alive until its task is waited.
- Confirm a graph context is not released or reassigned until its calculation and rendering are complete.
- Confirm serial mode invokes `calculate_light()` directly and does not create a task that is immediately waited.
- Confirm batch arrays are not overwritten while a previous batch task is running.
- Confirm exceptions or early returns cannot skip task waits or context release.
- Preserve serial light calculation as the default local policy.

Local result:

- Each `ShadowLightBatchEntry` occupies a fixed stack-array slot sized to `CDSGraphManagerPool::WorkerContextCount`. Tasks capture a pointer to that stable slot, while the calculation closure itself is copied into the task rather than referenced from the stack.
- A batch slot is not overwritten until `flush_lights()` has waited every scheduled task, rendered its graph, released its leased context, and reset `lights_count`.
- Contexts are allocated before queue publication, retrieved by their stored ID during calculation/rendering, and released only after the corresponding task wait and shadow submission. Context exhaustion flushes the current batch and retries the same unconsumed light.
- Decorative-light early return exits only the calculation body; `flush_lights()` still waits the task, renders the captured decorative graph, and releases the context.
- Serial mode, disabled MT calculation, and single-entry batches invoke `calculate_light()` directly without creating a task. `r2_mt_calculate_lights` remains `0` by default.
- The renderer project has C++ exceptions disabled, and there is no normal early return from `render_lights()` after a batch has been queued. Every queued path reaches `flush_lights()`.
- Static task groups are reused only after their preceding `wait()`, including across the normal and pending light-package calls.
- Static checks and `git diff --check` pass. Runtime validation remains user-owned.

Validation:

- zero, one, and more lights than `WorkerContextCount`
- decorative lights
- lights with no shadow casters
- volumetric-only lights
- rapid light creation/destruction and level unload
- toggle `r2_mt_calculate_lights` between frames only if runtime toggling is supported safely

Completion criteria:

- no task captures references to temporary task-data objects
- no worker accesses a released graph context
- serial and parallel light calculation produce matching shadow-light queues
- no shutdown or level-unload race

### 5. Deferred Submission and Lifecycle Stress Pass

Upstream context: accumulated #1331 stabilization before `02a65d0b8`.

Status: implementation and source audit complete; runtime validation pending.

Goal: validate the complete immediate/deferred command-list lifecycle independently of visual spot checks.

Tasks:

- Instrument or breakpoint `CBackend::submit()` and verify expected context IDs:
  - worker contexts submit completed sun/rain command lists
  - the immediate context is not finished as a deferred command list
- Verify each worker command list is finished and submitted once per recording.
- Verify submission order preserves required dependencies:
  - shadow-map recording completes before its accumulation samples the map
  - rain shadow-map recording completes before rain resolve/accumulation
  - main render does not consume resources still being written by workers
- Verify command-list state is invalidated before backend reuse.
- Verify no command list retains references across device reset or renderer destruction.
- Exercise game exit, `vid_restart`, menu transitions, and level unload with worker work active.
- Check D3D11 debug-layer output rather than relying only on the final image.

Local result:

- R4 has exactly two deferred submission producers: three fixed sun-cascade contexts and the auxiliary rain context. Shadow-light contexts remain immediate and never enter `CBackend::submit()`.
- Every normal sun cascade records its shadow-map writes and matching accumulation into the same deferred command list. `sync_sun_cascades()` waits calculation and recording before `flush_sun_cascades()` submits cascades in near/middle/far order; the immediate direct-light blend runs only after all three submissions.
- Rain recording is likewise waited by `sync_rain()`. Its deferred shadow command list is submitted before the immediate `phase_rain()`/`draw_rain()` resolve and accumulation.
- `CBackend::submit()` now accepts only worker context IDs, finishes and executes one command list, releases it, and invalidates the worker backend. A second submission without a new context allocation therefore fails the worker-context assertion instead of silently finalizing the wrong context.
- Added the complementary `CBackend::discard()` path. It finishes and releases an abandoned deferred command list without executing it, then invalidates the backend so recorded resources are not retained.
- `CDSGraphManagerPool::release_context()` now distinguishes the two terminal states: an already-submitted backend is immediate and can be released directly; a still-deferred backend is unfinished and is discarded and cleared before the lease becomes reusable.
- Menu/first-frame early returns, level unload, `vid_restart`, and renderer destruction all enter `discard_calculations()`, release the sun-detail wait, wait every calculation/recording task, and then release pending contexts. Those cancellation releases now drain abandoned D3D11 recordings before resources, graphs, or the device are reset/destroyed.
- Normal submission invalidates the immediate backend after command-list execution in both sun and rain paths, so later immediate draws cannot reuse stale mirrored bindings.
- Source checks find only the sun and rain submit call sites, both behind their respective synchronization points. Static checks and `git diff --check` pass. Runtime and D3D11 debug-layer validation remain user-owned.

Validation matrix:

| `r2_mt_calculate` | `r2_mt_render` | Expected path |
|---|---|---|
| 0 | 0 | serial calculation, deferred sun/rain recording submitted serially |
| 1 | 0 | parallel calculation, serial deferred recording/submission |
| 0 | 1 | serial calculation, parallel deferred recording |
| 1 | 1 | full intended path |

Repeat the matrix with:

- clear weather and active rain
- MSAA off and on
- grass shadows off and on
- main menu, active level, and level unload

Completion criteria:

- command lists are submitted exactly once in dependency-safe order
- no D3D11 debug-layer errors
- no driver exceptions that originate from invalid renderer state
- no resource leak or shutdown crash
- stable images in every matrix cell

### 6. Default-Enable Readiness Gate

Upstream commit: `02a65d0b8`

Status: blocked by the remaining Phase 1, Phase 3, Phase 4, and Phase 5 validation/work.

Goal: decide whether local defaults can safely match OpenXRay.

Tasks:

- Complete Phases 1-5.
- Run representative gameplay captures and profiler sessions with both serial and parallel paths.
- Compare frame time, task wait time, and GPU submission behavior.
- Confirm no known correctness regression is being accepted merely because it is intermittent.
- Keep `r2_mt_calculate_lights = 0` unless its separate performance and correctness gate is passed.
- Only then change:

```cpp
int ps_r2_mt_calculate = 1;
int ps_r2_mt_render = 1;
```

- Preserve console controls so users can fall back without restarting unless renderer lifecycle requires it.
- Document the final local deviation from OpenXRay concerning shadow-light parallel calculation.

Final completion criteria:

- all required phases complete
- no reproducible serial/parallel image difference
- no unresolved grass-shadow flicker
- no query-pool warnings, invalid IDs, or light flicker
- stable `vid_restart`, level unload, and game exit
- acceptable performance on both CPU-limited and GPU-limited scenes
- user validation confirms the renderer is ready to be enabled by default

## Deferred Optional Work

These items are useful but must not delay the required stabilization unless testing proves they are involved:

- full combined MSAA-array SRV/UAV/DSV support from `41cd172e2`
- sun hull/container reservation cleanup from `18a42d33a`
- moving HOM/detail dispatch earlier to match OpenXRay's later task manager
- parallel shadow-light recording or accumulation
- cascade scheduling optimization that starts each render as soon as its individual calculation finishes

## Plan Completion Rule

This follow-up is complete only when Phase 6 passes. Merely matching the OpenXRay default values is not completion; the local renderer has different scheduling, detail rendering, shader extensions, and light batching, so local behavioral validation is authoritative.

Compilation and in-game validation are performed by the user unless explicitly requested otherwise.
