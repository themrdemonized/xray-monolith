# DX11 texture memory during level changes

If S.T.A.L.K.E.R. Anomaly freezes on the loading screen after several map changes on Steam Deck, Linux or a low-memory Windows PC, compare the same route from one save with and without the experimental texture budget. The budget is off by default.

## Texture memory

Add `-r4_texture_budget` to the engine command line. Look for `[TextureBudget]` at startup and after each bulk upload.

- Under Proton or Wine on Linux, R4 looks for a matching AMD GPU in `Z:/sys/class/drm` and reads its device-wide GTT usage and total. It reads available RAM from `Z:/proc/meminfo`. This works without a fixed Steam Deck memory split.
- On Windows or if those readings are unavailable, R4 uses the DXGI local memory budget for this process and the OS estimate of available physical RAM. Each missing signal is ignored. GTT and RAM can overlap.
- At 72% of the graphics budget or below 1 GiB of available RAM, the loader targets a longest edge of 1024 pixels. At 82% or below 640 MiB it targets 512. This is a soft target for new loads of selected compressed 2D DDS materials with suitable mipmaps. Existing textures stay at their loaded resolution. Files on disk stay intact.
- With `r__clear_resources_on_unload on`, eligible materials unused between unloads can wait for first use. If `r__tex_evict_enabled 1` is set, the renderer can also scan for stale textures every 60 frames under pressure. The configured age, batch size and saved interval stay unchanged.
- `deferred` counts postponed uploads for this pass. `reduced` counts smaller mip requests since the last log entry. Both may be zero. Check for blur or briefly missing materials when entering a new area.

## Weather

R4 loads full-size sky cubes on demand. While the weather blends from A to B, a worker prepares C, including its GPU texture and shader resource view. If C is late, the renderer holds B until C is ready. During a forced weather change or a paused editor preview, the previous sky stays visible until the requested textures are ready. At startup the renderer can use the small reflection cubes while the full-size sky loads.

The weather mixer and editor share up to four recently displayed, inactive cubes. There is no byte limit, so memory use depends on the texture pack. The active pair, pending requests and one predicted cube are separate. With `-r4_texture_budget`, R4 checks memory pressure every 60 frames and releases the inactive cubes under pressure.

With `r__clear_resources_on_unload on`, R4 finishes queued texture loads when leaving a level, then releases the cached, active, requested and predicted skies and clears the sky and reflection bindings.
