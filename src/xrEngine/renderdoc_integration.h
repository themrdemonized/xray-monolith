#pragma once

ENGINE_API void renderdoc_initialize();
ENGINE_API bool renderdoc_api_live();
ENGINE_API void renderdoc_poll_captures();
ENGINE_API void renderdoc_trigger_capture(u32 frames);
ENGINE_API void renderdoc_open_replay_ui();
ENGINE_API void renderdoc_set_overlay(bool visible);
ENGINE_API bool renderdoc_overlay_enabled();
ENGINE_API void renderdoc_set_active_window(void* device, void* window);

// device and queue_or_cmd are the API's own handles: nullptr for D3D11 (the annotation rides the immediate
// command stream), the Vulkan device pointer and the command buffer being recorded for Vulkan.
ENGINE_API void renderdoc_annotate_frame(const Fvector4* shader_params, u32 count, void* device = nullptr, void* queue_or_cmd = nullptr);
