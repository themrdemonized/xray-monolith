// r5_bus_lifecycle.cpp - the shader bus teardown sequences; see r5_bus_lifecycle.h.

#include "stdafx.h"
#include "r5_bus_lifecycle.h"
#include "r5_bus_buffers.h"
#include "r5_bus_readback.h"
#include "r5_bus_textures.h"
#include "r5_bus_targets.h"
#include "r5_bus_mask.h"
#include "r5_bus_passes.h"

void r5_bus_on_level_unload()
{
	r5_bus_textures_destroy();
	r5_bus_passes_release();
	r5_bus_targets_release();
	r5_bus_mask_release();
}

void r5_bus_on_device_reset()
{
	r5_bus_readback_release();
	r5_bus_buffers_release();
	r5_bus_textures_release();
	r5_bus_passes_release();
	r5_bus_targets_release();
	r5_bus_mask_release();
}

void r5_bus_on_device_destroy()
{
	r5_bus_readback_destroy();
	r5_bus_buffers_destroy();
	r5_bus_textures_destroy();
	r5_bus_passes_release();
	r5_bus_targets_release();
	r5_bus_mask_release();
}
