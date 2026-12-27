# MT renderer

---

## Intro

The MT renderer can build the main view, the sun cascades and the rain shadow map at the same
time. On DX11 it can also split the draws for one view between several threads.

Take a tree visible to the player and to two sun cascades. When the renderer kept one
current phase and one global backend, the three draws had to take turns setting the shader
and transforms. In the MT renderer each view has a scene graph (`CDSGraphManager`) with
its own phase and draw queues. Each draw gets the phase and a backend (`CBackend& cmd_list`)
to set the transforms, bind the textures and draw the tree. All three views can use the
same visual.

There are two separate settings.

* `r2_mt_calculate` lets workers find what's visible and fill the graphs on R2, R3 and R4. Its a pure CPU work independent of `r2_mt_render`
* `r2_mt_render` lets R4 record draws on DX11 deferred contexts. The render thread executes
  the resulting command lists on the immediate context, in the order the frame needs them.

See [Console commands](#console-commands) for the individual passes.

---

## Which context to use

**If a function gets a `cmd_list`, use it for the whole draw.** Pass it on to any helper
that sets state, binds a texture or writes a shader constant. `RCache` always gives you the
immediate backend, even when you call it on a worker.

| I want to... | Use |
|---|---|
| draw a visual or set a shader constant | the caller's `cmd_list` and, where needed, `phase`. See [Drawing a visual](#drawing-a-visual) |
| start drawing a graph | `graph.render_backend()` and `graph.get_phase()` |
| add a draw to the G-buffer | [`bind_scene_targets(cmd_list)`](#drawing-to-the-g-buffer) |
| draw the UI or menu, present a frame, take a screenshot or read data back | the immediate backend on the render thread |
| issue a light visibility query or read its result | the immediate [query helpers](../src/Layers/xrRender/QueryHelper.h) |
| lock the shared vertex or index stream, update a video texture or upload a texture on first use | the render thread. See [Shared resources](#shared-resources) |
| record a batch of draws on a worker | a [deferred context](#recording-a-command-list) the worker has to itself, with a place in the frame to execute the list |

`RCache` is a macro instead of global objects, it expands to [GetRCache()](../src/Layers/xrRender/R_Backend.cpp), which returns
`RImplementation.get_imm_command_list()`. Engine code can get it through `::Render->get_imm_command_list()`.

`HW.get_context(cmd_list.context_id)` gives the context for the draw.
`HW.get_context(CHW::IMM_CTX_ID)` is the equivalent of old `HW.pContext`.
Using `CHW::IMM_CTX_ID` there would send the command straight to the immediate context while
the render thread may be using it.

**The thread alone doesn't tell you which context to use.** For example, with
`r2_mt_render 1` and `r2_mt_render_details 0` the render thread records the grass on the
detail context. It issues the local light visibility queries on the immediate context and
only then executes the grass list. Drawing the grass straight away would put it in the
depth buffer before the queries.

---

## Scene graphs and contexts

A graph holds the sector and portal traversal state, masks, transforms and queues for a view.
Two workers can fill different graphs. Giving them separate DX11 contexts doesn't make it
safe for both to append to the same queue. Once the queue is sorted, workers can draw
different ranges of it. That's how the [main scene](#main-scene) uses several backends for
one graph.

| Renderer | Scene graphs | Drawing |
|---|---|---|
| R1 | its own `GMBase` in [FStaticRender.cpp](../src/Layers/xrRenderPC_R1/FStaticRender.cpp) | DX9 immediate |
| R2 | a pool for the main view, sun and local shadows | DX9 immediate |
| R3 | the same pool, also used for rain | DX10 immediate |
| R4 | the same pool, with extra backends for the main scene and details | DX11 immediate and deferred |

Each renderer has its own graphs. On R2 through R4 `GMBase` refers to
`DSGraphPool.get_immediate_context()`. The 3D UI has a separate graph, `GMUI3D`.

### DX11 context ids

A graph id picks a `CDSGraphManager` from the pool. A DX11 context id picks a D3D context
and its set of buffers and bindings. Use the constants in
[render_context_defs.h](../src/Layers/xrRender/render_context_defs.h),
[HW.h](../src/Layers/xrRender/HW.h) and
[r__dsgraph_manager.h](../src/Layers/xrRender/r__dsgraph_manager.h).

| Graph | DX11 context with `r2_mt_render 1` | What uses it |
|---|---|---|
| `ContextImmediate` (0) | `CHW::IMM_CTX_ID` (9) | `GMBase.cmd_list`, also available as `RCache` |
| `ContextSunCascade0..2` (1–3) | 0–2 | one per cascade, then local shadows |
| `ContextAuxiliary` (4) | 3 | rain, then local shadows |
| no extra graph | `DetailContext` (4) | `detail_cmd_list` for the main view's grass. Grass in a shadow map uses that map's backend |
| main graph, static ranges | `SceneStaticFirst` through `SceneStaticFirst + SceneStaticCount - 1` (5–7) | static geometry, then spot accumulation |
| main graph, dynamic queue | `SceneDynamic` (8) | the render thread draws dynamic geometry while workers record the static ranges |

[CHW::CreateDevice](../src/Layers/xrRenderDX10/dx10HW.cpp) creates the contexts once per
device. With `r2_mt_render 0`, `graph.render_backend()` gives the immediate backend even for
a shadow graph. Using the graph's `cmd_list` member directly would leave two state caches
tracking the same D3D context. A texture bound by one pass could then look to the other
pass as though it never changed.

Use `#ifdef USE_DX11` around DX11 operations such as finishing a command list. A graph, a
phase or a `CBackend&` parameter can be common to several renderers. Use
`#if RENDER == R_R4` for calls to R4 members in shared files. R3 and R4 both compile code
from `xrRenderDX10`.

---

## One R4 frame

The [level](../src/xrEngine/IGame_Level.cpp) calls
[CRender::Calculate](../src/Layers/xrRender/R_calculate.cpp) before
[CRender::Render](../src/Layers/xrRenderPC_R4/r4_R_render.cpp). `Calculate()` reads
`r2_mt_calculate` and `r2_mt_render`, checks whether the scene will draw and updates the
camera sector and lights. Texture eviction and the tree wind update run before any shadow
worker can read those resources.

An arrow below means the next pass needs the result of the previous one. For example, a sun
cascade can record buildings and trees while the main view prepares the grass. Only a
cascade that draws grass has to wait for the grass data.

```mermaid
flowchart TD
    A[Calculate and snapshot frame inputs] --> M[Gather main graph]
    A --> S[Gather sun cascades and record opaque shadows]
    A --> R[Gather and record rain shadows]
    M --> G[Record and draw main scene]
    M --> D[Prepare detail frame]
    D --> DS[Record main grass]
    D --> SG[Finish sun shadows with grass]
    S --> SG
    G --> Q[Issue local light visibility queries]
    DS --> Q
    Q --> H[Draw grass then HUD and finish G-buffer]
    H --> RW[Apply rain]
    R --> RW
    RW --> SU[Accumulate sun cascades in order]
    SG --> SU
    SU --> L[Emissive and local lighting]
    L --> P[Combine and postprocess]
```

`calculate_main()` fills `GMBase`. The main view, sun and rain each have a task group. The
render thread waits for the main view in `wait_main_calculation()` and starts the G-buffer.
The sun and rain jobs can keep running until `sync_rain()` and `sync_sun_cascades()` need
their results.

The first scene pass draws the world and finishes recording the grass. The renderer issues
the light visibility queries, draws the grass and runs the second scene pass for the HUD,
LODs and [shader bus](shader_bus.md) masks. It applies rain, accumulates the sun cascades
in order and frees the shadow graphs for local lights. Emissive geometry and local lights
come before combine and postprocessing.

The diagram leaves out optional passes. When adding a copy for a scope, an SSFX effect or a
shader bus stage that reads a render target, check where the renderer **executes** the last
draw that writes to it. Finishing the recording alone leaves the texture untouched.

### Main scene

[MainScenePass](../src/Layers/xrRenderPC_R4/r4_scene.h) sorts the first opaque static queue
once and divides it into at most three parts. In each part it looks for a continuous run of
at least 256 packets a worker can draw. A visual of an unknown type, an unsupported mesh or
a texture that needs loading can break a run. The render thread draws the gaps and executes
the lists in queue order, then draws any additional static passes.

When workers have static draws to record, the render thread can record the dynamic queue on
`SceneDynamic` at the same time. Software skinning, a progressive mesh that changes shared
LOD state or a texture that needs the render thread can keep the queue on the immediate
context. If `bus_mask_runs()` is true, keep the packets and their transforms around for the
mask pass.

### Grass

[MainDetailPass](../src/Layers/xrRenderPC_R4/r4_R_render.cpp) takes the frame's inputs in
`BeginFrame()`. [PrepareFrame](../src/Layers/xrRenderDX10/dx10DetailManager_VS.cpp) prepares
the visible grass once for the main view and the sun.
[PrepareVisibility](../src/Layers/xrRender/DetailManager.cpp) also covers the first frame
back from the menu or after a gap in scene rendering. DX11 caches the packed 48-byte
instances by slot and variant. Each context has its own upload storage.

A sun cascade that draws grass waits for `m_detail_frame_ready`. Set the event as soon as
the data is ready, so the cascade can draw its grass while the main view records its own.
Set it when there's no grass and when cancelling a frame too. Otherwise the render thread
can end up waiting for a sun task that's waiting for the render thread.

### Sun and rain

[Sun calculation](../src/Layers/xrRender/R_sun.cpp) works out the cascade matrices in
order. With SSFX, a cascade whose shadow map is still valid skips gathering geometry and
still contributes to the lighting. The renderer checks the whole batch before it starts
using the graphs. A texture that needs the render thread or a caster in a forward or
sorted pass can leave the graphs for the render thread to draw after the workers finish.

`begin_smap_pass()` draws to the cascade's slice of the shadow array, or to slice 0 of
that cascade's own SSFX target. In [CRT](../src/Layers/xrRenderDX10/dx10SH_RT.cpp),
`set_slice_write(context_id, slice)` picks a depth view for one context.
`set_slice_read(slice)` changes the shader view on the shared texture. Bind the view for
one cascade before selecting the next one.

[Rain](../src/Layers/xrRenderPC_R4/r4_R_rain.cpp) uses the auxiliary graph.
`render_rain()` records the shadow map. `flush_rain()` executes the list, releases the
graph, restores the camera and draws the wet surfaces on the immediate context.

### Local lights

[render_lights](../src/Layers/xrRender/lights_render.cpp) runs once for `LP_normal` and
once for `LP_pending`. Each can take several shadow atlases. A worker can record a light
while another worker records its shadow. The render thread has to execute all the shadow
draws for the atlas before drawing the lights that read it, and draw those lights before
clearing the atlas for the next set.

The [local shadow and spot passes](../src/Layers/xrRenderPC_R4/r4_light_shadows.h)
split the work three ways.

* **`LocalShadowQueries`** finds objects in each light's frustum. Workers read the spatial
  database in batches. Wait for a light's results before using its list of objects. Sector
  traversal, object callbacks and filling the graphs stay in atlas order.
* **`LocalShadowAtlas`** lets workers record opaque static geometry from each light's cache.
  The cache takes 32 frames to warm up. Each worker needs at least three eligible lights.
  One shadow context stays free for the render thread to record the remaining casters.
  Execute the cached static draws first.
* **`LocalSpotAccumulation`** records runs of at least four eligible shadowed spots or
  point light faces. Once a light's shadow settings are final the worker can use them.
  Reserve the storage before handing out pointers. Execute each run where its first light
  would draw, keeping the stencil ids in order across lights drawn between runs.

[Spot shader selection](../src/Layers/xrRenderPC_R4/r4_rendertarget_accum_spot.cpp)
checks the textures for the mask, the light and any MSAA passes. GI disables spot batching.
Lights with active volumetrics or textures that need the render thread stay on that thread.
So does a stencil reset, which uses the shared vertex stream. For a recorded batch, advance
the shared stencil marker and visible light count only when executing the list.

The spatial queries above run on the CPU. The GPU occlusion queries test light visibility
through the [immediate context](../src/Layers/xrRender/QueryHelper.h). In Optick,
`DEFER_LIGHT_OCCQ` covers the whole `LP_pending` pass, including its shadow maps and lights.

---

## Recording a command list

1. **Get a context.** For a particular shadow slot use
   [allocate_shadow_context](../src/Layers/xrRender/r__dsgraph_manager.cpp). It sets up the
   graph and picks a deferred context when `r2_mt_render` is on. `allocate_context()` alone
   gets a free CPU graph or returns `ContextInvalid`. A standalone backend such as
   `detail_cmd_list` needs its own context id and its counters reset before recording.
2. **Set up the pass.** Bind the targets, viewport, depth and stencil state, transforms and
   constants the draws need, including the previous frame's transforms where used. A new
   list inherits none of the immediate context's bindings.
3. **Record.** Give the backend to one thread at a time. Keep the input arrays in place until
   the worker finishes and the GPU resources alive through playback. To reuse a graph's
   queues while recording more local shadows use `clear_scene()`. `clear()` also invalidates
   the backend and loses the context id.
4. **Wait for the worker.** The render thread calls
   [CBackend::submit](../src/Layers/xrRender/R_Backend_Runtime.cpp) once. It calls
   `FinishCommandList(FALSE)` and `ExecuteCommandList(..., FALSE)`, releases the list and
   adds its draws to the frame statistics. If the pass won't run, `discard()` finishes and
   releases the list without executing it. Both reset the backend and its context id.
5. **Restore state.** Invalidate the immediate backend's state cache after playback and
   bind what the next draw needs. Several lists played back in a row can share this step.
   Call `release_context()` after the last user of the graph finishes. It discards any
   outstanding recording.

### Shared resources

* **Constants and state.** [Constant tables](../src/Layers/xrRender/r_constants.h) keep a
  set of DX11 buffers per context. The backend tracks transforms, render state and shader
  resource bindings. The [sampler cache](../src/Layers/xrRenderDX10/StateManager/dx10SamplerStateCache.cpp)
  tracks anisotropy per context too.
* **Textures.** Check [can_bind_async](../src/Layers/xrRender/SH_Texture.h) for every
  texture the selected passes can bind. A texture can need a first upload, a conversion
  from staging or an animation update on the render thread. Run
  [eviction](dx11_memory.md) before the workers start.
* **Geometry.** [dxRenderDeviceRender](../src/Layers/xrRender/dxRenderDeviceRender.h) owns
  the vertex and index streams and the quad index buffer. Two contexts writing to the
  same stream can overwrite or discard each other's data.
* **Bones.** [renderable_Render_safed](../src/xrEngine/IRenderable.cpp) holds the
  renderable's lock while calculating bones and calling the render callback.
  [CalculateBonesThread](../src/xrEngine/EngineThreading.cpp) takes the same lock.
  A callback can take it again on the same thread, so the lock has to allow that.

Before adding a permanent backend, check whether another pass has already submitted or
discarded its list by the time you need the slot. For a new slot check
[R4 creation and destruction](../src/Layers/xrRenderPC_R4/r4.cpp), context counts,
constant buffers, sampler slots, uploads, target sizes, statistics and frame cancellation.

### Skipping a frame

The [menu](../src/xrGame/MainMenu.cpp) can draw through `IRender_interface::RenderMenu()`
without drawing the level. On a menu switch, device reset or shutdown, the renderer may
already have started work on the level.
[discard_calculations](../src/Layers/xrRender/R_calculate.cpp) cancels sun detail work and
signals the grass event **before** waiting for the tasks. It releases the shadow graphs,
invalidates any sun cache updates whose draws never ran and clears the main graph.

---

## Drawing a visual

For a dynamic object, set the world transform, object lighting and material on the backend
that draws the visual. Here's the part of the draw after the pass has bound its shader and
textures and picked the LOD.

```cpp
CBackend& cmd_list = graph.render_backend();
cmd_list.set_xform_world(world);
RImplementation.apply_object(cmd_list, object);
cmd_list.apply_lmaterial();
#ifdef USE_DX11
cmd_list.LOD.set_LOD(lod);
#endif
visual->Render(cmd_list, lod, graph.get_phase());
```

See [`render_queue_range`](../src/Layers/xrRender/r__dsgraph_render.cpp#L142) for the full
loop, including custom FOV and shader bus masks, and
[`Fvisual::Render`](../src/Layers/xrRender/FVisual.cpp#L212) for the draw itself.

A [constant binder](../src/Layers/xrRender/Blender_Recorder_StandartBinding.cpp) can run on
any backend that binds its constant table. For a binder that holds an `Fvector4 value`,
write it to the backend passed to `setup`.

```cpp
void setup(CBackend& cmd_list, R_constant* C) override
{
    cmd_list.set_c(C, value);
}
```

Calling `RCache.set_c` here would write the value to the immediate backend, leaving the worker's
constant untouched. Keep `value` stable until all the workers that read it have finished.

### Drawing to the G-buffer

The R4 [`phase_scene_begin()`](../src/Layers/xrRenderPC_R4/r4_rendertarget_phase_scene.cpp)
wrapper always passes `RCache`. On a worker use `bind_scene_targets` directly. It sets
the targets, anisotropy, stencil, culling and color writes for that context.

```cpp
renderer.Target->bind_scene_targets(cmd_list);
renderer.rmNormal(cmd_list);
```

Set the transforms, material and geometry for the draw. Use `PIX_EVENT_CTX(cmd_list, ...)`
for markers, since `PIX_EVENT` uses `RCache`. Leave submission and graph release to the
pass. [MainScenePass::finish_static](../src/Layers/xrRenderPC_R4/r4_scene.h) shows where
the render thread executes recorded draws between immediate ones.

### Function lookup
These are the calls common to many passes.

| I want to... | Use |
|---|---|
| get the phase | `graph.get_phase()`, `DM->get_phase()` or the caller's `phase` |
| pick a shader | `rimp_select_sh_static(visual, distSq, phase)` or `rimp_select_sh_dynamic(visual, distSq, phase)` |
| draw a [visual](../src/Layers/xrRender/FBasicVisual.h) | `visual->Render(cmd_list, lod, phase)` |
| set object lighting and material | `apply_object(cmd_list, object)` and `cmd_list.apply_lmaterial()` |
| bind a constant or texture | `setup(CBackend& cmd_list, R_constant* C)` in the binder, `texture->bind(cmd_list, stage)` for a texture |
| set the viewport depth range | `rmNear(cmd_list)`, `rmFar(cmd_list)` or `rmNormal(cmd_list)` |
| set a target or get its size | `u_setrt(cmd_list, ...)`, `get_width(cmd_list)`, `get_height(cmd_list)` |
| use the shared geometry streams | `dxRenderDeviceRender::Instance().Vertex` and `.Index` on the render thread |
| draw grass | `Details->Render(cmd_list, phase, ...)` with the prepared frame and the upload slot for that context on R4 |
| draw local lights | `render_lights(cmd_list, LP)` and `accum_spot(cmd_list, L)`. The batching code passes the stencil marker to `draw_spot` |
| issue a light visibility query | `light::vis_prepare(cmd_list)` on the immediate backend |
| set a compute constant or dispatch | `set_c(cmd_list, name, ...)` and `Dispatch(cmd_list, x, y, z)` |
| look up common R2 definitions | [r2_types.h](../src/Layers/xrRender/r2_types.h) |

---

## Console commands

The defaults are in [xrRender_console.cpp](../src/Layers/xrRender/xrRender_console.cpp).
When changing a setting in the [Optimizations menu](../gamedata/scripts/options_modded_exes_optimizations.script),
update the [English](../gamedata/configs/text/eng/ui_mm_modded_exes.xml) and
[Russian](../gamedata/configs/text/rus/ui_mm_modded_exes.xml) descriptions too.

| Command | Default | What it does |
|---|---|---|
| `r2_mt_calculate` | 1 | lets workers build the scene and shadow graphs on R2 through R4 |
| `r2_mt_light_queries` | 1 | splits local shadow spatial queries into batches when `r2_mt_calculate` and dynamic drawing are on |
| `r2_mt_light_query_overlap` | 1 | starts gathering the first lights while workers query the rest. At 0 all queries finish before gathering starts |
| `r2_mt_light_query_workers` | 2 | sets the maximum number of query workers (1 to 4). The render thread takes a range too. Each range needs at least three eligible lights |
| `r2_mt_render` | 1 | enables DX11 deferred recording on R4. At 0 all draws use the immediate context |
| `r2_mt_render_static` | 1 | splits the main static queue and lets the render thread record dynamic geometry at the same time |
| `r2_mt_render_sun_task` | 1 | starts recording sun shadows as soon as gathering finishes. At 0 the cascades can still record in parallel in `sync_sun_cascades()` |
| `r2_mt_render_details` | 1 | lets a worker record the main view's grass. At 0 the render thread records the detail list |
| `r2_mt_render_lights` | 1 | lets workers record cached static local shadows. At 0 the render thread records the shadow casters on an atlas context |
| `r2_mt_render_spots` | 1 | lets workers record shadowed spotlights and point light faces independently of `r2_mt_render_lights` |

The `r2_mt_render_*` settings only take effect with `r2_mt_render 1`.
[HOM](../src/Layers/xrRender/HOM.cpp) has its own setting, `r2_mt`.

---

## Testing a change

Build each renderer that uses the changed code. On R4, use the same exe, save, camera,
weather and graphics settings for each run. Give the local shadow caches time to fill and
the sun cascades time to refresh. To narrow down a difference, change one setting at a time.

| `r2_mt_calculate` | `r2_mt_render` | What runs on R4 |
|---|---|---|
| 0 | 0 | the render thread builds the graphs and draws on the immediate context. Other engine tasks can still run |
| 1 | 0 | workers can build graphs, all draws use the immediate context |
| 0 | 1 | the render thread builds the graphs, workers can record draws |
| 1 | 1 | workers can build graphs and record draws |

Check the draw counts in `rs_stats`. For timings, capture a ProfiledDX11 build in Optick.
With `r2_mt_render 0` the `DX11 MT rendering` tag should read 0 and there should be no
deferred lists submitted.

| If you see... | Check |
|---|---|
| a frame without grass after Alt-Tab, the menu or `vid_restart` | `PrepareVisibility`, the frame ids, `Prepare grass frame` and `Sun grass: wait for detail frame` |
| shadows flickering or staying put as the camera moves | cascade cache invalidation, depth slices, `Sun cascades gathered`, `Sun: join task` and `Rain: join task` |
| missing meshes, a wrong HUD projection or a broken mask | gaps in the static queue, software skinning, transforms and the queues kept for shader bus masks. Check the scope and the HUD separately |
| a frozen NPC or misplaced attachments | the renderable lock, bone updates and how long the visual stays alive. Try a change of animation, death and looting |
| light leaks, missing volumetrics or MSAA edge artifacts | atlas clears, stencil resets, point light faces and animated textures. Try enough lights for several atlases and a mix of immediate and recorded draws |

For local lights, look at both `DEFER_LIGHT_NO_OCCQ` and `DEFER_LIGHT_OCCQ`. Compare
`Local spots on workers`, `Local spots: record`, `Local spots: join` and `Local spots: submit`
with `GENERATE_SHMAPS` and `ACCUM_SPOT`. A shorter accumulation pass can come with a longer
shadow pass. Compare CPU frame times, including the slow frames, GPU time and draw counts.
Adding worker times to render thread time counts the time they ran together twice.

---

## OpenXRay and Monolith

Monolith's MT renderer is based on [OpenXRay](https://github.com/OpenXRay/xray-16).
The pull requests cover the shared design. The last column points to the corresponding
work in Monolith.

| OpenXRay | What it covers | Monolith commits |
|---|---|---|
| [#1317](https://github.com/OpenXRay/xray-16/pull/1317) | Per-graph phase, reusable graph contexts, separate main, rain and sun calculation, parallel gathering, synchronized renderable callbacks and a separate menu entry point | `214c0276c`, `ba976279f`, `c431197e7`, `558fdb0d0`, `875bec658`, `11f98ecad` |
| [#1321](https://github.com/OpenXRay/xray-16/pull/1321) | Backend ownership of mutable render state. Device-level ownership of quad indices and shared dynamic geometry streams | `d5551932e`, `20708d68a`, `add1d7060` |
| [#1322](https://github.com/OpenXRay/xray-16/pull/1322) | Simplified cascade computations and separated sun helpers | `4373c1a69`, `cd14c9cf2` |
| [#1331](https://github.com/OpenXRay/xray-16/pull/1331) | Explicit command lists across the draw path, DX11 deferred contexts, context-specific resource bindings and parallel shadow recording | `1ad57fe32`, `41c487113`, `6be7959ef`, `50e2fdeb3`, `7dd4fba24`, `ed38d9e24` |
| [Further OpenXRay changes](https://github.com/OpenXRay/xray-16/commit/02a65d0b8304593d43d09caf93d14e60f8eb210e) | Query pool growth and command list lifetime checks | `989ec560f`, `2b0454a93`, `bc2d5f545` |

Monolith uses one graph for the main view and splits its sorted draws between backends.
This keeps the HUD and shader bus masks in draw order. The grass and sun passes share
packed instances, and SSFX can reuse a cascade without gathering its geometry again.
Local lights split the spatial queries, cached static shadows and spot accumulation into
independent batches.

| Monolith | Commits |
|---|---|
| Main scene recording | `031405714` |
| Instanced grass and cached sun cascades | `6cea7c7d5`, `67777c9f8`, `4258a89ff`, `863e34de2` |
| Local shadows and spot accumulation | `0feb1a3f6`, `9d23d2edd`, `27e5d31ea` |
| Immediate rendering and texture readiness | `49bb19207`, `64143884f`, `1d56491a3` |
