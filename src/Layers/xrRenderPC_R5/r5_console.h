#pragma once
//	The console variables and commands only the Vulkan renderer has. The ones every renderer registers are in
//	xrRender_console.cpp.

//	Registers them. Called once, right after r5_initconsole has registered the shared set.
void r5_register_console();

//	Buffer visualiser mode read by the composite pass; 0 shows the lit scene. Modes 1-11 each pick a buffer.
extern int r__vkdebug_gbuffer;
//	1 also applies the output grade in windowed and borderless mode (r5_output_grade.cpp).
extern int r__vk_grade_windowed;
//	Ceiling for the residency controller's streaming target, as a fraction of the physical device-local heap
//	(VK_HW::DeviceLocalStreamingBudget, vkHW.cpp).
extern float r__vk_streaming_budget;
//	Level-load budget in milliseconds for building pipelines ahead of use (r5_loader.cpp); 0 = off.
extern int r__vk_prewarm_ms;
//	Minimum cap in MB on decoded DDS payloads held in system memory before first bind; the cap is a quarter of
//	physical RAM when that is larger (vkSH_Texture.cpp). 0 = no cap.
extern int r__vk_ram_payload_mb;
//	1 packs shadowed spot lights into one shadow-map atlas per pass, as R4 does; 0 renders one light per pass.
//	Read once per frame.
extern int r__vk_spot_atlas_pack;
//	Bitmask of extra queue submits inside a frame: bit 0 after the G-buffer, bit 1 after the sun shadows.
//	0 submits the frame once.
extern int r__vk_split_submit;
//	rt_Depth rests in a read-only depth layout between scopes: 0 off, 1 on, 2 audit only (logs the scopes that
//	would need a write). Read when the render targets are created.
extern int r__vk_depth_ro;
