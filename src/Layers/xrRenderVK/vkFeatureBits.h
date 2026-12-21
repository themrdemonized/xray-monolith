// vkFeatureBits.h : the VkBool32 members of the Vulkan 1.2 and 1.3 feature structs as one table of
// pointers to member per struct, plus the three operations on them that device creation (vkDeviceInit.cpp)
// and Streamline's feature merge (vkStreamline.cpp) share. Walking members by name keeps the loops well
// defined where a byte-stepping walk over the struct is not, and a bit added by a newer header is a
// one-line addition to the table.
//
// Each table lists every flag between the first and the last member the two callers care about, in
// declaration order; sType and pNext are not flags and are not listed.

#pragma once

#include <cstdint>
#include <vulkan/vulkan.h>

namespace vk_feature_bits
{
template <class Features>
struct Table;

template <>
struct Table<VkPhysicalDeviceVulkan12Features>
{
	using F = VkPhysicalDeviceVulkan12Features;
	static constexpr VkBool32 F::* kBits[] = {
		&F::samplerMirrorClampToEdge,
		&F::drawIndirectCount,
		&F::storageBuffer8BitAccess,
		&F::uniformAndStorageBuffer8BitAccess,
		&F::storagePushConstant8,
		&F::shaderBufferInt64Atomics,
		&F::shaderSharedInt64Atomics,
		&F::shaderFloat16,
		&F::shaderInt8,
		&F::descriptorIndexing,
		&F::shaderInputAttachmentArrayDynamicIndexing,
		&F::shaderUniformTexelBufferArrayDynamicIndexing,
		&F::shaderStorageTexelBufferArrayDynamicIndexing,
		&F::shaderUniformBufferArrayNonUniformIndexing,
		&F::shaderSampledImageArrayNonUniformIndexing,
		&F::shaderStorageBufferArrayNonUniformIndexing,
		&F::shaderStorageImageArrayNonUniformIndexing,
		&F::shaderInputAttachmentArrayNonUniformIndexing,
		&F::shaderUniformTexelBufferArrayNonUniformIndexing,
		&F::shaderStorageTexelBufferArrayNonUniformIndexing,
		&F::descriptorBindingUniformBufferUpdateAfterBind,
		&F::descriptorBindingSampledImageUpdateAfterBind,
		&F::descriptorBindingStorageImageUpdateAfterBind,
		&F::descriptorBindingStorageBufferUpdateAfterBind,
		&F::descriptorBindingUniformTexelBufferUpdateAfterBind,
		&F::descriptorBindingStorageTexelBufferUpdateAfterBind,
		&F::descriptorBindingUpdateUnusedWhilePending,
		&F::descriptorBindingPartiallyBound,
		&F::descriptorBindingVariableDescriptorCount,
		&F::runtimeDescriptorArray,
		&F::samplerFilterMinmax,
		&F::scalarBlockLayout,
		&F::imagelessFramebuffer,
		&F::uniformBufferStandardLayout,
		&F::shaderSubgroupExtendedTypes,
		&F::separateDepthStencilLayouts,
		&F::hostQueryReset,
		&F::timelineSemaphore,
		&F::bufferDeviceAddress,
		&F::bufferDeviceAddressCaptureReplay,
		&F::bufferDeviceAddressMultiDevice,
		&F::vulkanMemoryModel,
		&F::vulkanMemoryModelDeviceScope,
		&F::vulkanMemoryModelAvailabilityVisibilityChains,
		&F::shaderOutputViewportIndex,
		&F::shaderOutputLayer,
		&F::subgroupBroadcastDynamicId,
	};
};

template <>
struct Table<VkPhysicalDeviceVulkan13Features>
{
	using F = VkPhysicalDeviceVulkan13Features;
	static constexpr VkBool32 F::* kBits[] = {
		&F::robustImageAccess,
		&F::inlineUniformBlock,
		&F::descriptorBindingInlineUniformBlockUpdateAfterBind,
		&F::pipelineCreationCacheControl,
		&F::privateData,
		&F::shaderDemoteToHelperInvocation,
		&F::shaderTerminateInvocation,
		&F::subgroupSizeControl,
		&F::computeFullSubgroups,
		&F::synchronization2,
		&F::textureCompressionASTC_HDR,
		&F::shaderZeroInitializeWorkgroupMemory,
		&F::dynamicRendering,
		&F::shaderIntegerDotProduct,
		&F::maintenance4,
	};
};

//	Raises in `dst` every flag `src` has set.
template <class Features>
void Merge(Features& dst, const Features& src)
{
	for (VkBool32 Features::* bit : Table<Features>::kBits)
		if (src.*bit)
			dst.*bit = VK_TRUE;
}

//	Raises in `enabled` every flag `wanted` sets that `supported` also has. Returns how many wanted flags
//	`supported` lacks.
template <class Features>
std::uint32_t EnableSupported(Features& enabled, const Features& wanted, const Features& supported)
{
	std::uint32_t unsupported = 0;
	for (VkBool32 Features::* bit : Table<Features>::kBits)
	{
		if (!(wanted.*bit))
			continue;
		if (supported.*bit)
			enabled.*bit = VK_TRUE;
		else
			++unsupported;
	}
	return unsupported;
}

//	True when `named` sets at least one flag and `have` sets all of those.
template <class Features>
bool AllEnabled(const Features& have, const Features& named)
{
	bool any = false;
	for (VkBool32 Features::* bit : Table<Features>::kBits)
	{
		if (!(named.*bit))
			continue;
		if (!(have.*bit))
			return false;
		any = true;
	}
	return any;
}
} // namespace vk_feature_bits
