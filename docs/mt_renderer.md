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
| `ContextImmediate` (0) | `CHW::IMM_CTX_ID` (11) | `GMBase.cmd_list`, also available as `RCache` |
| `ContextSunCascade0..2` (1–3) | 0–2 | one per cascade, then local shadows |
| `ContextAuxiliary` (4) | 3 | rain, then local shadows |
| no extra graph | `DetailContext` (4) | `detail_cmd_list` for the main view's grass. Grass in a shadow map uses that map's backend |
| main graph, static ranges | `SceneStaticFirst` through `SceneStaticFirst + SceneStaticCount - 1` (5–9) | static geometry, then spot accumulation on 5–7 |
| main graph, dynamic queue | `SceneDynamic` (10) | the render thread draws dynamic geometry while workers record the static ranges |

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
    A[Calculate and snapshot frame inputs] --> V[Traverse main view portals]
    V --> VS[Gather static geometry]
    V --> VD[Gather dynamic objects]
    VS --> M[Gather HUD]
    VD --> M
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

The diagram shows the regular path with early visibility off and leaves out optional
passes. When adding a copy for a scope, an SSFX effect or a shader bus stage that reads
a render target, check where the renderer **executes** the last draw that writes to it.
Finishing the recording alone leaves the texture untouched.

### Main scene

With `r2_mt_calculate` on, the main view traverses the
portals once. The main visibility task gathers static geometry while another task gathers
dynamic objects. Both read the same sector frustums. Only the static path updates the
set of seen visuals, LODs and water. Only the dynamic path binds objects and calls
renderables. On the regular path both finish before the HUD adds its draws to the graph.

The renderer gathers the two queues in sequence when `r__portal_traverse_stats` is on,
since both paths update the same counters. In Optick, check `Main visibility split` and
compare `calculate_main` with `Main visibility: join task` on the render thread.
`Main visibility: join dynamic` shows how long the main visibility task waits for dynamic
objects after it finishes the static queue.

On R4, `r2_mt_visibility_early` can start this work right after `cam_Update()` in the
[view actor's update](../src/xrGame/Actor.cpp). In first person, the renderer can
start the HOM, portal traversal and static queue while the actor updates the legs
and HUD. If the weapon supports a second viewport or one is still active, the actor
waits for the weapon update and starts this work only if the viewport is off.
With `r2_mt` on, the grass worker can use the same HOM to
pack instances. The dynamic worker starts in `Calculate()` and waits only for traversal.
It gathers the HUD after the dynamic objects. Static recording can start while this
worker finishes. The order of the draws stays the same.

[The device](../src/xrEngine/device.cpp) stages a world camera frame when early
visibility starts. Visibility, grass and early static draws share the same view,
projection and previous frame transforms. After object updates and precaching,
the device checks the camera again. It reuses the staged frame when the inputs
match. Otherwise it builds the final view separately so workers can finish reading
the original one. Only the final view updates the render cache and camera history.
HUD and attached camera projections, wind and grass benders still update after
`FrameMove`.

The regular path handles other cameras, the second viewport, precaching and portal
diagnostics. If the final camera or resolution changed, the renderer joins both early
tasks, discards their results and gathers again. In Optick look for
`Early visibility: launch` between `Actor: camera update` and `Actor: legs update`.
When the actor waits for the weapon, look for the launch after the legs update
and before `Actor: player HUD update`. Check `Early visibility accepted` in `Calculate()`.
Compare `Early visibility: join static` and `Main visibility: join task` together.

The early worker sorts the first opaque static queue when static recording is enabled.
Otherwise [MainScenePass](../src/Layers/xrRenderPC_R4/r4_scene.h) sorts it before
splitting. It looks through the whole queue for continuous runs of at least 256 packets
a worker can draw. An unsupported mesh or a texture that needs the render thread
breaks a run. Each selected run gets one context. If there are more runs than contexts,
the longest runs win. Spare contexts split the largest shares
until the renderer reaches the worker limit or another split would leave fewer than
256 packets in a list.

The device reserves five contexts so you can change `r2_mt_render_static_workers` from
2 to 5 between frames. With adaptive splitting off, the renderer divides the queue into
equal parts first and takes the longest eligible run in each part. In both modes the
render thread draws the gaps and executes the lists in queue order, then draws any
additional static passes.

If the queue starts with a gap, the render thread draws the leading static meshes
on the immediate context before waiting for the workers. This can hide some of
the wait even when a short run falls below 256 packets. An unsupported visual
ends the prefix. The render thread resumes at the first undrawn packet after the
join, then executes the lists in order.

With `r2_mt_render_static_early` on, the early visibility worker splits the sorted
queue and starts recording eligible ranges on their usual contexts. This can overlap
the remaining object updates. The render thread starts the other ranges in
`DEFER_PART0_SPLIT` and joins both groups before playback.

A range can start early when every draw uses a regular or progressive mesh, the
default field of view, ready DDS textures and shader constants available when
early visibility starts. Trees wait for the current benders and wind. Frames that
may evict textures use the regular recording path. If the final view or shader
inputs change, the renderer discards the recorded lists before gathering again.

Adaptive splitting also looks for continuous runs of at least 256 packets that
can start early. It tries moving the list boundaries around each run and splits
the remaining work again. It keeps a change only when more packets can start
early with the same worker count and the same gaps on the render thread.
The largest list can grow by up to 25% over the original split. With adaptive
splitting off, only whole ranges from the fixed split can start early.

In Optick, compare `Scene early static packets` with `Scene static on workers`.
Check where `Scene: record static` starts relative to the end of `Render: Frame Move`.
An early dispatch can still start after the update if visibility takes longer.

When workers have static draws to record, the render thread can record the dynamic queue on
`SceneDynamic` at the same time. Software skinning, a progressive mesh that changes shared
LOD state or a texture that needs the render thread can keep the queue on the immediate
context. If `bus_mask_runs()` is true, keep the packets and their transforms around for the
mask pass.

### Grass

[MainDetailPass](../src/Layers/xrRenderPC_R4/r4_R_render.cpp) takes the frame's inputs in
`BeginFrame()`. [PrepareFrame](../src/Layers/xrRenderDX10/dx10DetailManager_VS.cpp) prepares
the visible grass once for the main view, the sun and [local lights](#local-grass-shadows).
[PrepareVisibility](../src/Layers/xrRender/DetailManager.cpp) also covers the first frame
back from the menu or after a gap in scene rendering. DX11 caches the packed 48-byte
instances by slot and variant. Each context has its own upload storage.

Grass visibility and packing use no benders. After the object updates, the device
captures the bender constants once before it starts the game thread. Grass and trees
use the same snapshot for the main view and shadows, including shots and explosions
added during the update.

The [slot cache](../src/Layers/xrRender/DetailManager_CACHE.cpp) normally unpacks up to
seven pending slots at a time, nearest first. A full cache load or `r__fast_details_update`
unpacks all pending slots. If the camera stops while slots are still loading, rebuild the
bounds of each group that gains a slot.

`UpdateVisibleM()` can test up to 16 slots against the [HOM](../src/Layers/xrRender/HOM.cpp)
in one go. If the whole box is hidden, skip the slots inside it. A slot with a cached
visible result keeps the group out of this test until that result expires. An indoor
camera can still have outdoor slots in its frustum, even when no grass ends up on screen.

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

With `r2_mt_render_sun_early` on, the actor update can start gathering static shadow
casters alongside the main view. Each cascade that needs a fresh map traverses the
outdoor sector with its own light frustum. After the update, the renderer checks the
camera, sun and cascade settings. If they still match, each cascade waits for its own
static graph and adds the dynamic casters. Early gathering reserves only the CPU graphs.
`OnFrameBegin()` resets every backend to the immediate context, so the sun task assigns
the deferred contexts after gathering, including for cached maps that still need to
accumulate lighting. A mismatch or a possible texture eviction
leaves gathering to the regular path. Grass still uses the main view's prepared instances.

The main view and several cascades can draw the same script attachment at once. Even
reading its lighting can update shared state. On DX11, `PHASE_SMAP` skips
[`renderable_ROS()`](../src/Layers/xrRenderPC_R4/r4.h) and sets the sun, hemisphere and
hemisphere cube inputs to zero. Shadow shaders still get the object's shader bus values,
the texture's material ID and any heat or glow constants they request.

`begin_smap_pass()` draws to the cascade's slice of the shadow array, or to slice 0 of
that cascade's own SSFX target. In [CRT](../src/Layers/xrRenderDX10/dx10SH_RT.cpp),
`set_slice_write(context_id, slice)` picks a depth view for one context.
`set_slice_read(slice)` changes the shader view on the shared texture. Bind the view for
one cascade before selecting the next one.

[Rain](../src/Layers/xrRenderPC_R4/r4_R_rain.cpp) uses the auxiliary graph and checks
textures as it gathers casters, just like the sun. If any texture needs the render thread,
the worker leaves the whole queue for `sync_rain()` to draw after it joins the task.
With MT rendering on, both paths record on the same deferred context. `flush_rain()`
executes the list, releases the graph and restores the camera. It selects slice 0 for
reading just before drawing the wet surfaces on the immediate context.

### Local lights

[render_lights](../src/Layers/xrRender/lights_render.cpp) runs once for `LP_normal` and
once for `LP_pending`. Each package can take several shadow atlases. They all use the same
depth target. A worker can record shadows for the second atlas while the render thread
draws the first. **Execute the shadows for an atlas, draw the lights that read it, then
clear the target for the next atlas.**

`LocalShadowQueries` finds objects in each light's frustum. Workers read the spatial
database in batches on the CPU. Wait for a light's results before using its list of
objects. The render thread traverses sectors and calls dynamic objects in atlas order.
The GPU occlusion queries that test light visibility use the
[immediate context](../src/Layers/xrRender/QueryHelper.h).

#### Shadow atlases

[LocalShadowAtlas](../src/Layers/xrRenderPC_R4/r4_light_shadows.h) splits the static
shadows in each atlas into at most three batches, with at least three candidate maps per
batch. The render thread keeps one shadow context for dynamic casters and any draws the
workers can't take. A light needs 32 static captures to warm up its cache.
[Moving the light](../src/Layers/xrRender/light.cpp) resets the count.

With `r2_mt_render_light_uncached` and `r2_mt_calculate` on, a worker can gather a light's
static casters while the render thread gathers its dynamic ones. Each traverses the
sectors on its own graph. The worker puts the static queues back in the light's cache
and signals whether it can record them. The render thread checks that result after
the dynamic callbacks and counts the capture once, even on the last warm-up frame.

If the queues are empty, include translucent casters or need a mesh or texture the
worker can't draw, the render thread uses the same queues without gathering them again.
It also handles grass for these newly gathered shadows. Decorative lights stay on the
render thread. Enabling `r__portal_traverse_stats` keeps fresh local captures on the
render thread because the portal counters are shared.

For a single atlas each worker records one list. For several atlases, `plan_package()`
starts workers as soon as the first batches are ready. Each worker [keeps its finished
list](#keeping-a-command-list) in the batch's slot. Once the render thread has published
the rest of the jobs, the worker can take another batch on the same context. Several
`Local shadows: retained batch` events on one thread are normal.

The render thread waits only for the current atlas in `LocalShadowAtlas::finish()`. It
executes the workers' shadows in batch order, then its own list of remaining casters.
Keep each light's cached queues and prepared grass stable while a worker reads them.

#### Local grass shadows

With `r2_lights_details` and `r__enable_grass_shadow` on, `check_grass_shadow()` checks the
view and the distance to the light. The first value in `ssfx_grass_shadows` must be at
least 1. The third sets the distance limit.

[PrepareLocalGrass](../src/Layers/xrRenderDX10/dx10DetailManager_VS.cpp) filters the
view's packed instances by the light's position and range. All six faces of a point light
can reuse the result, even across atlases. `BeginFrame()` resets the cache for each view.

For a light in the outdoor sector, the render thread can prepare the grass before handing
the cached shadow to a worker. Pass `true` for `retain` so the next light can't overwrite
the instances. For a light indoors, wait for portal traversal to tell you whether the
outdoor sector is visible from that face. The render thread draws any grass for it.

#### Spot accumulation

[LocalSpotAccumulation](../src/Layers/xrRenderPC_R4/r4_light_shadows.h) reuses the first
three main static contexts regardless of the scene worker limit. Reserve space for the
whole atlas before handing out pointers.
Once a light's shadow settings are final, `consider()` can add it to a batch while the
render thread works on the remaining shadows. `finish_recording()` dispatches the last
run if it has at least four eligible spots or point light faces.

Take an atlas with 19 eligible spots. Two workers record eight lights each. The render
thread joins both workers at the start of `ACCUM_SPOT`, executes the two lists and draws
the last three lights itself. If a light in the middle needs the render thread, execute
each list where its first light would draw to keep the stencil ids in order.

[can_record_spot](../src/Layers/xrRenderPC_R4/r4_rendertarget_accum_spot.cpp) checks the
textures for the mask, light, MSAA and volume passes. GI disables spot batching. A stencil
reset uses the shared vertex stream, so the light that wraps the marker and the rest of
that atlas stay on the render thread. Advance the shared marker and visible light count
only when executing a list.

For a volumetric light, `spot_volume()` works out the intensity and whether to draw the
volume. The worker records `draw_spot_volume()` after `draw_spot()` and binds the accumulator
again before the next light. Before playback, `prepare_spot_volume()` updates the light on
the render thread. Clear the volume target only on first use. The sun or an earlier atlas
may already have drawn to it.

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
4. **Finish and execute.** For a list that can play back straight away, wait for the worker
   and call [CBackend::submit](../src/Layers/xrRender/R_Backend_Runtime.cpp) on the render
   thread. To reuse the context before playback, [keep the list](#keeping-a-command-list)
   instead. If the pass won't run, `discard()` finishes and releases the current recording
   without executing it.
5. **Restore state.** Invalidate the immediate backend's state cache after playback and
   bind what the next draw needs. Several lists played back in a row can share this step.
   Call `release_context()` after the last user of the graph finishes. It discards any
   outstanding recording.

### Keeping a command list

Take a worker recording [local shadows](#shadow-atlases) for two atlases. Give each batch
its own `CBackend::CommandList`. On the worker, save the context id before finishing the
first batch.

```cpp
const u32 context = cmd_list.context_id;
cmd_list.finish(first_list);
cmd_list.context_id = context;
```

`finish()` calls `FinishCommandList(FALSE)`, saves the counters with the list and resets
the backend. Bind the targets, transforms and state again for the second batch. Signal
the first atlas as soon as all its lists are ready.

On the render thread, wait for that signal and call `first_list.execute()` in batch order.
It calls `ExecuteCommandList(..., FALSE)`, releases the list and merges its counters into
the frame statistics. Don't call `submit()` on the worker's backend here. It may already
be recording the next atlas. An unplayed `CommandList` releases its commands on destruction.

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

See [`render_queue_range`](../src/Layers/xrRender/r__dsgraph_render.cpp#L147) for the full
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
| draw a [spot volume](#spot-accumulation) | `draw_spot_volume(cmd_list, L, intensity)` on the light's backend, with `prepare_spot_volume` on the immediate backend before playback |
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
| `r2_mt_visibility_early` | 1 | starts static visibility during the first-person actor update on R4 with `r2_mt_calculate` on. Grass can start early with `r2_mt` on |
| `r2_mt_light_queries` | 1 | splits local shadow spatial queries into batches when `r2_mt_calculate` and dynamic drawing are on |
| `r2_mt_light_query_overlap` | 1 | starts gathering the first lights while workers query the rest. At 0 all queries finish before gathering starts |
| `r2_mt_light_query_workers` | 2 | sets the maximum number of query workers (1 to 4). The render thread takes a range too. Each range needs at least three eligible lights |
| `r__detail_hom_groups` | 1 | tests groups of grass slots for occlusion. At 0 individual slot tests still run |
| `r2_mt_render` | 1 | enables DX11 deferred recording on R4. At 0 all draws use the immediate context |
| `r2_mt_render_static` | 1 | splits the main static queue and lets the render thread record dynamic geometry at the same time |
| `r2_mt_render_static_early` | 1 | starts recording eligible static ranges as soon as early visibility finishes sorting. Requires `r2_mt_visibility_early` and `r2_mt_render_static` with `r2_mt_render` on |
| `r2_mt_render_static_workers` | 5 | caps the main scene's static workers at 2 to 5 when `r2_mt_render` and `r2_mt_render_static` are on. The effective cap is also limited to one fewer than the process's available logical processors, with a minimum of one worker. Small queues or gaps can reduce the actual count |
| `r2_mt_render_sun_early` | 1 | starts gathering static sun shadow casters during early visibility on R4. Requires `r2_mt_calculate`, `r2_mt_visibility_early` and `r2_mt_render` |
| `r2_mt_render_sun_task` | 1 | starts recording sun shadows as soon as gathering finishes. At 0 the cascades can still record in parallel in `sync_sun_cascades()` |
| `r2_mt_render_details` | 1 | lets a worker record the main view's grass. At 0 the render thread records the detail list |
| `r2_mt_render_lights` | 1 | lets workers record static local shadows. At 0 the render thread records the shadow casters on an atlas context |
| `r2_mt_render_light_uncached` | 1 | lets workers gather and record static casters while a light's cache warms up. Requires `r2_mt_calculate`, `r2_mt_render` and `r2_mt_render_lights`. At 0 only cached static shadows can go to workers |
| `r2_mt_render_light_grass` | 1 | lets the same workers record eligible [grass shadows](#local-grass-shadows) with `r2_mt_render_lights`. At 0 the render thread records the grass |
| `r2_mt_render_spots` | 1 | lets workers record shadowed spotlights and point light faces independently of `r2_mt_render_lights` |
| `r2_mt_render_spots_volumetric` | 1 | lets `r2_mt_render_spots` batch lights with volumetrics. At 0 the render thread draws both the light and its volume |

The `r2_mt_render_*` settings only take effect with `r2_mt_render 1`.
[HOM](../src/Layers/xrRender/HOM.cpp) has its own setting, `r2_mt`.

With `r2_mt_render_lights 1`, eligible packages use [retained lists](#keeping-a-command-list)
across atlases automatically. The switches `ps_r2_mt_render_light_pipeline` and
`ps_r2_mt_render_light_retained` are internal. Their console and menu entries are commented out.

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

In [`rs_stats`](../src/Layers/xrRender/dxStatsRender.cpp) each geometry row shows vertices
divided by 1024 and draw calls for `Scene`, `Shadow maps` and `Total`. Compare the `Scene`
column first. The shadow counts can change with a stationary camera as different sun
cascades refresh or local lights pass their visibility tests.

For timings, capture a ProfiledDX11 build in Optick.
With `r2_mt_render 0` the `DX11 MT rendering` tag should read 0 and there should be no
deferred lists submitted.

| If you see... | Check |
|---|---|
| a frame without grass after Alt-Tab, the menu or `vid_restart` | `PrepareVisibility`, the frame ids, `Prepare grass frame` and `Sun grass: wait for detail frame` |
| grass missing through a doorway or after you stop moving | try `r__detail_hom_groups 0`. Check `Grass slots pending`, `Grass slots decompressed` and `Grass slots in hidden groups` |
| shadows flickering or staying put as the camera moves | cascade cache invalidation, depth slices, `Sun cascades gathered`, `Sun: join task` and `Rain: join task` |
| missing meshes, a wrong HUD projection or a broken mask | gaps in the static queue, software skinning, transforms and the queues kept for shader bus masks. Check the scope and the HUD separately |
| a frozen NPC or misplaced attachments | the renderable lock, bone updates and how long the visual stays alive. Try a change of animation, death and looting |
| light leaks, missing volumetrics or MSAA edge artifacts | atlas clears, stencil resets, point light faces and animated textures. Try enough lights for several atlases and a mix of immediate and recorded draws |

### Reading a local light capture

Look at both `DEFER_LIGHT_NO_OCCQ` and `DEFER_LIGHT_OCCQ`. The latter covers the whole
`LP_pending` pass, including its shadow maps and lights. Check `light pass shadow atlases`,
`light pass shadow maps` and `Local shadow draws` before comparing two frames.

| I want to know... | Check |
|---|---|
| how much time the render thread spends preparing shadows | `Local shadows: plan package` runs before the first `GENERATE_SHMAPS`. Include it when comparing the cost of all the atlases |
| how many static contexts the main scene uses | compare `Scene static worker limit` with `Scene static workers`. Check `Scene static packets` per context and the cost of `Scene: join static` and `Scene: submit static` |
| why static packets stay on the render thread | `Scene static ineligible` counts packets that require it. `Scene static eligible on main` counts the rest of the gaps. Compare `Scene static range start` and `Scene static packets` for each context with `Scene static adaptive` on and off |
| whether the prefix hides a wait | check `Scene static prefix packets` and compare the combined time in `Scene: draw static prefix`, `Scene: join static` and `Scene: submit static`. The prefix used to be part of submission |
| whether the actor camera survives the update | check `Camera staged` and `Camera reused` in `Camera: commit frame`, then `Early visibility accepted` in `Calculate()`. A shader input change can still discard a reused view |
| how much the early split helps | compare `Scene early baseline packets` with `Scene early static packets`. Check the largest list in `Scene static baseline peak` and `Scene static planned peak` |
| why static packets wait for the regular pass | in `Scene: plan early static`, compare `Scene early eligible`, `Scene early longest run` and `Scene early usable packets`. The last count includes only runs of 256 or more. Mesh, FOV, constant and texture blockers can overlap on the same packet |
| which resources hold up early recording | `Scene early blocked constant` and `Scene early blocked texture` list each name once per queue. Append any following `Scene early name continued` tags for names longer than 31 bytes |
| whether the shadow workers are keeping up | match `Local shadows: retained batch` to `Local shadow atlas` and `Local shadow context`. Check `Local shadows: join` on the render thread |
| how much uncached work reaches the workers | compare `Local shadow fresh captures` with `Local shadow fresh on workers`. Check `Local shadows: wait for capture` and the whole `GENERATE_SHMAPS` interval on the render thread |
| whether the point light faces share grass | look for `Grass local cache hit` after `Grass local filter`. Check `Local grass faces on workers` and `Local grass: record` for the draws |
| how many volumes the workers draw | compare `Local volumetric spots on workers` with `Local spots on workers`. A light can draw both a spot and a volume |
| why `ACCUM_SPOT` takes time with most lights on workers | compare the last `Local spots: record` in each atlas with `Local spots: join` and `Local spots: submit` on the render thread |

A shorter accumulation pass can come with a longer shadow pass. Compare `SHADOWED_LIGHTS`,
CPU frame times including the slow frames, GPU time and draw counts. Adding worker times
to render thread time counts the time they ran together twice.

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
Local lights split the spatial queries, static shadows and spot accumulation into
independent batches.

| Monolith | Commits |
|---|---|
| Main scene recording | `031405714` |
| Instanced grass and cached sun cascades | `6cea7c7d5`, `67777c9f8`, `4258a89ff`, `863e34de2` |
| Grass visibility and slot cache | `aa7a49586`, `2782e3c17` |
| Local shadows and spot accumulation | `0feb1a3f6`, `9d23d2edd`, `27e5d31ea` |
| Local grass shadows | `eabd5cb88`, `6b2ad89d5` |
| Shadow atlas recording and retained lists | `8cffe5b35`, `2910d1b79`, `9f1beba81` |
| Volumetric spot accumulation | `24279464f` |
| Scene and shadow map statistics | `0f5650ff9` |
| Immediate rendering and texture readiness | `49bb19207`, `64143884f`, `1d56491a3` |
