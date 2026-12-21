// vkEngineThread.h : which thread is the engine's main thread, as far as the
// Vulkan renderer is concerned.
//
// The renderer's device-create call runs on the main thread (CRenderDevice::
// Create and Run both do), so it records its thread here. Diagnostics and
// warm-up code on other threads compare against it to tell a stall that costs a
// frame from load-time work that is expected to be slow. The renderer layer
// above stores into it; this layer only reads.

#pragma once

#include <Windows.h>
#include <atomic>

// Zero until the device exists. An inline variable: one definition for every
// translation unit, so no .cpp has to own it.
inline std::atomic<DWORD> g_vk_engine_thread_id{0};

inline void vk_engine_thread_mark_current()
{
	g_vk_engine_thread_id.store(::GetCurrentThreadId(), std::memory_order_relaxed);
}

inline bool vk_on_engine_thread()
{
	return ::GetCurrentThreadId() == g_vk_engine_thread_id.load(std::memory_order_relaxed);
}
