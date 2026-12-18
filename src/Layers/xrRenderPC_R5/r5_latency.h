#pragma once
//	What the engine's frame loop asks the Vulkan renderer for latency reduction and measurement: the R5
//	side of the hooks xrEngine/device.cpp has for R4's Streamline wrapper. Kept free of Vulkan and vendor
//	headers because the engine includes it. Every call is a no-op when the device has no such support.

void r5_latency_frame_begin();               //	once per engine frame, from CRenderDevice::on_idle
void r5_latency_sleep();                     //	before the simulation of a frame starts
void r5_latency_marker(u32 pcl_marker);      //	numeric value of the sl::PCLMarker the engine passes to SetStreamlineMarker
bool r5_latency_is_ping_message(u32 message); //	a window message that asks for a latency ping marker

//	Console side (ssfx_reflex): 0 off, 1 on, 2 on with boost. Stores the choice and, once a device exists,
//	applies it. Prints R4's "isn't available" line itself when Reflex cannot run, so callers print nothing.
void r5_latency_set_reflex(u32 mode);

//	Applies the stored ssfx_reflex choice to a device that has just been created, as R4 does when Streamline
//	starts: a new Streamline session starts with Reflex off. Silent when Reflex is not available.
void r5_latency_device_created();
