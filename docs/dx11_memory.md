# DX11 memory use during level changes

For S.T.A.L.K.E.R. Anomaly players seeing loading-screen freezes after several map changes, first try the model cleanup on its own. Repeat the same route from the same save. If memory still runs low, try the two experimental launch options separately.

## Model cleanup

Run `r__clear_models_on_unload on` in the game console. R4 keeps pooled models until the full level unload can release unused bases. The more aggressive `r__clear_resources_on_unload on` also requests a full model clear and unloads eligible textures. It can increase loading time.

## Texture memory

Add `-r4_texture_budget` to the engine command line. Look for `[TextureBudget]` at startup and after each bulk upload.

- Under Proton or Wine on Linux, R4 looks for a matching AMD GPU in `Z:/sys/class/drm` and reads its device-wide GTT usage and total. It reads available RAM from `Z:/proc/meminfo`. This works without a fixed Steam Deck memory split.
- On Windows or if those readings are unavailable, R4 uses the DXGI local memory budget for this process and the OS estimate of available physical RAM. Each missing signal is ignored. GTT and RAM can overlap.
- At 72% of the graphics budget or below 1 GiB of available RAM, the loader targets a longest edge of 1024 pixels. At 82% or below 640 MiB it targets 512. This is a soft target for new loads of selected compressed 2D DDS materials with suitable mipmaps. Existing textures stay at their loaded resolution. Files on disk stay intact.
- With full resource cleanup, eligible materials unused between unloads can wait for first use. If `r__tex_evict_enabled 1` is set, the renderer can also scan for stale textures every 60 frames under pressure. The configured age, batch size and saved interval stay unchanged.
- `deferred` counts postponed uploads for this pass. `reduced` counts smaller mip requests since the last log entry. Both may be zero. Check for blur or briefly missing materials when entering a new area.

## Weather

Add `-r4_stream_sky` to load full-size sky cubes as the weather mixer needs them. Reflections, clouds and paused previews keep their usual path. Check the sky during a weather change and after a level reload. Loading a new cube may cause a hitch.

Remove either launch option and restart to disable it. Neither option changes system memory limits or requires a texture pack.
