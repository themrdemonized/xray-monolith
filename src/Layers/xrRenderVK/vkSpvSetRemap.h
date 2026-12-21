// vkSpvSetRemap.h : the graphics descriptor-set numbering and the SPIR-V word pass that applies it.
//
// Pure word functions with no engine, Vulkan or xrCore dependency: the engine (VK_ConstantTable::RemapGraphicsSets)
// and the offline shader validator (--selftest, corpus check) include the same code, so the layout builder, the
// module remap and the validator cannot disagree about which cbuffers a stage holds.
//
// Not hashed into the shader-cache key: the cached SPIR-V is the compiler's output, and this pass only rewrites the
// copy handed to vkCreateShaderModule.

#pragma once

#include "vkBindingLayout.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

// Descriptor set numbering of a pipeline layout.
//   graphics: set 0 = the canonical samplers (bound once per command buffer, identical in every graphics layout);
//             set 1 = the cbuffers of the vertex and pixel stage, dynamic uniform buffers, only when -vkcbdyn is on
//                     (cb_cap > 0 below); the layout names an empty set there for a pipeline with none;
//             the per-draw set = everything else (a push descriptor set, or an allocated one past maxPushDescriptors
//                     bindings). It is set 2 with -vkcbdyn and set 1 without, so a layout without the switch is the
//                     two-set layout it always was.
//   compute:  set 0 = the per-draw set; no canonical samplers, no remap.
// DXC's -fvk-*-shift flags cannot produce this numbering ("N M" shifts registers of HLSL space M, and no X-Ray shader
// declares a space, so M = 1 matches nothing), so the module is rewritten after the compiler.
static constexpr uint32_t R5_SET_GRAPHICS_CANON = 0;
static constexpr uint32_t R5_SET_GRAPHICS_CB = 1;
static constexpr uint32_t R5_SET_COMPUTE_DRAW = 0;
constexpr uint32_t r5_set_graphics_draw(uint32_t cb_cap)
{
    return cb_cap ? 2u : 1u;
}

// Upper bound of dynamic cbuffer bindings of one pipeline layout: two stages, at most 8 each.
static constexpr uint32_t R5_CB_MAX_DYN = 16;
static constexpr uint32_t R5_CB_MAX_STAGE_DYN = 8;

// A stage's cbuffers are dynamic only for the vertex and pixel stage with 1..cap blocks. Tessellation, geometry and
// compute keep static uniform buffers in the per-draw set. The one predicate of the module remap and of the layout
// builder: a module's decorations cannot be renumbered per pipeline, so both sides decide from the stage alone.
constexpr bool r5_cb_stage_dynamic(R5_VK_StageOrdinal stage, uint32_t block_count, uint32_t cap)
{
    return cap && (R5_VK_STAGE_PIXEL == stage || R5_VK_STAGE_VERTEX == stage) && block_count >= 1 && block_count <= cap;
}

// The samplers whose state no shader path can change: smp_nofilter / smp_rtlinear, CLAMP on every axis. They keep
// (set 0, binding = index here). Every other sampler is pushed per draw. vkSamplerCache.cpp builds the matching state.
static constexpr uint32_t R5_SPV_CANON_SAMPLER_COUNT = 2;
static constexpr const char* const R5_SPV_CANON_SAMPLER_NAMES[R5_SPV_CANON_SAMPLER_COUNT] = {"smp_nofilter",
                                                                                              "smp_rtlinear"};

// Outcome of r5_spv_remap_graphics_sets.
enum R5_SetRemap
{
    R5_SETREMAP_NONE,    // nothing to move (no resources, or a compute module): use the input as is
    R5_SETREMAP_DONE,    // the rewritten module is in `out`
    R5_SETREMAP_FAILED,  // the module could not be rewritten and must not be created
};

namespace r5_spv
{
constexpr uint32_t k_magic = 0x07230203u;
constexpr size_t k_header_words = 5; // magic, version, generator, bound, schema
constexpr uint32_t k_op_name = 5, k_op_entry_point = 15, k_op_type_struct = 30, k_op_type_pointer = 32,
                   k_op_variable = 59, k_op_decorate = 71;
constexpr uint32_t k_dec_block = 2, k_dec_binding = 33, k_dec_descriptor_set = 34;
constexpr uint32_t k_sc_uniform = 2;
constexpr uint32_t k_model_vertex = 0, k_model_tess_control = 1, k_model_tess_eval = 2, k_model_geometry = 3,
                   k_model_fragment = 4, k_model_compute = 5;

inline bool stage_of_model(uint32_t model, R5_VK_StageOrdinal& out)
{
    switch (model)
    {
    case k_model_vertex: out = R5_VK_STAGE_VERTEX; return true;
    case k_model_tess_control: out = R5_VK_STAGE_HULL; return true;
    case k_model_tess_eval: out = R5_VK_STAGE_DOMAIN; return true;
    case k_model_geometry: out = R5_VK_STAGE_GEOMETRY; return true;
    case k_model_fragment: out = R5_VK_STAGE_PIXEL; return true;
    case k_model_compute: out = R5_VK_STAGE_COMPUTE; return true;
    default: return false;
    }
}
} // namespace r5_spv

// The cbuffers of one module, as the descriptor reflection of the engine counts them (ParseResources): a Uniform
// variable whose pointee is a Block struct with at least one member and whose Binding lies in the stage's b window.
struct R5_SpvCbScan
{
    bool has_stage = false;                 // the module has an entry point of a known execution model
    R5_VK_StageOrdinal stage = R5_VK_STAGE_PIXEL;
    std::vector<uint32_t> ids;              // variable ids of the cbuffers
    std::vector<uint32_t> bindings;         // their Binding decorations, same order
};

// FALSE for a malformed stream (the same rule as the remap: a zero or overlong instruction length, a bad id).
inline bool r5_spv_scan_cbuffers(const uint32_t* words, size_t count, R5_SpvCbScan& out)
{
    using namespace r5_spv;
    out = R5_SpvCbScan();
    if (!words || count < k_header_words || k_magic != words[0])
        return false;
    const uint32_t bound = words[3];
    if (0 == bound || bound > (1u << 22))
        return false;

    // Per id: struct member count + 1 (0 = not a struct), Block flag, the pointee of a Uniform pointer, Binding + 1.
    std::vector<uint32_t> members(bound), pointee(bound), binding(bound);
    std::vector<uint8_t> is_block(bound);
    struct Var
    {
        uint32_t id, type;
    };
    std::vector<Var> vars;
    for (size_t i = k_header_words; i < count;)
    {
        const uint32_t op = words[i] & 0xFFFFu;
        const uint32_t n = words[i] >> 16;
        if (0 == n || n > count - i)
            return false;
        if (k_op_entry_point == op && n >= 2 && !out.has_stage)
            out.has_stage = stage_of_model(words[i + 1], out.stage);
        else if (k_op_type_struct == op && n >= 2)
        {
            if (words[i + 1] >= bound)
                return false;
            members[words[i + 1]] = n - 2 + 1;
        }
        else if (k_op_type_pointer == op && n >= 4)
        {
            if (words[i + 1] >= bound)
                return false;
            if (k_sc_uniform == words[i + 2])
                pointee[words[i + 1]] = words[i + 3];
        }
        else if (k_op_decorate == op && n >= 3)
        {
            if (words[i + 1] >= bound)
                return false;
            if (k_dec_block == words[i + 2])
                is_block[words[i + 1]] = 1;
            else if (k_dec_binding == words[i + 2] && n >= 4)
                binding[words[i + 1]] = words[i + 3] + 1;
        }
        else if (k_op_variable == op && n >= 4)
        {
            if (words[i + 1] >= bound || words[i + 2] >= bound)
                return false;
            if (k_sc_uniform == words[i + 3] && pointee[words[i + 1]])
                vars.push_back({words[i + 2], pointee[words[i + 1]]});
        }
        i += n;
    }
    if (!out.has_stage)
        return true;

    const uint32_t base = r5_vk_b_binding_base(out.stage);
    for (const Var& v : vars)
    {
        if (v.type >= bound || members[v.type] < 2 || !is_block[v.type] || 0 == binding[v.id])
            continue;
        const uint32_t b = binding[v.id] - 1;
        if (b < base || b >= base + R5_VK_SHIFT_B_STRIDE)
            continue;
        out.ids.push_back(v.id);
        out.bindings.push_back(b);
    }
    return true;
}

// Rewrites a graphics-stage module to the graphics set numbering above, on a copy of the words in `out`: a sampler
// variable whose name is in the canonical table keeps set 0 and takes its table index as binding; with cb_cap > 0 the
// cbuffers of a vertex or pixel module that holds 1..cb_cap of them (r5_cb_stage_dynamic) move to set 1; every other
// (set 0, register-window binding) resource becomes (r5_set_graphics_draw(cb_cap), same binding).
//
// Pure word patching, no reflection parse: every X-Ray resource DXC emits is a global OpVariable decorated
// `DescriptorSet 0` and `Binding b` (the stage windows in vkBindingLayout.h), named by an OpName. Decorations are
// patched in place (same word count, so the id bound and every other instruction stay valid); a decoration naming
// another set (HLSL `space N`, which no corpus shader declares) is left alone. Compute modules are never touched: a
// compute pipeline layout has one set. With cb_cap == 0 only the per-draw set number is applied (1), which is the
// original numbering.
//
// `Vec` is any vector of uint32_t (std::vector, xr_vector).
template <class Vec>
R5_SetRemap r5_spv_remap_graphics_sets(const void* spvData, size_t spvSize, Vec& out, uint32_t cb_cap)
{
    using namespace r5_spv;

    if (!spvData || spvSize < 20)
        return R5_SETREMAP_NONE;
    const uint32_t* words = static_cast<const uint32_t*>(spvData);
    const size_t count = spvSize / sizeof(uint32_t);
    if (k_magic != words[0])
        return R5_SETREMAP_FAILED;

    //	Pass 1: the execution model (compute never takes part: the layout builder gives a compute layout its one set
    //	at 0) and the ids of the canonical samplers. The passes are independent walks, so the OpName / OpDecorate
    //	order is not relied on.
    uint32_t canon_ids[R5_SPV_CANON_SAMPLER_COUNT] = {};
    for (size_t i = k_header_words; i < count;)
    {
        const uint32_t op = words[i] & 0xFFFFu;
        const uint32_t n = words[i] >> 16;
        if (0 == n || n > count - i)
            return R5_SETREMAP_FAILED; // malformed stream: refuse rather than guess
        if (k_op_entry_point == op && n >= 2)
        {
            if (k_model_compute == words[i + 1])
                return R5_SETREMAP_NONE;
        }
        else if (k_op_name == op && n >= 3)
        {
            //	OpName <target> <literal string>: NUL-terminated, word padded.
            const char* str = reinterpret_cast<const char*>(words + i + 2);
            const size_t max_len = size_t(n - 2) * sizeof(uint32_t);
            for (uint32_t c = 0; c < R5_SPV_CANON_SAMPLER_COUNT; ++c)
            {
                const char* name = R5_SPV_CANON_SAMPLER_NAMES[c];
                const size_t len = strlen(name);
                if (len < max_len && 0 == memcmp(str, name, len + 1))
                    canon_ids[c] = words[i + 1];
            }
        }
        i += n;
    }

    //	The cbuffers that move to set 1 (none unless the module's stage qualifies).
    R5_SpvCbScan cb;
    bool cb_dynamic = false;
    if (cb_cap)
    {
        if (!r5_spv_scan_cbuffers(words, count, cb))
            return R5_SETREMAP_FAILED;
        cb_dynamic = cb.has_stage && r5_cb_stage_dynamic(cb.stage, uint32_t(cb.ids.size()), cb_cap);
    }
    const uint32_t draw_set = r5_set_graphics_draw(cb_cap);

    //	Pass 2: patch a copy.
    bool patched = false;
    for (size_t i = k_header_words; i < count;)
    {
        const uint32_t op = words[i] & 0xFFFFu;
        const uint32_t n = words[i] >> 16;
        if (k_op_decorate == op && n >= 4)
        {
            const uint32_t target = words[i + 1];
            const uint32_t decoration = words[i + 2];
            int canon = -1;
            for (uint32_t c = 0; c < R5_SPV_CANON_SAMPLER_COUNT; ++c)
                if (canon_ids[c] && canon_ids[c] == target)
                    canon = int(c);

            if (k_dec_descriptor_set == decoration && 0 == words[i + 3])
            {
                if (canon < 0)
                {
                    uint32_t set = draw_set;
                    if (cb_dynamic)
                        for (uint32_t id : cb.ids)
                            if (id == target)
                            {
                                set = R5_SET_GRAPHICS_CB;
                                break;
                            }
                    if (!patched)
                        out.assign(words, words + count);
                    out[i + 3] = set;
                    patched = true;
                }
            }
            else if (k_dec_binding == decoration && canon >= 0 && uint32_t(canon) != words[i + 3])
            {
                if (!patched)
                    out.assign(words, words + count);
                out[i + 3] = uint32_t(canon);
                patched = true;
            }
        }
        i += n;
    }
    return patched ? R5_SETREMAP_DONE : R5_SETREMAP_NONE;
}
