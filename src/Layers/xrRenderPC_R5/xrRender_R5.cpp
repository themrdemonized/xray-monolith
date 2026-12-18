// xrRender_R5.cpp : entry point for the statically-linked Vulkan renderer.
// Mirrors xrRenderPC_R4/xrRender_R4.cpp.

#include "stdafx.h"
#include "r5_stubs.h"
#include "../xrRenderVK/vkLog.h"

BOOL DllMainXrRenderR5(HANDLE hModule, DWORD ul_reason_for_call, LPVOID lpReserved)
{
	switch (ul_reason_for_call)
	{
	case DLL_PROCESS_ATTACH:
		::Render = &RImplementationR5;
		::RenderFactory = &RenderFactoryImpl;
		::DU = &DUImplR5;
		UIRender = &UIRenderImplR5;
		DRender = &DebugRenderImplR5;
		r5_fill_vid_mode_list();
		r5_initconsole();
		// TODO: full xrRender_initconsole() once the shared xrRender console
		// vars compile under USE_VK
		VkLog(ELogCategory::Control, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "xrRender_R5: Vulkan renderer attached");
		break;
	case DLL_THREAD_ATTACH:
	case DLL_THREAD_DETACH:
	case DLL_PROCESS_DETACH:
		break;
	}
	return TRUE;
}

extern "C" {
bool SupportsVulkanRendering();
};

bool SupportsVulkanRendering()
{
	return VK_HW::test_hw() ? true : false;
}
