// vkSamplerCache.cpp : VK_SamplerDesc to VkSampler cache.

#include "stdafx.h"
#include "vkSamplerCache.h"
#include "vkHW.h"
#include "vkLog.h"
#include "../xrRenderVK/vkDebugGate.h"
#include "../xrRender/xrRender_console.h"   // ps_r__tf_Anisotropic

VK_SamplerCache SamplerCacheVK;

VK_SamplerCache::VK_SamplerCache()
{
	// R4 applies the console default at device setup
	// (dxRenderDeviceRender.cpp SetupStates); the cache is the one place R5
	// can read it once at startup, because every VkSampler in the renderer is
	// created through here. Constant-initialized, so safe to read from this
	// constructor no matter the static-init order.
	int aniso = ps_r__tf_Anisotropic;
	clamp(aniso, 1, 16);
	m_maxAnisotropy = aniso;
	//	The console clamps r__tf_mipbias to +-3; the device clamp happens in
	//	GetOrCreate where the limit is known.
	m_mipLodBias = ps_r__tf_Mipbias;
}

bool VK_SamplerCache::SetMaxAnisotropy(u32 max_aniso)
{
	clamp(max_aniso, (u32)1, (u32)16);
	xrCriticalSectionGuard guard(m_guard);
	if (m_maxAnisotropy == max_aniso)
		return false;
	m_maxAnisotropy = max_aniso;
	m_generation.fetch_add(1, std::memory_order_release);
	return true;
}

bool VK_SamplerCache::SetMipLodBias(float bias)
{
	xrCriticalSectionGuard guard(m_guard);
	if (m_mipLodBias == bias)
		return false;
	m_mipLodBias = bias;
	m_generation.fetch_add(1, std::memory_order_release);
	return true;
}

u32 VK_SamplerCache::GetMaxAnisotropy() const
{
	xrCriticalSectionGuard guard(m_guard);
	return m_maxAnisotropy;
}

float VK_SamplerCache::GetMipLodBias() const
{
	xrCriticalSectionGuard guard(m_guard);
	return m_mipLodBias;
}

// D3D11_FILTER enum values (minimal subset we need)
enum
{
    D3D_FILTER_MIN_MAG_MIP_POINT = 0,
    D3D_FILTER_MIN_MAG_POINT_MIP_LINEAR = 0x1,
    D3D_FILTER_MIN_POINT_MAG_LINEAR_MIP_POINT = 0x4,
    D3D_FILTER_MIN_POINT_MAG_MIP_LINEAR = 0x5,
    D3D_FILTER_MIN_LINEAR_MAG_MIP_POINT = 0x10,
    D3D_FILTER_MIN_LINEAR_MAG_POINT_MIP_LINEAR = 0x11,
    D3D_FILTER_MIN_MAG_LINEAR_MIP_POINT = 0x14,
    D3D_FILTER_MIN_MAG_MIP_LINEAR = 0x15,
    D3D_FILTER_ANISOTROPIC = 0x55,
    D3D_FILTER_COMPARISON_MIN_MAG_MIP_POINT = 0x80,
    D3D_FILTER_COMPARISON_MIN_MAG_POINT_MIP_LINEAR = 0x81,
    D3D_FILTER_COMPARISON_MIN_POINT_MAG_LINEAR_MIP_POINT = 0x84,
    D3D_FILTER_COMPARISON_MIN_POINT_MAG_MIP_LINEAR = 0x85,
    D3D_FILTER_COMPARISON_MIN_LINEAR_MAG_MIP_POINT = 0x90,
    D3D_FILTER_COMPARISON_MIN_LINEAR_MAG_POINT_MIP_LINEAR = 0x91,
    D3D_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT = 0x94,
    D3D_FILTER_COMPARISON_MIN_MAG_MIP_LINEAR = 0x95,
    D3D_FILTER_COMPARISON_ANISOTROPIC = 0xd5,
};

// D3D_COMPARISON_* values come from vkCommonTypes.h (same D3D11 numbering the
// blender recorder writes into sampler state code).
static VkCompareOp r5_map_compare(u32 func)
{
    switch (func)
    {
    case D3D_COMPARISON_NEVER:         return VK_COMPARE_OP_NEVER;
    case D3D_COMPARISON_LESS:          return VK_COMPARE_OP_LESS;
    case D3D_COMPARISON_EQUAL:         return VK_COMPARE_OP_EQUAL;
    case D3D_COMPARISON_LESS_EQUAL:    return VK_COMPARE_OP_LESS_OR_EQUAL;
    case D3D_COMPARISON_GREATER:       return VK_COMPARE_OP_GREATER;
    case D3D_COMPARISON_NOT_EQUAL:     return VK_COMPARE_OP_NOT_EQUAL;
    case D3D_COMPARISON_GREATER_EQUAL: return VK_COMPARE_OP_GREATER_OR_EQUAL;
    case D3D_COMPARISON_ALWAYS:        return VK_COMPARE_OP_ALWAYS;
    default:                           return VK_COMPARE_OP_LESS_OR_EQUAL;
    }
}

// D3D11_TEXTURE_ADDRESS_MODE values
enum
{
    D3D_ADDRESS_WRAP = 1,
    D3D_ADDRESS_MIRROR = 2,
    D3D_ADDRESS_CLAMP = 3,
    D3D_ADDRESS_BORDER = 4,
    D3D_ADDRESS_MIRROR_ONCE = 5,
};

static void r5_map_filter(u32 filter, VkFilter& mag, VkFilter& min, VkSamplerMipmapMode& mip, BOOL& anisotropic)
{
    anisotropic = FALSE;
    switch (filter)
    {
    case D3D_FILTER_MIN_MAG_MIP_POINT:       mag = VK_FILTER_NEAREST; min = VK_FILTER_NEAREST; mip = VK_SAMPLER_MIPMAP_MODE_NEAREST; break;
    case D3D_FILTER_MIN_MAG_POINT_MIP_LINEAR: mag = VK_FILTER_NEAREST; min = VK_FILTER_NEAREST; mip = VK_SAMPLER_MIPMAP_MODE_LINEAR; break;
    case D3D_FILTER_MIN_POINT_MAG_LINEAR_MIP_POINT: mag = VK_FILTER_LINEAR; min = VK_FILTER_NEAREST; mip = VK_SAMPLER_MIPMAP_MODE_NEAREST; break;
    case D3D_FILTER_MIN_POINT_MAG_MIP_LINEAR: mag = VK_FILTER_LINEAR; min = VK_FILTER_NEAREST; mip = VK_SAMPLER_MIPMAP_MODE_LINEAR; break;
    case D3D_FILTER_MIN_LINEAR_MAG_MIP_POINT: mag = VK_FILTER_NEAREST; min = VK_FILTER_LINEAR; mip = VK_SAMPLER_MIPMAP_MODE_NEAREST; break;
    case D3D_FILTER_MIN_LINEAR_MAG_POINT_MIP_LINEAR: mag = VK_FILTER_NEAREST; min = VK_FILTER_LINEAR; mip = VK_SAMPLER_MIPMAP_MODE_LINEAR; break;
    case D3D_FILTER_MIN_MAG_LINEAR_MIP_POINT: mag = VK_FILTER_LINEAR; min = VK_FILTER_LINEAR; mip = VK_SAMPLER_MIPMAP_MODE_NEAREST; break;
    case D3D_FILTER_MIN_MAG_MIP_LINEAR:       mag = VK_FILTER_LINEAR; min = VK_FILTER_LINEAR; mip = VK_SAMPLER_MIPMAP_MODE_LINEAR; break;
    case D3D_FILTER_ANISOTROPIC:              anisotropic = TRUE; mag = VK_FILTER_LINEAR; min = VK_FILTER_LINEAR; mip = VK_SAMPLER_MIPMAP_MODE_LINEAR; break;
    case D3D_FILTER_COMPARISON_MIN_MAG_MIP_POINT:       mag = VK_FILTER_NEAREST; min = VK_FILTER_NEAREST; mip = VK_SAMPLER_MIPMAP_MODE_NEAREST; break;
    case D3D_FILTER_COMPARISON_MIN_MAG_POINT_MIP_LINEAR: mag = VK_FILTER_NEAREST; min = VK_FILTER_NEAREST; mip = VK_SAMPLER_MIPMAP_MODE_LINEAR; break;
    case D3D_FILTER_COMPARISON_MIN_POINT_MAG_LINEAR_MIP_POINT: mag = VK_FILTER_LINEAR; min = VK_FILTER_NEAREST; mip = VK_SAMPLER_MIPMAP_MODE_NEAREST; break;
    case D3D_FILTER_COMPARISON_MIN_POINT_MAG_MIP_LINEAR: mag = VK_FILTER_LINEAR; min = VK_FILTER_NEAREST; mip = VK_SAMPLER_MIPMAP_MODE_LINEAR; break;
    case D3D_FILTER_COMPARISON_MIN_LINEAR_MAG_MIP_POINT: mag = VK_FILTER_NEAREST; min = VK_FILTER_LINEAR; mip = VK_SAMPLER_MIPMAP_MODE_NEAREST; break;
    case D3D_FILTER_COMPARISON_MIN_LINEAR_MAG_POINT_MIP_LINEAR: mag = VK_FILTER_NEAREST; min = VK_FILTER_LINEAR; mip = VK_SAMPLER_MIPMAP_MODE_LINEAR; break;
    case D3D_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT: mag = VK_FILTER_LINEAR; min = VK_FILTER_LINEAR; mip = VK_SAMPLER_MIPMAP_MODE_NEAREST; break;
    case D3D_FILTER_COMPARISON_MIN_MAG_MIP_LINEAR:       mag = VK_FILTER_LINEAR; min = VK_FILTER_LINEAR; mip = VK_SAMPLER_MIPMAP_MODE_LINEAR; break;
    case D3D_FILTER_COMPARISON_ANISOTROPIC:              anisotropic = TRUE; mag = VK_FILTER_LINEAR; min = VK_FILTER_LINEAR; mip = VK_SAMPLER_MIPMAP_MODE_LINEAR; break;
    default: mag = VK_FILTER_LINEAR; min = VK_FILTER_LINEAR; mip = VK_SAMPLER_MIPMAP_MODE_LINEAR; break;
    }
}

static VkSamplerAddressMode r5_map_address(u32 mode)
{
    switch (mode)
    {
    case D3D_ADDRESS_WRAP:        return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    case D3D_ADDRESS_MIRROR:      return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case D3D_ADDRESS_CLAMP:       return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    case D3D_ADDRESS_BORDER:      return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    //	MIRROR_CLAMP_TO_EDGE needs the samplerMirrorClampToEdge feature
    //	(VUID-VkSamplerCreateInfo-addressModeU-01079); without it the closest
    //	legal mode is CLAMP_TO_EDGE.
    case D3D_ADDRESS_MIRROR_ONCE: return HWVK.has_mirror_clamp_to_edge ? VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE
                                                                       : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    default:                     return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    }
}

// D3DSAMP_BORDERCOLOR is a packed 0xAARRGGBB value (tss_def.cpp decode at
// UpdateDesc(D3D_SAMPLER_DESC&) case D3DSAMP_BORDERCOLOR). VkSamplerCreateInfo
// only takes an enum, not an arbitrary colour, without VK_EXT_custom_border_color
// (optional), so without it only the three built-ins below are expressible and
// any other value snaps to the nearest one:
// alpha below 0.5 -> TRANSPARENT_BLACK (so pure 0x00000000, the D3D border
// default, and every other alpha-0 border stay alpha 0), otherwise OPAQUE_WHITE
// when the luma is at least mid-grey and OPAQUE_BLACK below it. Every
// blender-authored D3DSAMP_BORDERCOLOR in the r3 corpus is pure opaque white or
// pure opaque black, which map exactly. The cache key holds the raw 0xAARRGGBB
// value, so two samplers differing only in border colour never share a
// VkSampler entry.
//
// With VK_EXT_custom_border_color (HWVK.has_custom_border_color, and the
// without-format variant because a sampler is not tied to one image format) a
// colour that is not one of the three exact built-ins is created as a custom
// border colour instead, up to HWVK.max_custom_border_color_samplers live
// samplers; past the limit it snaps as above.
static bool r5_border_is_builtin(u32 argb)
{
    return argb == 0x00000000u || argb == 0xFFFFFFFFu || argb == 0xFF000000u;
}

static VkBorderColor r5_map_border_color(u32 argb)
{
    const u32 a = argb >> 24;
    if (a < 128u)
        return VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    const u32 r = (argb >> 16) & 0xFFu, g = (argb >> 8) & 0xFFu, b = argb & 0xFFu;
    return (r * 299u + g * 587u + b * 114u >= 127500u) ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE
                                                       : VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
}

// ---------------------------------------------------------------------------
// Set 0 of every graphics pipeline layout: the canonical samplers that live in
// one persistent descriptor set, bound once per command buffer instead of
// being pushed with every draw. The one set every layout shares stays valid
// across layout changes; the per-draw push set is set 1, R5_SET_GRAPHICS_DRAW.
//
// WHICH SAMPLERS. Only a name that NO .s / Lua / C++ path can make diverge
// from one fixed state. That is exactly smp_nofilter and smp_rtlinear: CLAMP
// on all three axes already, so the only override the Lua wrappers expose
// (adopt_dx10sampler::_clamp, dx10ResourceManager_Scripting.cpp) is a no-op on
// them, and no C++ caller overrides the returned slot (table below). The other
// names that could be canonicalised (smp_material, smp_jitter, smp_linear2)
// are WRAP on at least one axis, so a modpack `.s` calling :clamp() on one of
// them DOES change the state DX11 samples with; they are pushed per draw from
// the draw's vkState like every other sampler, which keeps DX11 .s override
// parity exact without a per-state override mask and a cache of override sets.
// Cost: up to three extra sampler writes in the per-draw set of the shaders
// that use them, elided by the descriptor memo when unchanged.
//
// Provenance of the table, from a grep over src/Layers of every
// CBlender_Compile::r_dx10Sampler caller, every post-call override (i_Address,
// i_Filter, i_Filter_Min/Mip/Mag, i_BorderColor, i_dx10Address, i_dx10Filter*,
// i_dx10FilterAnizo, i_dx10BorderColor), the Lua wrappers (adopt_sampler,
// adopt_dx10sampler) and every R5 set_SAMP / r5_set_sampler /
// r5_pp_prog_samplers / r5_prog_smp_material site in xrRenderPC_R5:
//
//   name          blender default (Blender_Recorder_R3.cpp)   override of the returned slot   R5-programmed state (r5_rendertarget.cpp, r5_output_grade.cpp)   verdict
//   smp_nofilter  CLAMP x3, POINT/NONE/POINT                  none (every caller drops it)    POINT/NONE, CLAMP U,V, W left at CLAMP default = same         Set 0, binding 0
//   smp_rtlinear  CLAMP x3, LINEAR/NONE/LINEAR                none                            LINEAR/NONE, CLAMP U,V, W left at CLAMP = same                Set 0, binding 1
//   smp_material  CLAMP U,V WRAP W, LINEAR/NONE/LINEAR        none                            r5_prog_smp_material: identical                               pushed (:clamp() would diverge)
//   smp_jitter    WRAP x3, POINT/NONE/POINT                   none                            POINT/NONE, WRAP U,V, W left at CLAMP: W is unobservable      pushed (:clamp() would diverge)
//                                                                                              (every jitter image is TexturesVK.Create2D, r5_rendertarget.cpp)
//   smp_linear2   WRAP x3, LINEAR x3                          none (Blender_tree.cpp only)    not programmed by R5 at all                                   pushed (:clamp() would diverge)
//   smp_smap      CLAMP x3, LINEAR/NONE/LINEAR, LESS_EQUAL    none                            sun accum: BORDER + white border colour when border_smap      Set 0 (R5 mutates it)
//   smp_linear    WRAP x3, LINEAR x3                          none                            R5 leaves W at CLAMP, blender sets WRAP: two live definitions Set 0 (3D use unproven)
//   smp_point     WRAP x3, POINT x3                           none                            R5 bank: POINT/NONE/CLAMP: two live definitions               Set 0
//   smp_base      WRAP x3, anisotropic                        Blender_Particle/Screen_SET/uber_deffer CLAMP, i_dx10FilterAnizo   -                       Set 0 (mutated, anisotropic)
//
// Not provable from this tree: Lua-scripted .s blenders shipped by a modpack
// (adopt_dx10sampler::_clamp is the only override they get, and only for a name
// they route through r_dx10Sampler). For the two names kept here _clamp is a
// no-op by construction. The -dxdebug audit in vkDraw.cpp
// (r5_audit_canon_samplers) still compares each canonical sampler a shader
// declares with the state the draw's blender/R5 pass actually programmed, so a
// divergence from a future caller is reported by shader name instead of being
// silently replaced.
//
// R__TF_MIPBIAS. A bias of 0 is NOT identical on these samplers even though no
// mip level selection happens at maxLod 0 / point-none: D3DTEXF_NONE maps to
// MIPMAP_MODE_NEAREST with maxLod FLT_MAX (the R4 mapping, tss_def.cpp), so a
// multi-mip image read through one of these still selects a level from the
// LOD, and the console bias moves it (R4 applies the bias to every sampler).
// Rebuilding the layout + Invalidate pipelines on a bias change is not safe
// mid-recording: Invalidate needs an idle device and pipelines whose layout
// names the old samplers are in the open command buffer. So the layout carries
// NO immutable samplers - it is the same VkDescriptorSetLayout for the life of
// the device, which keeps every pipeline layout valid - and the sampler
// descriptors live in a SET that is allocated anew whenever
// SamplerCacheVK.Generation() moves, written once before it is ever bound, and
// retired against the timeline like a superseded sampler.
// ---------------------------------------------------------------------------
namespace
{
struct R5_CanonEntry
{
    const char* name;
    u32 filter, addressU, addressV, addressW;
};

const R5_CanonEntry k_canon_samplers[R5_CANON_SAMPLER_COUNT] = {
    {"smp_nofilter", D3D_FILTER_MIN_MAG_MIP_POINT,        D3D_ADDRESS_CLAMP, D3D_ADDRESS_CLAMP, D3D_ADDRESS_CLAMP},
    {"smp_rtlinear", D3D_FILTER_MIN_MAG_LINEAR_MIP_POINT, D3D_ADDRESS_CLAMP, D3D_ADDRESS_CLAMP, D3D_ADDRESS_CLAMP},
};

//	Sets per pool. One is live, the rest are retired sets waiting for the GPU;
//	console changes are rare, so a second pool is a fault path, not a tuning knob.
enum { R5_CANON_POOL_SETS = 8 };
}

const char* r5_canon_sampler_name(u32 binding)
{
    return binding < R5_CANON_SAMPLER_COUNT ? k_canon_samplers[binding].name : nullptr;
}

int r5_canon_sampler_binding(const char* name)
{
    if (!name)
        return -1;
    for (u32 i = 0; i < R5_CANON_SAMPLER_COUNT; ++i)
        if (0 == strcmp(name, k_canon_samplers[i].name))
            return int(i);
    return -1;
}

VK_SamplerDesc r5_canon_sampler_desc(u32 binding)
{
    VK_SamplerDesc d;
    const R5_CanonEntry& e = k_canon_samplers[binding < R5_CANON_SAMPLER_COUNT ? binding : 0];
    d.filter = e.filter;
    d.addressU = e.addressU;
    d.addressV = e.addressV;
    d.addressW = e.addressW;
    return d;
}

VkDescriptorSetLayout VK_SamplerCache::CanonLayout()
{
    xrCriticalSectionGuard guard(m_canon_guard);
    if (VK_NULL_HANDLE != m_canon_layout)
        return m_canon_layout;

    VkDescriptorSetLayoutBinding bindings[R5_CANON_SAMPLER_COUNT]{};
    for (u32 i = 0; i < R5_CANON_SAMPLER_COUNT; ++i)
    {
        bindings[i].binding = i;
        bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
        bindings[i].descriptorCount = 1;
        //	Every graphics stage: a module's remapped sampler may sit in any of
        //	them, and a layout may name more stages than a shader uses.
        bindings[i].stageFlags = VK_SHADER_STAGE_ALL_GRAPHICS;
    }
    VkDescriptorSetLayoutCreateInfo ci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    ci.bindingCount = R5_CANON_SAMPLER_COUNT;
    ci.pBindings = bindings;
    VkDescriptorSetLayout layout = VK_NULL_HANDLE;
    if (VK_SUCCESS != vkCreateDescriptorSetLayout(HWVK.device, &ci, nullptr, &layout))
    {
        r5_note_hard_failure("VK canon set: vkCreateDescriptorSetLayout");
        static volatile LONG s_reported = 0;
        if (0 == ::InterlockedExchange(&s_reported, 1))
            RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
                "VK canon set: vkCreateDescriptorSetLayout failed - graphics pipelines cannot be built");
        return VK_NULL_HANDLE;
    }
    m_canon_layout = layout;
    return layout;
}

void VK_SamplerCache::ReapCanonLocked(BOOL force)
{
    if (m_canon_retired.empty())
        return;
    u64 completed = 0;
    if (!force)
        vkGetSemaphoreCounterValue(HWVK.device, FrameLoopVK.timeline, &completed);
    for (u32 i = 0; i < m_canon_retired.size();)
    {
        const RetiredSet& r = m_canon_retired[i];
        if (force || r.epoch != FrameLoopVK.timeline_epoch.load(std::memory_order_acquire) || r.timeline_value <= completed)
        {
            vkFreeDescriptorSets(HWVK.device, r.pool, 1, &r.set);
            m_canon_retired[i] = m_canon_retired.back();
            m_canon_retired.pop_back();
        }
        else
            ++i;
    }
}

void VK_SamplerCache::RetireCurrentCanonLocked()
{
    if (VK_NULL_HANDLE == m_canon_set)
        return;
    //	An open frame may already have bound the set: it is freed once the
    //	timeline passes that frame (same contract as RetireSuperseded).
    RetiredSet r;
    r.set = m_canon_set;
    r.pool = m_canon_set_pool;
    r.timeline_value = FrameLoopVK.timeline_next + 1;
    r.epoch = FrameLoopVK.timeline_epoch.load(std::memory_order_acquire);
    m_canon_retired.push_back(r);
    m_canon_set = VK_NULL_HANDLE;
    m_canon_set_pool = VK_NULL_HANDLE;
}

void VK_SamplerCache::SyncCanonSlow(u32 generation)
{
    const VkDescriptorSetLayout layout = CanonLayout();
    if (VK_NULL_HANDLE == layout)
        return;

    //	Resolved before the guard: GetOrCreate takes m_guard, and Destroy takes
    //	the two in sequence, never nested. `generation` was read by the caller
    //	before this, so a console change landing mid-resolve leaves this set one
    //	generation behind and the next draw rebuilds it - the vkState::Create rule.
    VkSampler samplers[R5_CANON_SAMPLER_COUNT];
    for (u32 i = 0; i < R5_CANON_SAMPLER_COUNT; ++i)
    {
        samplers[i] = GetOrCreate(r5_canon_sampler_desc(i));
        if (VK_NULL_HANDLE == samplers[i])
        {
            //	GetOrCreate already logged. The set still current predates this
            //	generation: retire it so the draw path skips draws and the next
            //	bind retries, instead of binding stale samplers. Taken after
            //	GetOrCreate returned, so m_guard and m_canon_guard never nest.
            xrCriticalSectionGuard fail_guard(m_canon_guard);
            RetireCurrentCanonLocked();
            return;
        }
    }

    xrCriticalSectionGuard guard(m_canon_guard);
    ReapCanonLocked(FALSE);

    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &layout;
    VkDescriptorSet set = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    for (u32 i = u32(m_canon_pools.size()); i-- > 0 && VK_NULL_HANDLE == set;)
    {
        ai.descriptorPool = m_canon_pools[i];
        if (VK_SUCCESS == vkAllocateDescriptorSets(HWVK.device, &ai, &set))
            pool = m_canon_pools[i];
        else
            set = VK_NULL_HANDLE;
    }
    if (VK_NULL_HANDLE == set)
    {
        VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_SAMPLER, R5_CANON_POOL_SETS * R5_CANON_SAMPLER_COUNT};
        VkDescriptorPoolCreateInfo pci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        pci.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
        pci.maxSets = R5_CANON_POOL_SETS;
        pci.poolSizeCount = 1;
        pci.pPoolSizes = &size;
        VkDescriptorPool fresh = VK_NULL_HANDLE;
        ai.descriptorPool = VK_NULL_HANDLE;
        if (VK_SUCCESS == vkCreateDescriptorPool(HWVK.device, &pci, nullptr, &fresh))
        {
            m_canon_pools.push_back(fresh);
            ai.descriptorPool = fresh;
            if (VK_SUCCESS == vkAllocateDescriptorSets(HWVK.device, &ai, &set))
                pool = fresh;
            else
                set = VK_NULL_HANDLE;
        }
        if (VK_NULL_HANDLE == set)
        {
            static volatile LONG s_reported = 0;
            r5_note_hard_failure("VK canon set: descriptor set allocation");
            if (::InterlockedIncrement(&s_reported) <= 4)
                RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
                    "VK canon set: could not allocate the sampler descriptor set - draws are skipped until it can");
            //	The set still current predates this generation: retire it and leave
            //	none, so the next bind retries instead of using stale samplers.
            RetireCurrentCanonLocked();
            return;
        }
    }

    VkDescriptorImageInfo infos[R5_CANON_SAMPLER_COUNT]{};
    VkWriteDescriptorSet writes[R5_CANON_SAMPLER_COUNT]{};
    for (u32 i = 0; i < R5_CANON_SAMPLER_COUNT; ++i)
    {
        infos[i].sampler = samplers[i];
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = set;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
        writes[i].pImageInfo = &infos[i];
    }
    //	Written before the set is ever bound, and never again: a set a command
    //	buffer may already hold is never updated.
    vkUpdateDescriptorSets(HWVK.device, R5_CANON_SAMPLER_COUNT, writes, 0, nullptr);

    RetireCurrentCanonLocked();
    m_canon_set = set;
    m_canon_set_pool = pool;
    m_canon_generation = generation;
}

void VK_SamplerCache::DestroyCanon()
{
    xrCriticalSectionGuard guard(m_canon_guard);
    //	The device is idle (callers idle it first). Destroying a pool frees every
    //	set allocated from it, current and retired alike.
    for (VkDescriptorPool p : m_canon_pools)
        vkDestroyDescriptorPool(HWVK.device, p, nullptr);
    m_canon_pools.clear();
    m_canon_retired.clear();
    m_canon_set = VK_NULL_HANDLE;
    m_canon_set_pool = VK_NULL_HANDLE;
    m_canon_generation = ~0u;
    if (VK_NULL_HANDLE != m_canon_layout)
    {
        vkDestroyDescriptorSetLayout(HWVK.device, m_canon_layout, nullptr);
        m_canon_layout = VK_NULL_HANDLE;
    }
}

VkSampler VK_SamplerCache::GetOrCreate(const VK_SamplerDesc& desc)
{
    xrCriticalSectionGuard guard(m_guard);
    VkFilter magFilter, minFilter;
    VkSamplerMipmapMode mipMode;
    BOOL anisotropic;
    r5_map_filter(desc.filter, magFilter, minFilter, mipMode, anisotropic);

    // Effective anisotropy, R4 policy (dx10StateUtils::ValidateState): the
    // console value applies only to samplers whose filter is anisotropic;
    // every other filter samples at 1x. Clamped to the device limit, because
    // requesting more than maxSamplerAnisotropy is invalid. Folded into a key
    // copy BEFORE the lookup so the cache key carries the value: an entry
    // built with an older value can never satisfy a newer lookup, and a
    // lookup after a console change always builds a fresh sampler.
    VK_SamplerDesc key = desc;
    key.maxAnisotropy = 1;
    if (anisotropic && m_maxAnisotropy > 1)
    {
        u32 aniso = m_maxAnisotropy;
        const float devMax = HWVK.physical_device_props.limits.maxSamplerAnisotropy;
        if (devMax >= 1.0f)
        {
            if (float(aniso) > devMax)
                aniso = u32(devMax);
        }
        else
        {
            aniso = 1;   // device claims no anisotropy; do not request any
        }
        if (aniso > 1)
            key.maxAnisotropy = aniso;
    }

    // Mip bias, R4 semantics (dx10SamplerStateCache::SetMipLODBias): the
    // console value overwrites every sampler's bias with the sign unchanged -
    // D3D11 and Vulkan both ADD the bias to the computed LOD, so a positive
    // value selects blurrier mips and a negative one sharper ones in both
    // APIs, and no sign flip belongs here. maxSamplerLodBias is an absolute
    // limit, so the clamp is symmetric. Folded into the key copy before the
    // lookup, like anisotropy, so a console change can never hit a sampler
    // built with an older bias.
    key.mipLodBias = m_mipLodBias;
    const float biasMax = HWVK.physical_device_props.limits.maxSamplerLodBias;
    if (biasMax >= 2.0f)
        clamp(key.mipLodBias, -biasMax, biasMax);

    //	Float fields normalised so field-wise equality is a total order on what
    //	the sampler can observe: NaN has no equal (it would build a new sampler
    //	on every lookup) and -0.0f must match +0.0f. `+ 0.0f` turns -0.0f into
    //	+0.0f.
    key.mipLodBias = (key.mipLodBias == key.mipLodBias) ? key.mipLodBias + 0.0f : 0.0f;
    key.minLod = (key.minLod == key.minLod) ? key.minLod + 0.0f : 0.0f;
    key.maxLod = (key.maxLod == key.maxLod) ? key.maxLod + 0.0f : 3.402823466e+38F;

    //	D3D11 only honours the comparison function on a comparison filter
    //	(filter bit 0x80), and only honours the border colour when an axis uses
    //	BORDER. Dropping the unobservable values keeps equivalent states on one
    //	VkSampler instead of one per spelling.
    const bool compare = (key.filter & 0x80u) != 0 && key.comparisonFunc != 0;
    if (!compare)
        key.comparisonFunc = 0;
    if (key.addressU != D3D_ADDRESS_BORDER && key.addressV != D3D_ADDRESS_BORDER &&
        key.addressW != D3D_ADDRESS_BORDER)
        key.borderColor = VK_SamplerDesc().borderColor;

    for (const Entry& e : m_cache)
    {
        if (e.desc == key)
            return e.sampler;
    }

    VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = magFilter;
    sci.minFilter = minFilter;
    sci.mipmapMode = mipMode;
    sci.addressModeU = r5_map_address(key.addressU);
    sci.addressModeV = r5_map_address(key.addressV);
    sci.addressModeW = r5_map_address(key.addressW);
    sci.mipLodBias = key.mipLodBias;
    sci.anisotropyEnable = (anisotropic && key.maxAnisotropy > 1) ? VK_TRUE : VK_FALSE;
    sci.maxAnisotropy = float(key.maxAnisotropy);
    sci.compareEnable = compare ? VK_TRUE : VK_FALSE;
    sci.compareOp = compare ? r5_map_compare(key.comparisonFunc) : VK_COMPARE_OP_NEVER;
    sci.minLod = key.minLod;
    sci.maxLod = key.maxLod;
    sci.borderColor = r5_map_border_color(key.borderColor);
    sci.unnormalizedCoordinates = VK_FALSE;

    VkSamplerCustomBorderColorCreateInfoEXT custom{VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT};
    const bool border_used = key.addressU == D3D_ADDRESS_BORDER || key.addressV == D3D_ADDRESS_BORDER ||
                             key.addressW == D3D_ADDRESS_BORDER;
    if (border_used && !r5_border_is_builtin(key.borderColor) && HWVK.has_custom_border_color &&
        HWVK.has_custom_border_color_without_format)
    {
        u32 live_custom = 0;
        for (const Entry& e : m_cache)
            if (e.sampler && !r5_border_is_builtin(e.desc.borderColor) &&
                (e.desc.addressU == D3D_ADDRESS_BORDER || e.desc.addressV == D3D_ADDRESS_BORDER ||
                 e.desc.addressW == D3D_ADDRESS_BORDER))
                ++live_custom;
        //	Retired samplers still count against the device limit until they
        //	are destroyed.
        live_custom += u32(m_retired.size());
        if (live_custom < HWVK.max_custom_border_color_samplers)
        {
            custom.customBorderColor.float32[0] = float((key.borderColor >> 16) & 0xFFu) / 255.0f;
            custom.customBorderColor.float32[1] = float((key.borderColor >> 8) & 0xFFu) / 255.0f;
            custom.customBorderColor.float32[2] = float(key.borderColor & 0xFFu) / 255.0f;
            custom.customBorderColor.float32[3] = float(key.borderColor >> 24) / 255.0f;
            custom.format = VK_FORMAT_UNDEFINED; // legal: customBorderColorWithoutFormat
            sci.borderColor = VK_BORDER_COLOR_FLOAT_CUSTOM_EXT;
            sci.pNext = &custom;
        }
    }

    VkSampler sampler = VK_NULL_HANDLE;
    if (vkCreateSampler(HWVK.device, &sci, nullptr, &sampler) != VK_SUCCESS)
    {
        RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK: vkCreateSampler failed");
        return VK_NULL_HANDLE;
    }

    if (RenderDebug::MarkersEnabled())
    {
        //	The key is the sampler's whole identity, so the name is the key:
        //	a capture's sampler list reads as the D3D state it came from.
        string128 sampler_name;
        xr_sprintf(sampler_name, sizeof(sampler_name), "sampler filter 0x%02X addr %u/%u/%u aniso %u%s",
            key.filter, u32(key.addressU), u32(key.addressV), u32(key.addressW), u32(key.maxAnisotropy),
            compare ? " cmp" : "");
        HWVK.SetObjectName(VK_OBJECT_TYPE_SAMPLER, (u64)sampler, sampler_name);
    }

    Entry entry;
    entry.desc = key;
    entry.sampler = sampler;
    m_cache.push_back(entry);
    return sampler;
}

bool VK_SamplerCache::Find(VkSampler sampler, VK_SamplerDesc& out) const
{
    xrCriticalSectionGuard guard(m_guard);
    for (const Entry& e : m_cache)
    {
        if (e.sampler == sampler)
        {
            out = e.desc;
            return true;
        }
    }
    return false;
}

u32 VK_SamplerCache::LiveCount() const
{
    xrCriticalSectionGuard guard(m_guard);
    return u32(m_cache.size());
}

void VK_SamplerCache::RetireSuperseded(const VkSampler* samplers, u32 count)
{
    if (!count)
        return;
    xrCriticalSectionGuard guard(m_guard);
    // timeline_next + 1: the value the CURRENTLY open frame's submit signals.
    // A state swept mid-frame may already have pushed the old handle into that
    // frame's command buffer, so the last submitted value would free it early.
    const u64 value = FrameLoopVK.timeline_next + 1;
    for (u32 i = 0; i < count; ++i)
    {
        for (u32 j = 0; j < m_cache.size(); ++j)
        {
            if (m_cache[j].sampler != samplers[i])
                continue;
            Retired r;
            r.sampler = m_cache[j].sampler;
            r.timeline_value = value;
            r.epoch = FrameLoopVK.timeline_epoch.load(std::memory_order_acquire);
            m_retired.push_back(r);
            m_cache[j] = m_cache.back();
            m_cache.pop_back();
            break;
        }
    }
    m_retired_count.store(u32(m_retired.size()), std::memory_order_relaxed);
}

void VK_SamplerCache::CollectGarbage(BOOL force)
{
    if (force)
    {
        //	Taken on its own, never nested with m_guard below (SyncCanonSlow and
        //	Destroy take the two in sequence too).
        xrCriticalSectionGuard canon_guard(m_canon_guard);
        ReapCanonLocked(TRUE);
    }
    if (!force && !HasRetired())
        return;
    xrCriticalSectionGuard guard(m_guard);
    u64 completed = 0;
    if (!force)
        vkGetSemaphoreCounterValue(HWVK.device, FrameLoopVK.timeline, &completed);
    for (u32 i = 0; i < m_retired.size();)
    {
        if (force || m_retired[i].epoch != FrameLoopVK.timeline_epoch.load(std::memory_order_acquire) || m_retired[i].timeline_value <= completed)
        {
            vkDestroySampler(HWVK.device, m_retired[i].sampler, nullptr);
            m_retired[i] = m_retired.back();
            m_retired.pop_back();
        }
        else
            ++i;
    }
    m_retired_count.store(u32(m_retired.size()), std::memory_order_relaxed);
}

void VK_SamplerCache::Destroy()
{
    //	The canonical set's pool and layout reference the samplers below and the device: they
    //	go first.
    DestroyCanon();
    xrCriticalSectionGuard guard(m_guard);
    for (Entry& e : m_cache)
        if (e.sampler)
            vkDestroySampler(HWVK.device, e.sampler, nullptr);
    m_cache.clear();
    // The device is going away (callers idle it first), so nothing is in flight.
    for (Retired& r : m_retired)
        vkDestroySampler(HWVK.device, r.sampler, nullptr);
    m_retired.clear();
    m_retired_count.store(0, std::memory_order_relaxed);
}
