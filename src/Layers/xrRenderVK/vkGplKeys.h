// vkGplKeys.h : identities of the four graphics-pipeline-library parts (VK_EXT_graphics_pipeline_library).
//
// A monolithic pipeline is keyed on everything (VK_PipelineKey). A library holds one of four parts of that state, so it is
// keyed on that part alone: two pipelines that differ only in blend share their vertex-input, pre-rasterization and
// fragment-shader libraries, and a new vertex declaration shares everything but the vertex-input one. The keys are narrow on
// purpose: a field a part does not read would split its libraries for nothing, a field it does read and the key lacks would
// hand one pipeline another's code.
//
// No Vulkan and no engine headers: the facts arrive as plain integers (handles as their 64-bit values, formats as their
// enum values), so the offline selftest compiles the same code the renderer runs. Every key is a padding-free POD compared by
// memcmp, built zero-filled, like VK_PipelineKey.

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

#include "vkHash.h"

// D3DFILL_WIREFRAME, the only fill mode that changes the baked polygon mode (vkPipeline.h r5_polygon_mode). vkPipeline.cpp
// asserts it against the D3D header.
constexpr uint32_t R5_GPL_FILL_WIREFRAME = 2;

enum : uint32_t
{
	R5_GPL_FS_STRIP_COLOR = 1u << 0, // colour outputs of the fragment stage are removed (no colour attachment)
	R5_GPL_FS_DROP = 1u << 1,        // depth-only scope, the fragment stage is omitted
	R5_GPL_FS_RATE = 1u << 2,        // the last pre-rasterization stage writes SV_ShadingRate
};

// Bit 0 of a blend signature (r5_blend_sig_a2c in vkPipeline.h).
constexpr uint32_t R5_GPL_BLEND_A2C = 1u;

// Everything the four keys derive from. Filled once per pipeline by the manager from the stamped VK_PipelineKey and the
// shader modules' reflected facts.
struct R5_GplFacts
{
	uint64_t vs_id = 0, hs_id = 0, ds_id = 0, gs_id = 0, ps_id = 0;
	uint64_t decl_uid = 0;
	uint64_t layout = 0;         // VkPipelineLayout handle value
	uint32_t blend_sig = 0;
	uint32_t fill_mode = 0;      // D3DFILLMODE
	uint32_t topology_class = 0;
	uint32_t patch_control_points = 0;
	uint32_t color_count = 0;
	uint32_t samples = 0;
	uint32_t color[4] = {};      // VkFormat values
	uint32_t depth = 0;          // VkFormat value
	//	HWVK.ModuleFragmentOutputMask of the pixel shader, ~0u when unknown; 0 when the stage is absent or dropped.
	uint32_t ps_out_mask = 0;
	bool fill_mode_non_solid = false; // the device can draw LINE polygons
	bool rate_writer = false;         // the last pre-rasterization stage writes SV_ShadingRate
	bool drop_fragment = false;       // zero colour attachments and a pixel shader without discard
	bool strip_color = false;         // zero colour attachments and a pixel shader that exports colour
};

// VERTEX_INPUT_INTERFACE: vertex input = f(VS reflected inputs, declaration elements); the topology class carries the
// input-assembly state (the topology itself is dynamic within the class).
struct VK_GplViKey
{
	uint64_t decl_uid;
	uint64_t vs_id;
	uint32_t topology_class;
	uint32_t reserved;
	VK_GplViKey() { std::memset(this, 0, sizeof(*this)); }
	bool operator==(const VK_GplViKey& o) const { return 0 == std::memcmp(this, &o, sizeof(*this)); }
};

// PRE_RASTERIZATION_SHADERS: the pre-raster stages, the layout and the baked rasterization state (the polygon mode as the
// device will use it, not the raw D3D enum).
struct VK_GplPreKey
{
	uint64_t vs_id, hs_id, ds_id, gs_id;
	uint64_t layout;
	uint32_t polygon_mode; // VkPolygonMode: 0 FILL, 1 LINE
	uint32_t patch_cp;     // 0 unless tessellated
	uint32_t rate_writer;
	uint32_t reserved;
	VK_GplPreKey() { std::memset(this, 0, sizeof(*this)); }
	bool operator==(const VK_GplPreKey& o) const { return 0 == std::memcmp(this, &o, sizeof(*this)); }
};

// FRAGMENT_SHADER: the pixel shader as patched against its producer. `producer_id` is the geometry, else domain, else vertex
// module, because the patch (register link, zero fill, pad) is a function of the producer's interface. A dropped stage has
// neither a pixel shader nor a producer.
struct VK_GplFsKey
{
	uint64_t producer_id, ps_id;
	uint64_t layout;
	uint32_t flags; // R5_GPL_FS_*
	uint32_t reserved;
	VK_GplFsKey() { std::memset(this, 0, sizeof(*this)); }
	bool operator==(const VK_GplFsKey& o) const { return 0 == std::memcmp(this, &o, sizeof(*this)); }
};

// FRAGMENT_OUTPUT_INTERFACE: attachment formats, the blend array (blend signature, with the write masks the pixel shader's
// outputs zero) and the sample count. Alpha-to-coverage only exists above one sample, so the bit is cleared at one.
struct VK_GplFoKey
{
	uint32_t color[4];
	uint32_t depth;
	uint32_t color_count;
	uint32_t samples;
	uint32_t blend_sig_eff;
	uint32_t ps_out_mask; // the pixel shader's colour outputs, limited to the attachments present
	uint32_t reserved;
	VK_GplFoKey() { std::memset(this, 0, sizeof(*this)); }
	bool operator==(const VK_GplFoKey& o) const { return 0 == std::memcmp(this, &o, sizeof(*this)); }
};

static_assert(std::has_unique_object_representations_v<VK_GplViKey>, "VK_GplViKey is memcmp-compared and byte-hashed");
static_assert(std::has_unique_object_representations_v<VK_GplPreKey>, "VK_GplPreKey is memcmp-compared and byte-hashed");
static_assert(std::has_unique_object_representations_v<VK_GplFsKey>, "VK_GplFsKey is memcmp-compared and byte-hashed");
static_assert(std::has_unique_object_representations_v<VK_GplFoKey>, "VK_GplFoKey is memcmp-compared and byte-hashed");

template <class K>
struct VK_GplKeyHash
{
	size_t operator()(const K& k) const noexcept { return size_t(vk_hash::Fnv1a64(&k, sizeof(K))); }
};

struct R5_GplKeys
{
	VK_GplViKey vi;
	VK_GplPreKey pre;
	VK_GplFsKey fs;
	VK_GplFoKey fo;
};

inline R5_GplKeys r5_gpl_keys(const R5_GplFacts& f)
{
	R5_GplKeys k;

	k.vi.decl_uid = f.decl_uid;
	k.vi.vs_id = f.vs_id;
	k.vi.topology_class = f.topology_class;

	k.pre.vs_id = f.vs_id;
	k.pre.hs_id = f.hs_id;
	k.pre.ds_id = f.ds_id;
	k.pre.gs_id = f.gs_id;
	k.pre.layout = f.layout;
	k.pre.polygon_mode = (f.fill_mode_non_solid && R5_GPL_FILL_WIREFRAME == f.fill_mode) ? 1u : 0u;
	k.pre.patch_cp = f.patch_control_points;
	k.pre.rate_writer = f.rate_writer ? 1u : 0u;

	k.fs.layout = f.layout;
	k.fs.flags = (f.rate_writer ? R5_GPL_FS_RATE : 0u);
	if (f.drop_fragment)
		k.fs.flags |= R5_GPL_FS_DROP;
	else
	{
		k.fs.producer_id = f.gs_id ? f.gs_id : (f.ds_id ? f.ds_id : f.vs_id);
		k.fs.ps_id = f.ps_id;
		if (f.strip_color)
			k.fs.flags |= R5_GPL_FS_STRIP_COLOR;
	}

	const uint32_t count = f.color_count < 4 ? f.color_count : 4;
	for (uint32_t i = 0; i < count; ++i)
		k.fo.color[i] = f.color[i];
	k.fo.depth = f.depth;
	k.fo.color_count = f.color_count;
	k.fo.samples = f.samples;
	k.fo.blend_sig_eff = (f.samples <= 1) ? (f.blend_sig & ~R5_GPL_BLEND_A2C) : f.blend_sig;
	k.fo.ps_out_mask = f.ps_out_mask & ((1u << count) - 1u);
	return k;
}
