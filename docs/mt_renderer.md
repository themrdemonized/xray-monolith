# MT renderer

---

## Intro

The MT renderer can prepare the main view, the sun cascades and the rain shadow map
at the same time. On DX11 several threads can also record draws for a single view.

For example, lets take a single visual, a tree. It can appear in the player's view and in two sun shadow maps. All three draws share the tree model, but they need different transforms. A worker recording a shadow must be able to set the sun's projection without changing the player's view.

Each view has its own scene graph (`CDSGraphManager`) with draw queues and a phase.
The phase tells the renderer which shader to pick for the tree (`PHASE_NORMAL` for the
main view, `PHASE_SMAP` for the shadows). Each thread recording draws uses a separate
backend (`CBackend& cmd_list`) to set transforms and bind textures. When adding a draw,
use the phase and backend the caller passes in.

Two settings control how the renderer divides the work.

* `r2_mt_calculate` lets CPU workers find what's visible and fill the graphs on R2, R3
  and R4. This works independently of `r2_mt_render`.
* `r2_mt_render` lets R4 record draws on DX11 deferred contexts. The render thread
  executes the command lists on the immediate context in draw order.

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

The `RCache` macro expands to [GetRCache()](../src/Layers/xrRender/R_Backend.cpp), which
returns `RImplementation.get_imm_command_list()`. Engine code can get the same backend
through `::Render->get_imm_command_list()`.

For a direct D3D call, use `HW.get_context(cmd_list.context_id)` to get the context for
the draw. `HW.get_context(CHW::IMM_CTX_ID)` always selects the immediate context.
Calling it on a worker can interfere with the render thread.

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

The flowcharts desceibe the process with early visibility, early static recording and early sun gathering enabled.
Each box names the step and the method to look up in the source. Solid arrows show the order of work within a task. Dotted arrows show a task launch or a result another task needs.

The numbers are [DX11 context ids](#dx11-context-ids). Contexts 0–10 record commands.
The render thread executes the lists on the immediate context (11). The assignment
of static ranges and local lights to contexts can change from frame to frame.

### From the camera update to Calculate

[CRenderDevice::on_idle()](../src/xrEngine/device.cpp) calls `FrameMove()`.
Inside it, [CActor::UpdateCL()](../src/xrGame/Actor.cpp) calls `cam_Update()` and
starts early visibility. The actor can continue updating while the workers gather
the main view, pack grass and gather static sun casters. `GMBase` is the main
`CDSGraphManager`. Each sun cascade uses a separate `CDSGraphManager`.

```mermaid
flowchart TD
    F["Update the camera<br/>(CActor::cam_Update())"] --> E["Start early visibility checks<br/>(CRender::StartEarlyVisibility())"]
    E -.-> V["Gather visible static geometry<br/>(CDSGraphManager::r_dsgraph_capture_static())"]
    E -.-> G["Find and pack visible grass<br/>(CDetailManager::PrepareEarlyVisibility())"]
    E --> S["Start sun shadow gathering<br/>(CRender::start_early_sun())"]
    V --> P["Split the static draw queue<br/>(MainScenePass::record_early())"]
    P -.-> W["Record the early static draws<br/>(MainScenePass::record_range())"]
    S -.-> C["Gather static casters for each cascade<br/>(CDSGraphManager::r_dsgraph_capture_static())"]
    S --> M["Confirm the final camera transforms<br/>(CRenderDevice::CommitCameraFrame())"]
    M --> A["Calculate visibility<br/>(CRender::Calculate())"]
```

In Optick, look inside `Render: Frame Move` for `Early visibility: launch`.
`Early visibility: static` fills the main graph in `PHASE_NORMAL`. Each
`Early sun: gather cascade` fills a shadow graph in `PHASE_SMAP`. Both gathers
run on the CPU. Only the main view starts recording draws here. In this frame
the first two `Scene: record static` events used contexts 7 and 8.

[CRender::Calculate()](../src/Layers/xrRender/R_calculate.cpp) checks the staged camera
and calls `Lights.Update()` before checking the early sun transform. In this frame
`Early visibility accepted` and `Early sun accepted` both read 1.
The [level](../src/xrEngine/IGame_Level.cpp) calls `CRender::Render()` as soon as
`Calculate()` returns. The workers can still be busy.

### Recording the scene and sun shadows

The main view and the cascades each gather their own dynamic objects. The main view
waits for portal traversal. Each cascade waits for its own static queue. The render
thread waits for the static **plan** at `Early visibility: join static` so it can start
the remaining ranges before waiting for the dynamic objects.

```mermaid
flowchart TD
    A["Calculate visibility<br/>(CRender::Calculate())"] -.-> M["Gather objects and HUD<br/>(CRender::calculate_main())"]
    A --> R["Prepare the G-buffer<br/>(CRenderTarget::phase_scene_prepare())"]
    A -.-> S["Gather dynamic sun shadow casters<br/>(CRender::calculate_sun_cascades())"]
    R --> B["Start the grass pass<br/>(MainDetailPass::start())"]
    B -.-> D["Prepare grass for all views<br/>(CDetailManager::PrepareFrame())"]
    D --> G["Record main view grass<br/>(CDetailManager::Render())"]
    B --> K["Start the other workers<br/>(MainScenePass::start())"]
    K -.-> T["Record later static draws<br/>(MainScenePass::record_range())"]
    K --> J["Wait for main visibility<br/>(CRender::wait_main_calculation())"]
    M -.-> J
    J --> X["Draw the leading meshes<br/>(MainScenePass::draw_static_prefix())"]
    X --> P["Submit static draws in order<br/>(MainScenePass::finish_static())"]
    T -.-> P
    P --> Y["Draw dynamic objects<br/>(CDSGraphManager::r_dsgraph_render_dynamic())"]
    Y --> H["Wait for grass recording to finish<br/>(MainDetailPass::finish_recording())"]
    G -.-> H
    S --> O["Start recording the sun cascades<br/>(CRender::render_sun_cascades())"]
    O -.-> C["Record opaque shadows<br/>(CRender::render_sun_cascade())"]
    C -->|Cascades with grass| L["Record grass shadows<br/>(finish_sun_shadow_map())"]
    D -.->|Grass ready| L
```

| Optick event | Work in this frame | DX11 context | Graph phase |
|---|---|---|---|
| `calculate_main` | Gather dynamic objects and the HUD | CPU only | `PHASE_NORMAL` |
| `Gather Cascade` | Add dynamic casters to each sun graph | CPU only | `PHASE_SMAP` |
| `DEFER_PART0_SPLIT` | Bind the G-buffer and start the grass and static passes | 11 | `PHASE_NORMAL` |
| `Scene: record static` | Record the remaining static ranges | 5, 6, 9 | `PHASE_NORMAL` |
| `DEFER_DETAILS` | Record grass for the main view | 4 | `PHASE_NORMAL` |
| `Render Cascade` | Record each cascade's opaque casters and any grass | 0, 1, 2 | `PHASE_SMAP` |
| `Scene: submit static` | Execute the static lists and draw the gaps | 11 | `PHASE_NORMAL` |
| `r_dsgraph_render_dynamic` | Draw the main view's dynamic objects | 11 | `PHASE_NORMAL` |

* [MainScenePass::finish_static()](../src/Layers/xrRenderPC_R4/r4_scene.h) draws the
  prefix on 11, joins **both** sets of static workers and submits 5 through 9 in queue
  order. The early lists on 7 and 8 play back between the later lists.
* `Scene dynamic deferred` was 0 throughout Task35. In Task32 it was 1.
  On that path `MainScenePass::record_dynamic()` records on 10 in `PHASE_NORMAL`
  before `finish_static()`. `Scene: submit dynamic` follows static playback on 11.
* [MainDetailPass::record()](../src/Layers/xrRenderPC_R4/r4_R_render.cpp) signals
  `m_detail_frame_ready` as soon as the instances are ready. Only a cascade drawing
  grass waits for this signal, after recording its opaque casters. It can record grass
  while the main view is still recording its own grass on 4.

### Playback and lighting

After `finish_recording()`, the render thread copies depth for the scope
(`DEFER_SCOPE_ZB_COPY`) and issues light queries on 11 (`DEFER_TEST_LIGHT_VIS`).
Only then does `DEFER_PART1_SPLIT` submit the grass list from 4 to 11.
`CRenderTarget::phase_scene_begin()` restores the G-buffer state for the HUD and
LODs in `PHASE_NORMAL`. If `GMBase.bus_mask_runs()` is true, the renderer draws
the shader bus masks just after `phase_scene_end()`.

Task35 had no rain pass. On wet frames `Calculate()` also schedules
[calculate_rain() and render_rain()](../src/Layers/xrRenderPC_R4/r4_R_rain.cpp)
on the auxiliary graph. The rain shadow uses context 3 and `PHASE_SMAP`.
`CRender::sync_rain()` calls `flush_rain()` to submit the shadow and draw wet
surfaces on 11.

```mermaid
flowchart TD
    Q["Test which local lights are visible<br/>(CDSGraphManager::r_dsgraph_capture_lights())"]
    Q --> D["Play back the grass draws<br/>(MainDetailPass::submit())"]
    D --> H["Draw the HUD<br/>(CDSGraphManager::r_dsgraph_render_hud())"]
    H --> L["Draw distant geometry<br/>(CDSGraphManager::r_dsgraph_render_lods())"]
    L --> W["Draw wallmarks<br/>(CWallmarksEngine::Render())"]
    W -->|Dry| S
    W -->|Rain pending| R["Draw wet surfaces<br/>(CRender::sync_rain())"]
    R --> S["Wait for the sun shadow maps<br/>(CRender::sync_sun_cascades())"]
    S --> C["Apply sunlight from near to far<br/>(CRender::accumulate_cascade())"]
    C --> E["Draw emissive geometry<br/>(CDSGraphManager::r_dsgraph_render_emissive())"]
    E --> N["Draw local lighting<br/>(CRender::render_lights())"]
    N --> F["Combine and postprocess<br/>(CRenderTarget::phase_combine())"]
```

At `DEFER_SUN`, the render thread waits for the sun workers.
[CRender::accumulate_cascade()](../src/Layers/xrRender/R_sun.cpp) appends the lighting
draws to each cascade's own list before submitting it. The near, middle and far lists
execute on 11 in that order, from contexts 0, 1 and 2. `CRenderTarget::accum_direct_blend()`
follows on 11.

The render thread draws emissive geometry on 11 in `PHASE_NORMAL` (`DEFER_SELF_ILLUM`).
It calls `render_lights()` for the two [local light packages](#local-lights), then
starts `DEFER_LIGHT_COMBINE`.
[CRenderTarget::phase_combine()](../src/Layers/xrRenderPC_R4/r4_rendertarget_phase_combine.cpp)
calls `CRender::render_forward()` for the remaining `PHASE_NORMAL` geometry. After the
render callbacks finish, `CRenderDevice::End()` closes the frame.

When adding a copy for a scope, an SSFX effect or a [shader bus](shader_bus.md) stage,
check where the renderer **executes** the last draw that writes to the target.
Finishing the recording alone leaves the texture untouched.

### Main scene

The main view traverses the portals once. With `r2_mt_calculate` on and both static
and dynamic drawing enabled, the main visibility task gathers static geometry while
another task gathers dynamic objects. Both read the same sector frustums. Only the
static path updates the set of seen visuals, LODs and water. Only the dynamic path
binds objects and calls renderables. On the regular path both finish before the HUD
adds its draws to the graph.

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
It gathers the HUD after the dynamic objects. On this path the render thread can
start the G-buffer and dispatch static draws while the dynamic worker finishes.
It calls `wait_main_calculation()` just before `scene.render(split)`.

[The device](../src/xrEngine/device.cpp) stages a world camera frame when early
visibility starts. Visibility, grass and early static draws share the same view,
projection and previous frame transforms. After object updates and precaching,
the device checks the camera again. It reuses the staged frame when the inputs
match. Otherwise it builds the final view separately so workers can finish reading
the original one. Only the final view updates the render cache and camera history.
HUD and attached camera projections, wind and grass benders still update after
`FrameMove`.

The regular path handles other cameras, the second viewport, precaching and portal
diagnostics. If the final camera or resolution changed, the renderer joins the early
tasks, discards their results and gathers again. In Optick look for
`Early visibility: launch` between `Actor: camera update` and `Actor: legs update`.
When the actor waits for the weapon, look for the launch after the legs update
and before `Actor: player HUD update`. Check `Early visibility accepted` in `Calculate()`.
Compare `Early visibility: join static` and `Main visibility: join task` together.

#### Occlusion maps

All four renderers use [Intel Masked Occlusion Culling](../src/3rd%20party/MaskedOcclusionCulling/README.md)
for the authored triangles in `level.hom`. [CHOM::RenderView()](../src/Layers/xrRender/HOM.cpp)
takes the eye and transform from the same camera snapshot. It queries the
level's occlusion tree, checks face orientation for one-sided triangles and
submits the triangles front to back. Grass, portals and scene geometry can
read the resulting depth buffer concurrently.

The [shared buffer](../src/Layers/xrRender/HOM_MOC.h) projects the eight corners
of a bounding box in two groups of four using SSE2. It expands the screen
rectangle by one sample on each side and tests its nearest depth with a
10 cm bias towards the camera. Boxes that cross the near plane stay visible.
Portals use the clipped polygon to get a tighter rectangle. The rasterizer
selects SSE2, SSE4.1 or AVX2 at runtime.

The default depth buffer is 512 × 288. To compare resolutions at the same
camera position, change `r__hom_moc_resolution` and check `CHOM::Render`,
`HOM authored coverage percent` and the scene draw counts. A larger buffer
can preserve smaller openings and costs more to clear and rasterize.

#### Automatic wall occlusion

On R4, set `r__hom_auto 1` before loading the level. The [level loader](../src/Layers/xrRenderPC_R4/r4_loader.cpp)
keeps positions and indices from `level.geom` until it has loaded the visuals.
[AutoHOM](../src/Layers/xrRenderPC_R4/r4_hom.cpp) extracts near-vertical triangles from
static concrete, stone, metal, wood, sign and door meshes using the default
opaque shader. Both quality variants must write depth. The loader then frees
the temporary geometry.

At the end of `GMBase.r_dsgraph_capture_static()`, `AutoHOM::filter()` uses walls
that made it into the first opaque queue this frame. This keeps walls dropped by
portal traversal, LOD or the authored HOM from hiding other geometry. The static
worker owns a second MOC buffer so it can rasterize walls while other workers
read the authored map. Each triangle must pass the area, distance, facing and
frustum tests. When the triangle budget is full, large nearby walls facing the
camera take priority.

Both maps inset exposed edges by at least half a sample to keep narrow
openings visible. At level load, each triangle can pair with a neighbor if
the shared edge is the longest edge of both triangles. That diagonal stays
closed when both faces are submitted on opposite sides of it. The automatic
pass tests ordinary static meshes and expands tree bounds by two metres for
wind and benders.

This happens before sorting and recording on both the early and regular paths.
It saves static draws and sorting work. The initial gathering cost stays in
`r_dsgraph_capture_static`. Grass, dynamic objects, lights and shadow passes keep
their existing visibility tests. The automatic pass works without `level.hom`.

In a profiled R4 build, `rs_hom_depth_draw on` samples both maps at 128 × 72.
Gray comes from the authored HOM, cyan from automatic walls. Brighter cells
are closer. Turn it off before profiling. Compare `HOM: automatic walls`,
`HOM static packets avoided` and `Scene static total` with the same camera.
Once the level has loaded with automatic walls enabled, toggle `r__hom_auto`
between 0 and 1 to compare the two paths.

#### Splitting the static queue

With `r2_mt_render` and `r2_mt_render_static` on, [MainScenePass](../src/Layers/xrRenderPC_R4/r4_scene.h)
can split the first opaque static queue once it has at least 256 packets. This pass
has one draw packet per static visual. The early visibility worker sorts the queue
when it gathers the static geometry. Otherwise `MainScenePass` sorts it before splitting.

1. `select_runs()` scans the sorted queue for consecutive packets a worker can record.
   An unsupported mesh or a texture that needs the render thread ends a run. Only
   runs of at least 256 packets qualify.
2. The renderer gives each selected run one context. If there are more runs than
   contexts, it keeps the longest runs, preferring the earlier run on a tie.
3. `balance()` assigns spare contexts to the runs with the most packets per list.
   It keeps at least 256 packets in every list.

The device reserves five static contexts. `r2_mt_render_static_workers` sets the limit
from 2 to 5. The renderer also caps it at one fewer than the logical processors
available to the process, with a minimum of one.

#### Early static recording

With `r2_mt_render_static_early` on, the early visibility worker can start recording
while the game finishes updating objects. Every draw in an early list needs a regular
or progressive mesh, the default field of view, ready DDS textures and shader constants
available at the start of early visibility. Trees wait for the current benders and wind.

A single tree in the middle of a list can delay the whole list. To let the surrounding
meshes start early, `plan_early()` tries moving the boundaries between lists within
each selected run. It keeps a change only if more packets can start early with the
same worker count and the same gaps on the render thread. Each list still needs at
least 256 packets. The largest list can grow by up to 25% over the initial split.

The render thread starts the remaining ranges in `DEFER_PART0_SPLIT`. Frames that
may evict textures use the regular recording path. If the final view or shader
inputs change, the renderer discards the early lists before gathering again.

In Optick, compare `Scene early static packets` with `Scene static on workers`.
Check where `Scene: record static` starts relative to the end of `Render: Frame Move`.
An early dispatch can still start after the update if visibility takes longer.

#### Drawing in queue order

When workers have static draws to record, the render thread can record the dynamic queue on
`SceneDynamic` at the same time. Software skinning, a progressive mesh that changes shared
LOD state or a texture that needs the render thread can keep the queue on the immediate
context. If `bus_mask_runs()` is true, keep the packets and their transforms around for the
mask pass.

The render thread draws any leading static meshes on the immediate context before
waiting for workers. It stops at the first worker range or an unsupported visual.
After the workers finish, `finish_static()` resumes at the first undrawn packet.
It executes the lists in queue order and draws the gaps between them on the immediate
context. Additional static passes follow, then the dynamic draws.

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
casters alongside the main view. [CLight_DB::sun_transform](../src/Layers/xrRender/Light_DB.cpp)
uses the staged camera position and the current sun direction from the environment.
Each cascade that needs a fresh map traverses the outdoor sector with its own light
frustum.

After `Lights.Update()`, `early_sun_matches()` checks the camera, sun transform, outdoor
sector and cascade settings. If they still match, each cascade waits for its own
static graph and adds the dynamic casters. A mismatch or a possible texture eviction
leaves gathering to the regular path.

Early gathering reserves only the CPU graphs. `OnFrameBegin()` resets every backend
to the immediate context, so the sun task assigns the deferred contexts after
gathering, including for cached maps that still need to accumulate lighting.
Grass uses the main view's prepared instances.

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

In Task35, `DEFER_LIGHT_NO_OCCQ` contained one atlas and `DEFER_LIGHT_OCCQ` had
none. This is the `SHADOWED_LIGHTS` part of [CRender::render_lights()](../src/Layers/xrRender/lights_render.cpp)
for that atlas. As each light becomes ready, `LocalSpotAccumulation::consider()`
can dispatch a batch through `flush()`. In Optick, `Local spots: record` overlaps
`GENERATE_SHMAPS`. The lights read the atlas during playback in `ACCUM_SPOT`.

```mermaid
flowchart TD
    A["Start the shadow atlas<br/>(LocalShadowAtlas::begin())"]
    A -.-> W["Record static shadows<br/>(LocalShadowAtlas::record())"]
    A --> Q["Batch spatial queries<br/>(LocalShadowQueries::begin())"]
    Q -.-> V["Find potential casters<br/>(LocalShadowQueries::query_range())"]
    Q --> I["Collect query results<br/>(LocalShadowQueries::take())"]
    V -.->|Batched lights| I
    I --> D["Record remaining shadows<br/>(CRender::render_lights())"]
    D -.->|Ready batches| B["Record spotlight draws<br/>(LocalSpotAccumulation::flush())"]
    D --> F["Submit the shadow maps<br/>(LocalShadowAtlas::finish())"]
    W -.-> F
    F --> J["Wait for spotlight batches<br/>(LocalSpotAccumulation::join())"]
    B -.-> J
    J --> P["Play back spotlight batches in order<br/>(LocalSpotAccumulation::submit_at())"]
```

In `GENERATE_SHMAPS`, the render thread clears the atlas on 11. The spatial queries
run on the CPU. Three workers record static casters on 0, 1 and 2 while the render
thread records the remaining casters on 3. All four use `PHASE_SMAP`. With fewer
workers, `capture_context()` gives the render thread the next free shadow context.

The spotlight workers use 5, 6 and 7 for `draw_spot()` and any `draw_spot_volume()`
calls. The render thread submits the shadow lists on 11 before it submits the
spotlight lists on the same context.

For several atlases, `plan_package()` can start static recording before the first
clear. Task22 shows these jobs as `Local shadows: retained batch`. Each atlas still
finishes playback before the next clear. Unshadowed lights follow on 11.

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
that draws the visual. On R4, pass the same phase to `apply_object()` and `Render()` so
shadow draws skip the object's lighting update. Here's the draw once the caller has
supplied `cmd_list` and `phase`, bound the shader and textures and picked the LOD.

```cpp
cmd_list.set_xform_world(world);
RImplementation.apply_object(cmd_list, object, phase);
cmd_list.apply_lmaterial();
cmd_list.LOD.set_LOD(lod);
visual->Render(cmd_list, lod, phase);
```

In shared code, [`apply_graph_object`](../src/Layers/xrRender/r__dsgraph_render.cpp#L105)
handles the renderer-specific call and applies the material.
See [`render_queue_range`](../src/Layers/xrRender/r__dsgraph_render.cpp#L163) for the full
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
| set object lighting and material | `apply_object(cmd_list, object, phase)` on R4 or `apply_object(cmd_list, object)` on R1–R3, then `cmd_list.apply_lmaterial()` |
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
| `r__hom_moc_resolution` | 512 | width of both occlusion maps, rounded to the nearest multiple of 128 (128 to 1024). Height is 9/16 of the width |
| `r__hom_auto` | 0 | enables automatic wall occlusion on R4. Enable before level load to build the wall list |
| `r__hom_auto_distance` | 40 | requires at least one vertex of each triangle within this distance in metres (1 to 100) |
| `r__hom_auto_min_area` | 1 | minimum area in square metres for each wall triangle (0.25 to 64) |
| `r__hom_auto_max_triangles` | 512 | limits the number of wall triangles rasterized per view (1 to 4096) |
| `r__detail_hom_groups` | 1 | tests groups of grass slots for occlusion. At 0 individual slot tests still run |
| `r2_mt_render` | 1 | enables DX11 deferred recording on R4. At 0 all draws use the immediate context |
| `r2_mt_render_static` | 1 | splits the main static queue and lets the render thread record dynamic geometry at the same time |
| `r2_mt_render_static_early` | 1 | starts recording eligible static ranges as soon as early visibility finishes sorting. Requires `r2_mt_visibility_early` and `r2_mt_render_static` with `r2_mt_render` on |
| `r2_mt_render_static_workers` | 5 | caps the main scene's static workers at 2 to 5 when `r2_mt_render` and `r2_mt_render_static` are on. The effective cap is also limited to one fewer than the process's available logical processors, with a minimum of one worker. Small queues or gaps can reduce the actual count |
| `r2_mt_render_sun_early` | 1 | starts gathering static sun shadow casters during early visibility on R4. Requires `r2_mt_calculate`, `r2_mt_visibility_early` and `r2_mt_render` |
| `r2_mt_render_sun_task` | 1 | lets the sun task record shadows after gathering when render target arrays are available. At 0 the cascades can still record in parallel in `sync_sun_cascades()` |
| `r2_mt_render_details` | 1 | lets a worker record the main view's grass. At 0 the render thread records the detail list |
| `r2_mt_render_lights` | 1 | lets workers record static local shadows. At 0 the render thread records the shadow casters on an atlas context |
| `r2_mt_render_light_uncached` | 1 | lets workers gather and record static casters while a light's cache warms up. Requires `r2_mt_calculate`, `r2_mt_render` and `r2_mt_render_lights`. At 0 only cached static shadows can go to workers |
| `r2_mt_render_light_grass` | 1 | lets the same workers record eligible [grass shadows](#local-grass-shadows) with `r2_mt_render_lights`. At 0 the render thread records the grass |
| `r2_mt_render_spots` | 1 | lets workers record shadowed spotlights and point light faces independently of `r2_mt_render_lights` |
| `r2_mt_render_spots_volumetric` | 1 | lets `r2_mt_render_spots` batch lights with volumetrics. At 0 the render thread draws both the light and its volume |

The `r2_mt_render_*` settings only take effect with `r2_mt_render 1`.
[HOM](../src/Layers/xrRender/HOM.cpp) has its own setting, `r2_mt`.

With `r2_mt_render_lights 1`, eligible packages use [retained lists](#keeping-a-command-list)
across atlases automatically.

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

### Reading an Optick capture

Look at both `DEFER_LIGHT_NO_OCCQ` and `DEFER_LIGHT_OCCQ`. The latter covers the whole
`LP_pending` pass, including its shadow maps and lights. Check `light pass shadow atlases`,
`light pass shadow maps` and `Local shadow draws` before comparing two frames.

| I want to know... | Check |
|---|---|
| how much time the render thread spends preparing shadows | `Local shadows: plan package` runs before the first `GENERATE_SHMAPS`. Include it when comparing the cost of all the atlases |
| how many static contexts the main scene uses | compare `Scene static worker limit` with `Scene static workers`. Check `Scene static packets` per context and the cost of `Scene: join static` and `Scene: submit static` |
| why static packets stay on the render thread | `Scene static ineligible` counts packets that require the render thread. `Scene static eligible on main` counts packets in runs that were too short or didn't get a context. Use `Scene static range start` and `Scene static packets` to locate the gaps |
| whether the prefix hides a wait | check `Scene static prefix packets` and compare the combined time in `Scene: draw static prefix`, `Scene: join static` and `Scene: submit static` |
| whether the actor camera survives the update | check `Camera staged` and `Camera reused` in `Camera: commit frame`, then `Early visibility accepted` in `Calculate()`. A shader input change can still discard a reused view |
| whether the sun uses the early static queues | look for `Early sun: launch` and `Early sun accepted`. Check `Early sun: join cascade` for time spent waiting on each static queue |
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

#### Sun GPU timings

On the DX11 GPU track, expand `DEFER_SUN`. Each refreshed cascade has a
`SE_SUN_SMAP_NEAR`, `SE_SUN_SMAP_MIDDLE` or `SE_SUN_SMAP_FAR` event. Each
lighting pass has a corresponding `SE_SUN_LIGHT_*` event, including any
min/max work. A cached cascade has only the lighting event. `SE_SUN_BLEND`
covers the final blend.

With deferred rendering the render thread inserts timestamps between the
shadow and lighting commands before submitting the list. The GPU executes
both passes in the original order. Use the GPU track for their durations
and the worker tracks for recording time.

#### Tree visibility

On DX11, `r4_tree_lod_distance_scale` sets an additional distance limit for
main-view trees with an authored billboard. Set it to 0 to use only the
projected-size thresholds. The default of 0.6 uses 60% of the camera far
plane with a minimum of 50 metres. The distance is
measured to the near side of the tree's bounding sphere. Below 60 degrees
of FOV, zoom extends that range by a factor of 60 divided by the FOV.

The usual projected-size test can switch to billboards sooner. When
`r2_ssa_lod_a` is greater than `r2_ssa_lod_b`, the distance limit fades in
billboards over the last tenth of the range. Equal values switch at the
limit. Shadow maps keep their own mesh selection.

Compare `Tree LOD distance` and `Scene LOD billboards` in `LODS: Render` with
the scene's `Tree static triangles`. The billboard count includes all queued
LOD visuals. Several can share one `FLORA_LODS` draw in `rs_stats`.

#### Compact leaf shadows

On DX11, `r4_compact_leaf_shadows` defaults to 1. When enabled, shadow maps
(sun cascades, rain and local lights) draw verified two-sided tree foliage once
with backface culling disabled instead of submitting both opposite-winding
sides. Shadow queues also sort opaque casters before alpha-tested passes so
Early-Z and Hi-Z can reject occluded foliage deterministically.

During level load, `r4_loader.cpp` checks fixed tree meshes (`MT_TREE_ST`)
using a compatible alpha-tested shadow pass (`shadow_direct_tree_aref` or
`shadow_direct_tree_s_aref` with `shadow_direct_base_aref`, depth-only color
mask, no GS/HS/DS, and reflected inputs limited to position and `TEXCOORD0`).
Each triangle must pair with an opposite-winding face whose vertices have
identical position and packed `TEXCOORD0` UV/wind data. Matching ranges share
a compact index buffer reusing the original vertex buffer. Incompatible shaders
or meshes keep their original geometry automatically.

#### DX11 GPU pass optimizations

All five DX11 GPU pass controls default to 1 and can be toggled live without
reloading the level:

- `r4_fast_detail_shadows`: Binds a lightweight depth-only alpha-test pass
  (`bus_mask_cutout` PS, no bump maps, stencil disabled, color writes disabled)
  when drawing grass details into sun and local shadow maps, instead of the full
  4-target G-buffer grass pixel shader.
- `r4_skip_unused_upscale_pos`: Skips full-resolution position/heat upscaling
  (`SSFX_POS_UPSCALE`), `SSFX_FULLRES_STENCIL` and redundant `DEFER_SCOPE_ZB_COPY`
  when 3DSS scopes, nightvision, heatvision and fake 2D scopes are inactive.
- `r4_optimize_sss_ext`: Skips empty light groups in extended screen-space
  shadows (`phase_ssfx_sss_ext`), avoiding fullscreen passes and copies when
  zero (or at most four) local SSS lights are active.
- `r4_optimize_combine`: Skips reflected 4-instruction passthrough `pp_lut` and
  `pp_bloom` copies, unused quarter/eighth-resolution blur mips, empty water
  SSR clears/copies, redundant `rt_ssfx_temp` clears and unchanged `copy_glass`
  updates during `phase_combine`.
- `r4_gbuffer_aref_sort`: Sorts opaque G-buffer passes before alpha-tested
  foliage in `PHASE_NORMAL` (`DEFER_PART0_SPLIT`) so opaque geometry primes
  Early-Z/Hi-Z and defragments early-static worker runs.

#### Tree instancing estimates

During a ProfiledDX11 capture, [TreeInstanceProfile](../src/Layers/xrRenderPC_R4/r4_tree_profile.h)
counts tree and bush draws in the priority 0 static queues. Look for
`Tree instancing: scene`, `Tree instancing: sun`, `Tree instancing: local` and
`Tree instancing: rain`. Each event measures the cost of counting the packets.
The renderer still draws them individually.

The scene estimate covers the entire queue across all workers. Each shader pass,
sun cascade and local light face gets its own groups. `Tree sun cascade` identifies
the cascade. Cached cascades that skip drawing have no event. `Tree local worker`
shows which local shadow draws went through the atlas workers.

`Tree static triangles` counts fixed tree triangles across priority 0 passes.
For shadows, `Tree shadow aref triangles` counts the supported subset whose
vertex shader name contains `_aref`. This measures submitted geometry before
backface culling and alpha testing. When `r4_compact_leaf_shadows` is enabled,
`Tree compact shadow draws` and `Tree shadow triangles saved` report the shadow
draws using the compact index buffer and the triangles omitted.

A group needs at least two fixed meshes with the same geometry range, shaders,
state, constants table and textures. The estimate assumes an instanced shader
can supply each placement's transform and lighting. Progressive meshes,
unsupported packets and singletons keep their individual draws.

Compare `Tree packets` with `Tree projected draws` for a minimum group size of
two. For example, a group of six saves five draws at thresholds two and four,
and none at eight. Compare `Tree draws saved min 2`, `Tree draws saved min 4`
and `Tree draws saved min 8` separately. Sum each threshold across views to
estimate the savings for a frame.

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
