// Shader bus teardown, one entry point per place the renderer drops the bus's
// device-side objects. Each runs exactly the release sequence its caller needs;
// the three sets differ on purpose (a level unload leaves the readback and
// buffer lanes alone, a device destroy frees what a reset only releases).
#pragma once

// CRender::level_Unload: texture aliases, passes, targets, engine masks.
void r5_bus_on_level_unload();

// Swapchain/render-target reset bracket: everything that names a render target
// or surface about to be replaced, released but still registered.
void r5_bus_on_device_reset();

// CRenderDeviceRenderR5::OnDeviceDestroy: freed outright, with the device idle.
void r5_bus_on_device_destroy();
