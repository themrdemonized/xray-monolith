// r5_engine_interface_internal.h - declarations shared between the r5_engine_interface.cpp family of
// translation units (device render, screenshot, factory). Include
// after stdafx.h; not part of the renderer's public surface (r5_engine_interface.h).

#pragma once

// r5_screenshot.cpp: the pre-grade frame mirror's lifecycle, driven by
// CRenderDeviceRenderR5 (End, the reset bracket, teardown).
void r5_screenshot_mirror_collect_retired(bool force);
void r5_screenshot_mirror_release();
void r5_screenshot_mirror_free();
void r5_screenshot_mirror_update_pregrade();
void r5_screenshot_mirror_latch_async();
void r5_screenshot_mirror_commit(BOOL submitted);
void r5_screenshot_service_pending(BOOL submitted);

// dxRenderFactory product definition; the table is at the end of r5_engine_interface.cpp, the
// RenderDeviceRender row lives next to its class in r5_device_render.cpp.
#define R5_FACTORY_IMPL(Class, R5Class)                                    \
	I##Class* dxRenderFactory::Create##Class() { return xr_new<R5Class>(); } \
	void dxRenderFactory::Destroy##Class(I##Class* pObject)                  \
	{                                                                        \
		R5Class* p = static_cast<R5Class*>(pObject);                        \
		xr_delete(p);                                                        \
	}
