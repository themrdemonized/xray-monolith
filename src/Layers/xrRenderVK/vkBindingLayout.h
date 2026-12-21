// vkBindingLayout.h : the R5 Vulkan binding-window math, with no xrCore dependency.
//
// Shared by vkConstantTable.h (engine) and the offline shader validator
// (utils/r5_shader_validator/r5_validator.h), which cannot include
// vkConstantTable.h because that pulls in xrCore. DXC's -fvk-*-shift values,
// reflection and pipeline layout construction all derive from these windows, so
// the file is hashed into the shader-cache key (R5XformCompilerFile in
// xrRender_R5.vcxproj). Keep it free of engine types.

#pragma once

#include <cstdint>

// ---------------------------------------------------------------------------
// Binding model. Each t/s/u class has six disjoint 128-slot stage windows; cbuffers use six
// 16-slot windows at 256..351. DXC's -fvk-*-shift values, reflection and pipeline layout
// construction use these helpers as inverses.
// ---------------------------------------------------------------------------
enum R5_VK_StageOrdinal : uint32_t
{
    R5_VK_STAGE_PIXEL = 0,
    R5_VK_STAGE_VERTEX,
    R5_VK_STAGE_GEOMETRY,
    R5_VK_STAGE_HULL,
    R5_VK_STAGE_DOMAIN,
    R5_VK_STAGE_COMPUTE,
    R5_VK_STAGE_COUNT,
};

enum R5_VK_ResourceClass : uint32_t
{
    R5_VK_RESOURCE_TEXTURE,
    R5_VK_RESOURCE_SAMPLER,
    R5_VK_RESOURCE_UAV,
};

static constexpr uint32_t R5_VK_RESOURCE_SLOT_COUNT = 128;
static constexpr uint32_t R5_VK_RESOURCE_STAGE_COUNT = R5_VK_STAGE_COUNT;
static constexpr uint32_t R5_VK_RESOURCE_CLASS_STRIDE = R5_VK_RESOURCE_SLOT_COUNT * R5_VK_RESOURCE_STAGE_COUNT;
static constexpr uint32_t R5_VK_SHIFT_B = 256;
static constexpr uint32_t R5_VK_SHIFT_B_STRIDE = 16;
static constexpr uint32_t R5_VK_RESOURCE_TEXTURE_BASE = 512;
static constexpr uint32_t R5_VK_RESOURCE_SAMPLER_BASE = R5_VK_RESOURCE_TEXTURE_BASE + R5_VK_RESOURCE_CLASS_STRIDE;
static constexpr uint32_t R5_VK_RESOURCE_UAV_BASE = R5_VK_RESOURCE_SAMPLER_BASE + R5_VK_RESOURCE_CLASS_STRIDE;
// Common 128-slot per-stage local-resource limit.
static constexpr uint32_t R5_VK_SHIFT_SPAN = R5_VK_RESOURCE_SLOT_COUNT;

constexpr uint32_t r5_vk_resource_class_base(R5_VK_ResourceClass resourceClass)
{
    return resourceClass == R5_VK_RESOURCE_TEXTURE ? R5_VK_RESOURCE_TEXTURE_BASE :
           resourceClass == R5_VK_RESOURCE_SAMPLER ? R5_VK_RESOURCE_SAMPLER_BASE :
                                                    R5_VK_RESOURCE_UAV_BASE;
}

constexpr uint32_t r5_vk_resource_binding_base(R5_VK_ResourceClass resourceClass, R5_VK_StageOrdinal stage)
{
    return r5_vk_resource_class_base(resourceClass) + uint32_t(stage) * R5_VK_RESOURCE_SLOT_COUNT;
}

constexpr uint32_t r5_vk_b_stage_ordinal(R5_VK_StageOrdinal stage)
{
    return stage == R5_VK_STAGE_VERTEX ? 0 :
           stage == R5_VK_STAGE_PIXEL ? 1 :
           stage == R5_VK_STAGE_GEOMETRY ? 2 :
           stage == R5_VK_STAGE_HULL ? 3 :
           stage == R5_VK_STAGE_DOMAIN ? 4 : 5;
}

constexpr uint32_t r5_vk_b_binding_base(R5_VK_StageOrdinal stage)
{
    return R5_VK_SHIFT_B + r5_vk_b_stage_ordinal(stage) * R5_VK_SHIFT_B_STRIDE;
}

inline bool r5_vk_stage_from_profile(const char* targetProfile, R5_VK_StageOrdinal& outStage)
{
    // Each index is only read once the byte before it is known non-NUL, so an
    // empty or one-character profile never reads past its terminator.
    if (!targetProfile || !targetProfile[0] || !targetProfile[1] || targetProfile[1] != 's' || targetProfile[2] != '_')
        return false;

    switch (targetProfile[0])
    {
    case 'p': outStage = R5_VK_STAGE_PIXEL; return true;
    case 'v': outStage = R5_VK_STAGE_VERTEX; return true;
    case 'g': outStage = R5_VK_STAGE_GEOMETRY; return true;
    case 'h': outStage = R5_VK_STAGE_HULL; return true;
    case 'd': outStage = R5_VK_STAGE_DOMAIN; return true;
    case 'c': outStage = R5_VK_STAGE_COMPUTE; return true;
    default: return false;
    }
}

// The documented values: 3 classes x 6 stages x 128 slots from 512, b windows
// of 16 from 256 with the vertex stage first.
static_assert(r5_vk_resource_binding_base(R5_VK_RESOURCE_TEXTURE, R5_VK_STAGE_PIXEL) == 512, "t window");
static_assert(r5_vk_resource_binding_base(R5_VK_RESOURCE_TEXTURE, R5_VK_STAGE_COMPUTE) == 512 + 5 * 128, "t window");
static_assert(r5_vk_resource_binding_base(R5_VK_RESOURCE_SAMPLER, R5_VK_STAGE_PIXEL) == 1280, "s window");
static_assert(r5_vk_resource_binding_base(R5_VK_RESOURCE_UAV, R5_VK_STAGE_PIXEL) == 2048, "u window");
static_assert(r5_vk_b_binding_base(R5_VK_STAGE_VERTEX) == 256, "b window");
static_assert(r5_vk_b_binding_base(R5_VK_STAGE_PIXEL) == 272, "b window");
static_assert(r5_vk_b_binding_base(R5_VK_STAGE_COMPUTE) == 336, "b window");
