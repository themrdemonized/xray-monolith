// vkSamplerCache.h : Vulkan sampler state cache.
// Uses VK-native types only (no D3D dependency).

#pragma once

#include <atomic>
#include <vulkan/vulkan.h>

// Simple sampler description struct (mirrors D3D11_SAMPLER_DESC semantics)
struct VK_SamplerDesc
{
    u32 filter = 0x15;     // D3D_FILTER_MIN_MAG_MIP_LINEAR - R4 parity (dx10State::InitSamplers)
    u32 addressU = 3;      // D3D11_TEXTURE_ADDRESS_CLAMP
    u32 addressV = 3;
    u32 addressW = 3;
    float mipLodBias = 0.0f;
    u32 maxAnisotropy = 1;
    u32 comparisonFunc = 0; // 0 = never (disabled)
    float minLod = 0;
    float maxLod = 3.402823466e+38F; // FLT_MAX
    // D3DSAMP_BORDERCOLOR, packed 0xAARRGGBB (tss_def.cpp UpdateDesc(D3D_SAMPLER_DESC&)
    // decodes the same packing into BorderColor[0..3]). Default 0xFFFFFFFF
    // (opaque white) is the D3D11 default (dx10StateUtils::ResetDescription
    // sets BorderColor to 1,1,1,1), so a BORDER address mode with no explicit
    // colour samples the same border on both backends. Part of the cache key
    // like every other field here, except that GetOrCreate resets it to the
    // default when no axis uses BORDER (the value is unobservable then).
    u32 borderColor = 0xFFFFFFFF;

    // Field-wise, not memcmp: the struct has padding-free u32/float members
    // today, but memcmp on floats distinguishes -0.0f from 0.0f and never
    // matches a NaN bit pattern against a differently-encoded NaN.
    // GetOrCreate sanitises the three float fields before it compares.
    bool operator==(const VK_SamplerDesc& o) const
    {
        return filter == o.filter && addressU == o.addressU && addressV == o.addressV &&
               addressW == o.addressW && mipLodBias == o.mipLodBias &&
               maxAnisotropy == o.maxAnisotropy && comparisonFunc == o.comparisonFunc &&
               minLod == o.minLod && maxLod == o.maxLod && borderColor == o.borderColor;
    }
};

// Set 0: the canonical samplers the first descriptor set
// of every graphics pipeline layout carries, bound once per command buffer. A
// shader's `smp_*` variable whose name is in the table keeps (set 0, binding N)
// with N its table index, and every other resource of a graphics module moves
// to set 1, the per-draw push set (VK_ConstantTable::RemapGraphicsSets, run at
// module creation); the canonical samplers are left out of the pushed set.
// The provenance of the table is the comment above it in vkSamplerCache.cpp.
static constexpr u32 R5_CANON_SAMPLER_COUNT = 2;
// Name of the sampler at a canonical binding, or nullptr past the table.
const char* r5_canon_sampler_name(u32 binding);
// Canonical binding of a sampler name, or -1 when the name is pushed per draw.
int r5_canon_sampler_binding(const char* name);
// The state a canonical binding must reproduce. mipLodBias is left at 0: the
// cache folds the console value in when it builds the sampler.
VK_SamplerDesc r5_canon_sampler_desc(u32 binding);

class VK_SamplerCache
{
public:
    VK_SamplerCache();

    // Thread-safe: states are created from loader threads while the render
    // thread sweeps them after a console change.
    VkSampler GetOrCreate(const VK_SamplerDesc& desc);
    // Reverse lookup: the desc a live sampler was created from, for the
    // env-cube state dump (r5_rendertarget.cpp). False when the handle is
    // not from this cache (e.g. the fallback sampler).
    bool Find(VkSampler sampler, VK_SamplerDesc& out) const;

    // Console r__tf_aniso, R4 parity (dx10SamplerStateCache::SetMaxAnisotropy):
    // the value reaches every sampler whose filter is anisotropic; point and
    // linear filters stay at 1x. The value is folded into the lookup key, so
    // a change can never return a sampler built with an older value. A change
    // bumps Generation(); the draw path then re-resolves every live vkState
    // (VK_RefreshStateSamplers) and retires the superseded samplers, so the new
    // value reaches active states without a restart. True when the value
    // actually changed.
    bool SetMaxAnisotropy(u32 max_aniso);

    // Console r__tf_mipbias, same contract as SetMaxAnisotropy: R4 parity
    // (dx10SamplerStateCache::SetMipLODBias) - the value overwrites every
    // sampler's bias with the sign unchanged, folded into the lookup key so
    // a change can never return a sampler built with an older bias, and
    // clamped to the device's maxSamplerLodBias in GetOrCreate. Same
    // Generation() bump as SetMaxAnisotropy. True when the value actually
    // changed.
    bool SetMipLodBias(float bias);

    // Bumped by every effective SetMaxAnisotropy/SetMipLodBias. The draw path
    // compares it with the generation it last swept states for.
    u32 Generation() const { return m_generation.load(std::memory_order_acquire); }

    // Samplers that no live state references any more, after a sweep. Removed
    // from the lookup immediately and destroyed once the GPU timeline passes
    // the frame that may still have recorded them (timeline_next + 1, the same
    // contract as VK_TextureRegistry::Release). Handles not owned by this cache
    // are ignored.
    void RetireSuperseded(const VkSampler* samplers, u32 count);

    // True while retired samplers await GPU completion.
    bool HasRetired() const { return m_retired_count.load(std::memory_order_relaxed) != 0; }

    // Destroys retired samplers the GPU is done with; `force` (device idle or
    // teardown) destroys them all. Cheap no-op when nothing is retired.
    void CollectGarbage(BOOL force = FALSE);

    // Live (non-retired) VkSampler count, for diagnostics.
    u32 LiveCount() const;

    // The one layout of Set 0: R5_CANON_SAMPLER_COUNT plain SAMPLER bindings, all
    // graphics stages, no immutable samplers (so it never changes for the life
    // of the device and every pipeline layout built from it stays valid across a
    // console bias change - see the note above the table). Created on first use
    // from any thread; VK_NULL_HANDLE if the device refused it.
    VkDescriptorSetLayout CanonLayout();

    // The set holding the canonical samplers for the current Generation(), or
    // VK_NULL_HANDLE while none could be made. Render thread only. A new handle
    // follows every effective SetMaxAnisotropy/SetMipLodBias, so a command
    // buffer's cached binding compares by handle.
    VkDescriptorSet CanonSet() const { return m_canon_set; }

    // Rebuilds the set when `generation` (SamplerCacheVK.Generation(), read by
    // the caller before this) moved, or none exists yet. Render thread only;
    // one compare when nothing changed.
    void SyncCanon(u32 generation)
    {
        if (generation != m_canon_generation || VK_NULL_HANDLE == m_canon_set)
            SyncCanonSlow(generation);
    }

    // The values GetOrCreate folds into EVERY sampler it builds, as the cache
    // currently holds them (post the setters' own change filter, pre the
    // per-device clamp GetOrCreate applies). Lets a diagnostic state the
    // anisotropy and mip bias the next created sampler actually carries, rather
    // than re-reading ps_r__tf_Anisotropic/ps_r__tf_Mipbias and inferring that the
    // cache agrees. R4's dx10SamplerStateCache exposes the identical pair.
    //	Under m_guard, like the setters that write them.
    u32 GetMaxAnisotropy() const;
    float GetMipLodBias() const;

    void Destroy();

private:
    void SyncCanonSlow(u32 generation);
    void ReapCanonLocked(BOOL force);
    void RetireCurrentCanonLocked();
    void DestroyCanon();

    // Startup values come from ps_r__tf_Anisotropic / ps_r__tf_Mipbias;
    // runtime changes via the setters. Applied in GetOrCreate, clamped to
    // the device limits.
    u32 m_maxAnisotropy = 1;
    float m_mipLodBias = 0.0f;
    std::atomic<u32> m_generation{0};
    struct Entry
    {
        VK_SamplerDesc desc;
        VkSampler sampler = VK_NULL_HANDLE;
    };
    struct Retired
    {
        VkSampler sampler = VK_NULL_HANDLE;
        u64 timeline_value = 0;
        // FrameLoopVK.timeline_epoch the value belongs to. A swapchain reset
        // replaces the timeline semaphore, so a value from an older epoch is
        // not comparable with the new timeline: such an entry is destroyed
        // (the reset idles the device first), never waited on forever.
        u64 epoch = 0;
    };
    // Guards every member below plus the two settings above.
    mutable xrCriticalSection m_guard;
    xr_vector<Entry> m_cache;
    xr_vector<Retired> m_retired;
    std::atomic<u32> m_retired_count{0};

    // Canonical set. m_canon_guard covers the layout and the pools; the set, its
    // generation and the retire list are render-thread state like the sweep that
    // drives them, but Destroy runs on the same thread and takes the guard anyway.
    struct RetiredSet
    {
        VkDescriptorSet set = VK_NULL_HANDLE;
        VkDescriptorPool pool = VK_NULL_HANDLE;
        u64 timeline_value = 0;
        u64 epoch = 0; // see Retired::epoch
    };
    mutable xrCriticalSection m_canon_guard;
    VkDescriptorSetLayout m_canon_layout = VK_NULL_HANDLE;
    xr_vector<VkDescriptorPool> m_canon_pools;
    VkDescriptorSet m_canon_set = VK_NULL_HANDLE;
    VkDescriptorPool m_canon_set_pool = VK_NULL_HANDLE;
    u32 m_canon_generation = ~0u;
    xr_vector<RetiredSet> m_canon_retired;
};

// Re-resolves the samplers of every live vkState whose samplers predate
// `generation` (SamplerCacheVK.Generation()) and retires the ones nothing
// references afterwards. Defined in vkState.cpp, which owns the state registry.
// Render thread only: it rewrites vkState::samplers in place.
void VK_RefreshStateSamplers(u32 generation);

extern VK_SamplerCache SamplerCacheVK;
