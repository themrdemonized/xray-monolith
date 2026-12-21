// vkInterfaceFill.cpp : see vkInterfaceFill.h.
//
// Also compiled by src/utils/r5_shader_validator (R5_STANDALONE_VALIDATOR): its stdafx.h stands in for the
// engine's, so this file needs no conditional.

#include "stdafx.h"
#include "vkInterfaceFill.h"

#include <unknwn.h> // IUnknown, the base of the compiler's blob interface
#include <algorithm>
#include <map>
#include <mutex>

namespace
{
constexpr u32 k_spv_magic = 0x07230203u;
constexpr size_t k_header_words = 5; // magic, version, generator, bound, schema
constexpr u32 k_version_1_4 = 0x00010400u;
constexpr u32 k_max_bound = 1u << 22; // sanity cap on the id bound of a module we allocate tables for

constexpr u32 k_op_ext_inst = 12;
constexpr u32 k_op_entry_point = 15;
constexpr u32 k_op_type_bool = 20, k_op_type_int = 21, k_op_type_float = 22, k_op_type_vector = 23;
constexpr u32 k_op_type_pointer = 32;
constexpr u32 k_op_constant_null = 46;
constexpr u32 k_op_function = 54;
constexpr u32 k_op_variable = 59;
constexpr u32 k_op_load = 61, k_op_store = 62;
constexpr u32 k_op_decorate = 71;
constexpr u32 k_op_composite_construct = 80;
constexpr u32 k_op_decorate_string = 5632;

constexpr u32 k_dec_builtin = 11;
constexpr u32 k_dec_no_perspective = 13, k_dec_flat = 14, k_dec_patch = 15, k_dec_centroid = 16, k_dec_sample = 17;
constexpr u32 k_dec_location = 30, k_dec_component = 31, k_dec_index = 32;

constexpr u32 k_sc_input = 1, k_sc_output = 3, k_sc_private = 6;
constexpr u32 k_model_vertex = 0, k_model_tess_eval = 2, k_model_geometry = 3, k_model_fragment = 4;

constexpr u32 k_no_location = ~0u;
constexpr u8 k_comps_unknown = 0xFF;

struct Variable
{
    size_t at;  // word index of the OpVariable
    u32 type;   // result type id (a pointer type)
    u32 id;
    u32 storage;
};

struct VectorType
{
    size_t at; // word index of the OpTypeVector
    u32 id;
    u32 elem;
    u32 count;
};

// What the rewriting and the interface queries need from one pass over the stream. Id-indexed tables are
// sized by the module's bound; every id read from the stream is range-checked before it indexes one.
struct Scan
{
    u32 bound = 0;
    u32 version = 0;
    u32 exec_model = ~0u; // first OpEntryPoint's execution model
    size_t first_function = 0;
    xr_vector<unsigned char> scalar_or_vector; // [type id]
    xr_vector<u32> pointee;                    // [pointer type id] -> pointee type id (0 = not a pointer)
    xr_vector<u32> location;                   // [id] -> Location decoration, k_no_location when none
    xr_vector<u32> component;                  // [id] -> Component decoration, k_no_location when none
    xr_vector<unsigned char> builtin;          // [id] -> BuiltIn-decorated
    xr_vector<unsigned char> comps;            // [type id] -> 1 scalar, 2..4 vector, 0 neither
    xr_vector<unsigned char> not32;            // [type id] -> a component is not 32 bits wide (takes more than one slot)
    xr_vector<u32> vec_elem;                   // [type id] -> element type of an OpTypeVector, 0 otherwise
    xr_vector<VectorType> vectors;             // every OpTypeVector with a 2..4 count, in stream order
    xr_vector<Variable> variables;

    bool IsScalarVectorPointer(u32 ptr_type) const
    {
        if (ptr_type >= bound)
            return false;
        const u32 p = pointee[ptr_type];
        return p && p < bound && scalar_or_vector[p];
    }
};

// One pass over the module. FALSE for a malformed stream.
bool ScanModule(const u32* words, size_t count, Scan& s)
{
    if (!words || count < k_header_words || k_spv_magic != words[0])
        return false;
    s.version = words[1];
    s.bound = words[3];
    if (0 == s.bound || s.bound > k_max_bound)
        return false;
    s.first_function = count;
    s.scalar_or_vector.assign(s.bound, 0);
    s.pointee.assign(s.bound, 0);
    s.location.assign(s.bound, k_no_location);
    s.component.assign(s.bound, k_no_location);
    s.builtin.assign(s.bound, 0);
    s.comps.assign(s.bound, 0);
    s.not32.assign(s.bound, 0);
    s.vec_elem.assign(s.bound, 0);

    for (size_t i = k_header_words; i < count;)
    {
        const u32 op = words[i] & 0xFFFFu;
        const u32 n = words[i] >> 16;
        if (0 == n || n > count - i)
            return false;
        switch (op)
        {
        case k_op_entry_point:
            if (n >= 2 && ~0u == s.exec_model)
                s.exec_model = words[i + 1];
            break;
        case k_op_type_bool:
        case k_op_type_int:
        case k_op_type_float:
        case k_op_type_vector:
            if (n >= 2 && words[i + 1] < s.bound)
            {
                const u32 id = words[i + 1];
                s.scalar_or_vector[id] = 1;
                if (k_op_type_vector == op)
                {
                    // OpTypeVector <id> <element> <count>
                    if (n >= 4 && words[i + 2] < s.bound && s.comps[words[i + 2]] == 1 && words[i + 3] >= 2 &&
                        words[i + 3] <= 4)
                    {
                        s.comps[id] = unsigned char(words[i + 3]);
                        s.not32[id] = s.not32[words[i + 2]];
                        s.vec_elem[id] = words[i + 2];
                        s.vectors.push_back(VectorType{i, id, words[i + 2], words[i + 3]});
                    }
                }
                else
                {
                    // OpTypeInt/OpTypeFloat <id> <width> ...; a bool has no width and no interface use.
                    s.comps[id] = 1;
                    s.not32[id] = (k_op_type_bool == op || n < 3 || 32 != words[i + 2]) ? 1 : 0;
                }
            }
            break;
        case k_op_type_pointer:
            if (n >= 4 && words[i + 1] < s.bound)
                s.pointee[words[i + 1]] = words[i + 3];
            break;
        case k_op_decorate:
            if (n >= 3 && words[i + 1] < s.bound)
            {
                if (k_dec_location == words[i + 2] && n >= 4)
                    s.location[words[i + 1]] = words[i + 3];
                else if (k_dec_component == words[i + 2] && n >= 4)
                    s.component[words[i + 1]] = words[i + 3];
                else if (k_dec_builtin == words[i + 2])
                    s.builtin[words[i + 1]] = 1;
            }
            break;
        case k_op_variable:
            if (n >= 4 && s.first_function == count)
                s.variables.push_back(Variable{i, words[i + 1], words[i + 2], words[i + 3]});
            break;
        case k_op_function:
            if (s.first_function == count)
                s.first_function = i;
            break;
        default:
            break;
        }
        i += n;
    }
    return true;
}

// TRUE for an opcode none of whose operands is a pointer id, so an id equal to an Input variable's can
// only be a coincidence of a literal (a shuffle index, an image-operand mask, an extended-instruction
// number...) and is not a use. Taken from the SPIR-V instruction list (spirv.core.grammar.json); the
// ranges skip the opcode numbers the grammar leaves unassigned (153, 192, 193, 206), so a SPIR-V revision
// that assigns one cannot silently join the list. The pointer-taking ops are deliberately absent:
// OpExtInst (InterpolateAt*), OpCopyMemory*, OpAccessChain and the other pointer derivations (65-70, 83),
// OpFunctionCall, OpSelect, OpPhi, OpStore, OpImageTexelPointer, the pointer conversions (117, 120-124),
// OpReturnValue, atomics, OpSpecConstantOp, decoration groups, and every opcode this list does not know.
// An op outside the list is scanned operand by operand, so an unknown op can only cost a fill, never
// break one.
bool IsPointerFreeOp(u32 op)
{
    return op <= 8 || op == 10 || op == 11 || (op >= 14 && op <= 17) || (op >= 19 && op <= 39) ||
        (op >= 41 && op <= 46) || (op >= 48 && op <= 51) || (op >= 54 && op <= 56) || op == 71 || op == 72 ||
        (op >= 77 && op <= 82) || op == 84 || (op >= 86 && op <= 107) || (op >= 109 && op <= 116) || op == 118 ||
        op == 119 || (op >= 126 && op <= 152) || (op >= 154 && op <= 168) || (op >= 170 && op <= 191) ||
        (op >= 194 && op <= 205) || (op >= 207 && op <= 215) || op == 224 || op == 225 ||
        (op >= 246 && op <= 253) || op == 255 || op == 317 || op == 5632 || op == 5633;
}

// Clears is_candidate[id] for every variable the stream uses in a way that retargeting its storage class
// would break. A candidate may be the pointer of an OpLoad (and of an OpStore when allow_store) and be
// named by decorations, names and the entry point's interface; nothing else. Any other use (an OpExtInst
// InterpolateAt* interpolant, which must stay Input storage class; an access chain, copy, select, phi or
// call, whose result or operand type names the storage class) is not rewritable. Rather than list the
// offending ops, every instruction that is neither an allowed load/store nor IsPointerFreeOp has its
// operand words matched against the candidates; operand words only, so the literal words of the ops that
// carry some (OpExtInst's instruction number, OpVariable's storage class) are skipped.
void ClearUnsupportedUses(const u32* words, size_t count, const Scan& s, xr_vector<unsigned char>& is_candidate,
                          bool allow_store)
{
    for (size_t i = k_header_words; i < count;)
    {
        const u32 op = words[i] & 0xFFFFu;
        const u32 n = words[i] >> 16;
        if (k_op_load != op && !(allow_store && k_op_store == op) && !IsPointerFreeOp(op))
        {
            // OpExtInst <type> <result> <set> <instruction> operands...;
            // OpVariable <type> <result> <storage> [initialiser].
            const u32 first = k_op_ext_inst == op ? 5 : (k_op_variable == op ? 4 : 1);
            for (u32 k = first; k < n; ++k)
                if (words[i + k] < s.bound)
                    is_candidate[words[i + k]] = 0;
        }
        i += n;
    }
}

// Location -> candidate for the zero-fill: fills cand_ids[id] = location for
// every rewritable Input variable. Returns the location bitmask.
u32 FillCandidates(const u32* words, size_t count, const Scan& s, xr_vector<u32>& cand_ids)
{
    xr_vector<unsigned char> is_candidate(s.bound, 0);
    for (const Variable& v : s.variables)
    {
        if (k_sc_input != v.storage || v.id >= s.bound)
            continue;
        const u32 loc = s.location[v.id];
        if (k_no_location == loc || loc >= 32 || !s.IsScalarVectorPointer(v.type))
            continue;
        is_candidate[v.id] = 1;
    }
    ClearUnsupportedUses(words, count, s, is_candidate, false);

    u32 mask = 0;
    for (const Variable& v : s.variables)
        if (k_sc_input == v.storage && v.id < s.bound && is_candidate[v.id])
        {
            const u32 loc = s.location[v.id];
            mask |= 1u << loc;
            cand_ids[v.id] = loc;
        }
    return mask;
}

bool IsInterfaceOnlyDecoration(u32 d)
{
    return k_dec_location == d || k_dec_component == d || k_dec_flat == d || k_dec_no_perspective == d ||
        k_dec_centroid == d || k_dec_sample == d || k_dec_patch == d || k_dec_index == d;
}

// Component count a Location of this type carries, k_comps_unknown when the
// type is not a 32-bit scalar/vector (a 64-bit component takes two slots).
u8 TypeComponents(const Scan& s, u32 type)
{
    return type < s.bound && s.comps[type] && !s.not32[type] ? s.comps[type] : k_comps_unknown;
}

// The stages whose Output variables feed the rasteriser, hence the fragment stage's inputs: the last of
// vertex, tessellation evaluation and geometry in the pipeline.
bool IsProducerModel(u32 exec_model)
{
    return k_model_vertex == exec_model || k_model_tess_eval == exec_model || k_model_geometry == exec_model;
}

// Writes the OpEntryPoint at words[i..i+n) into `result` without the ids flagged in target[]. Below
// SPIR-V 1.4 the interface lists Input and Output variables only, so a variable that becomes Private has
// to leave it; from 1.4 the list names every global the entry point references and nothing is removed.
// FALSE for a malformed name literal.
bool AppendEntryPoint(const u32* words, size_t i, u32 n, const Scan& s, const xr_vector<unsigned char>& target,
                      xr_vector<u32>& result)
{
    if (s.version >= k_version_1_4)
    {
        result.insert(result.end(), words + i, words + i + n);
        return true;
    }
    // OpEntryPoint <model> <id> <name...> <interface ids...>
    size_t j = i + 3;
    bool terminated = false;
    while (j < i + n && !terminated)
    {
        const u32 w = words[j++];
        terminated = 0 == (w & 0x000000FFu) || 0 == (w & 0x0000FF00u) || 0 == (w & 0x00FF0000u) ||
            0 == (w & 0xFF000000u);
    }
    if (!terminated)
        return false;
    const size_t head = result.size();
    result.insert(result.end(), words + i, words + j);
    for (size_t k = j; k < i + n; ++k)
        if (!(words[k] < s.bound && target[words[k]]))
            result.push_back(words[k]);
    result[head] = (u32(result.size() - head) << 16) | k_op_entry_point;
    return true;
}

// Per-Location component counts of the Input variables, from the candidate
// table of FillCandidates. 0 = no Input at the Location; k_comps_unknown = an
// Input the pad cannot model (not a candidate, a 64-bit or non-vector/scalar
// type, a non-zero Component, or a second variable at the same Location).
void InputComponents(const Scan& s, const xr_vector<u32>& cand, u8 comps[32])
{
    memset(comps, 0, 32);
    for (const Variable& v : s.variables)
    {
        if (k_sc_input != v.storage || v.id >= s.bound)
            continue;
        const u32 loc = s.location[v.id];
        if (k_no_location == loc || loc >= 32)
            continue;
        if (k_no_location == cand[v.id])
        {
            comps[loc] = k_comps_unknown;
            continue;
        }
        u8 tc = TypeComponents(s, s.pointee[v.type]);
        if (k_no_location != s.component[v.id] && 0 != s.component[v.id])
            tc = k_comps_unknown;
        comps[loc] = comps[loc] ? k_comps_unknown : tc;
    }
}
} // namespace

u32 r5_spirv_vertex_output_locations(const u32* words, size_t count)
{
    Scan s;
    if (!ScanModule(words, count, s) || !IsProducerModel(s.exec_model))
        return R5_IFACE_UNKNOWN;

    u32 mask = 0;
    for (const Variable& v : s.variables)
    {
        if (k_sc_output != v.storage)
            continue;
        if (v.id >= s.bound)
            return R5_IFACE_UNKNOWN;
        if (s.builtin[v.id])
            continue;
        const u32 loc = s.location[v.id];
        if (k_no_location == loc || loc >= 32 || !s.IsScalarVectorPointer(v.type))
            return R5_IFACE_UNKNOWN;
        mask |= 1u << loc;
    }
    return mask;
}

bool r5_spirv_vertex_output_components(const u32* words, size_t count, u8 comps[32])
{
    memset(comps, k_comps_unknown, 32);
    Scan s;
    if (!ScanModule(words, count, s) || !IsProducerModel(s.exec_model))
        return false;

    u8 found[32] = {};
    for (const Variable& v : s.variables)
    {
        if (k_sc_output != v.storage)
            continue;
        if (v.id >= s.bound)
            return false;
        if (s.builtin[v.id])
            continue;
        const u32 loc = s.location[v.id];
        if (k_no_location == loc || loc >= 32 || !s.IsScalarVectorPointer(v.type))
            return false;
        u8 tc = TypeComponents(s, s.pointee[v.type]);
        if (k_no_location != s.component[v.id] && 0 != s.component[v.id])
            tc = k_comps_unknown;
        found[loc] = found[loc] ? k_comps_unknown : tc;
    }
    memcpy(comps, found, 32);
    return true;
}

u32 r5_spirv_fragment_fill_candidates(const u32* words, size_t count)
{
    Scan s;
    if (!ScanModule(words, count, s) || k_model_fragment != s.exec_model)
        return 0;
    xr_vector<u32> ids(s.bound, k_no_location);
    return FillCandidates(words, count, s, ids);
}

u32 r5_spirv_fragment_input_components(const u32* words, size_t count, u8 comps[32])
{
    memset(comps, 0, 32);
    Scan s;
    if (!ScanModule(words, count, s) || k_model_fragment != s.exec_model)
        return 0;
    xr_vector<u32> cand(s.bound, k_no_location);
    const u32 mask = FillCandidates(words, count, s, cand);
    InputComponents(s, cand, comps);
    return mask;
}

bool r5_spirv_zero_fill_inputs(const u32* words, size_t count, u32 fill_mask, xr_vector<u32>& out)
{
    Scan s;
    if (0 == fill_mask || !ScanModule(words, count, s) || k_model_fragment != s.exec_model)
        return false;

    // target[id] = 1 for every Input variable that is rewritten.
    xr_vector<u32> cand(s.bound, k_no_location);
    FillCandidates(words, count, s, cand);
    xr_vector<unsigned char> target(s.bound, 0);
    u32 targets = 0;
    for (u32 id = 0; id < s.bound; ++id)
        if (k_no_location != cand[id] && ((fill_mask >> cand[id]) & 1u))
        {
            target[id] = 1;
            ++targets;
        }
    if (0 == targets)
        return false;

    xr_vector<u32> result;
    result.reserve(count + size_t(targets) * 8 + 8);
    result.insert(result.end(), words, words + k_header_words);
    u32 next_id = s.bound;

    for (size_t i = k_header_words; i < count;)
    {
        const u32 op = words[i] & 0xFFFFu;
        const u32 n = words[i] >> 16;

        if (k_op_decorate == op && n >= 3 && words[i + 1] < s.bound && target[words[i + 1]] &&
            IsInterfaceOnlyDecoration(words[i + 2]))
        {
            // dropped: Private variables carry no interface decorations
        }
        else if (k_op_entry_point == op)
        {
            if (!AppendEntryPoint(words, i, n, s, target, result))
                return false;
        }
        else if (k_op_variable == op && n >= 4 && i < s.first_function && words[i + 2] < s.bound &&
                 target[words[i + 2]] && k_sc_input == words[i + 3])
        {
            const u32 pointee = s.pointee[words[i + 1]];
            const u32 ptr_id = next_id++;
            const u32 null_id = next_id++;
            // OpTypePointer Private <T>; OpConstantNull <T>; the variable with that constant as its
            // initialiser. T is declared before the Input pointer type that named it, so all three are in
            // order here.
            result.push_back((4u << 16) | k_op_type_pointer);
            result.push_back(ptr_id);
            result.push_back(k_sc_private);
            result.push_back(pointee);
            result.push_back((3u << 16) | k_op_constant_null);
            result.push_back(pointee);
            result.push_back(null_id);
            result.push_back((5u << 16) | k_op_variable);
            result.push_back(ptr_id);
            result.push_back(words[i + 2]);
            result.push_back(k_sc_private);
            result.push_back(null_id);
        }
        else
            result.insert(result.end(), words + i, words + i + n);
        i += n;
    }

    result[3] = next_id;
    out.swap(result);
    return true;
}

bool r5_spirv_pad_narrow_inputs(const u32* words, size_t count, const u8 vs_comps[32], xr_vector<u32>& out)
{
    Scan s;
    if (!vs_comps || !ScanModule(words, count, s) || k_model_fragment != s.exec_model)
        return false;

    xr_vector<u32> cand(s.bound, k_no_location);
    if (0 == FillCandidates(words, count, s, cand))
        return false;
    u8 ps_comps[32];
    InputComponents(s, cand, ps_comps);

    // vs_width[id] = components the VS writes at the variable's Location (0 = leave alone).
    xr_vector<unsigned char> vs_width(s.bound, 0);
    u32 targets = 0;
    for (const Variable& v : s.variables)
    {
        if (k_sc_input != v.storage || v.id >= s.bound || k_no_location == cand[v.id])
            continue;
        const u32 loc = cand[v.id];
        const u32 pc = ps_comps[loc];
        const u32 vc = vs_comps[loc];
        if (pc < 2 || pc > 4 || vc < 1 || vc >= pc)
            continue;
        const u32 pointee = s.pointee[v.type];
        if (0 == s.vec_elem[pointee] || s.comps[pointee] != pc)
            continue;
        vs_width[v.id] = unsigned char(vc);
        ++targets;
    }
    if (0 == targets)
        return false;

    xr_vector<u32> result;
    result.reserve(count + size_t(targets) * 12 + 16);
    result.insert(result.end(), words, words + k_header_words);
    u32 next_id = s.bound;

    // Per rewritten variable: the narrow type and the zero of its element type.
    xr_vector<u32> narrow_type(s.bound, 0), zero_id(s.bound, 0);
    // Vector types this pass declared: (element, count) -> id.
    struct MadeVector
    {
        u32 elem, count, id;
    };
    xr_vector<MadeVector> made;
    u32 padded = 0;

    for (size_t i = k_header_words; i < count;)
    {
        const u32 op = words[i] & 0xFFFFu;
        const u32 n = words[i] >> 16;

        if (k_op_variable == op && n >= 4 && i < s.first_function && words[i + 2] < s.bound &&
            vs_width[words[i + 2]] && k_sc_input == words[i + 3])
        {
            const u32 var_id = words[i + 2];
            const u32 pointee = s.pointee[words[i + 1]];
            const u32 elem = s.vec_elem[pointee];
            const u32 vc = vs_width[var_id];

            // A vector type may be declared once, so the narrow one is reused when the module already has
            // it above this variable, declared here when it has none anywhere, and the variable is left as
            // it is when the module declares it further down (it cannot be named yet).
            u32 narrow = 0;
            bool declare = false;
            bool blocked = false;
            if (1 == vc)
                narrow = elem;
            else
            {
                for (const VectorType& t : s.vectors)
                    if (t.elem == elem && t.count == vc)
                    {
                        if (t.at < i)
                            narrow = t.id;
                        else
                            blocked = true;
                        break;
                    }
                if (!narrow && !blocked)
                {
                    for (const MadeVector& m : made)
                        if (m.elem == elem && m.count == vc)
                            narrow = m.id;
                    if (!narrow)
                        declare = true;
                }
            }
            if (blocked)
            {
                vs_width[var_id] = 0;
                result.insert(result.end(), words + i, words + i + n);
                i += n;
                continue;
            }
            if (declare)
            {
                narrow = next_id++;
                made.push_back(MadeVector{elem, vc, narrow});
                result.push_back((4u << 16) | k_op_type_vector);
                result.push_back(narrow);
                result.push_back(elem);
                result.push_back(vc);
            }
            const u32 ptr_id = next_id++;
            const u32 zero = next_id++;
            result.push_back((4u << 16) | k_op_type_pointer);
            result.push_back(ptr_id);
            result.push_back(k_sc_input);
            result.push_back(narrow);
            result.push_back((3u << 16) | k_op_constant_null);
            result.push_back(elem);
            result.push_back(zero);
            result.push_back(words[i]);
            result.push_back(ptr_id);
            result.insert(result.end(), words + i + 2, words + i + n);
            narrow_type[var_id] = narrow;
            zero_id[var_id] = zero;
            ++padded;
        }
        else if (k_op_load == op && n >= 4 && i >= s.first_function && words[i + 1] < s.bound &&
                 words[i + 3] < s.bound && narrow_type[words[i + 3]] && s.comps[words[i + 1]] > vs_width[words[i + 3]])
        {
            const u32 var_id = words[i + 3];
            const u32 ps_vec = words[i + 1];
            const u32 missing = s.comps[ps_vec] - vs_width[var_id];
            const u32 tmp = next_id++;
            result.push_back(words[i]);
            result.push_back(narrow_type[var_id]);
            result.push_back(tmp);
            result.insert(result.end(), words + i + 3, words + i + n); // pointer and any memory operands
            result.push_back(((4u + missing) << 16) | k_op_composite_construct);
            result.push_back(ps_vec);
            result.push_back(words[i + 2]);
            result.push_back(tmp);
            for (u32 k = 0; k < missing; ++k)
                result.push_back(zero_id[var_id]);
        }
        else
            result.insert(result.end(), words + i, words + i + n);
        i += n;
    }
    if (0 == padded)
        return false;

    result[3] = next_id;
    out.swap(result);
    return true;
}

bool r5_spirv_strip_fragment_outputs(const u32* words, size_t count, xr_vector<u32>& out)
{
    Scan s;
    if (!ScanModule(words, count, s) || k_model_fragment != s.exec_model)
        return false;

    // Colour outputs only: a BuiltIn Output (FragDepth, SampleMask) is a real result of the draw and
    // stays, as does anything without a Location.
    xr_vector<unsigned char> target(s.bound, 0);
    for (const Variable& v : s.variables)
    {
        if (k_sc_output != v.storage || v.id >= s.bound || s.builtin[v.id] || k_no_location == s.location[v.id] ||
            v.type >= s.bound)
            continue;
        const u32 pointee = s.pointee[v.type];
        if (0 == pointee || pointee >= s.bound)
            continue;
        target[v.id] = 1;
    }
    ClearUnsupportedUses(words, count, s, target, true);

    u32 targets = 0;
    for (const unsigned char t : target)
        targets += t;
    if (0 == targets)
        return false;

    xr_vector<u32> result;
    result.reserve(count + size_t(targets) * 4 + 8);
    result.insert(result.end(), words, words + k_header_words);
    u32 next_id = s.bound;

    for (size_t i = k_header_words; i < count;)
    {
        const u32 op = words[i] & 0xFFFFu;
        const u32 n = words[i] >> 16;

        if (k_op_decorate == op && n >= 3 && words[i + 1] < s.bound && target[words[i + 1]] &&
            IsInterfaceOnlyDecoration(words[i + 2]))
        {
            // dropped: Private variables carry no interface decorations
        }
        else if (k_op_entry_point == op)
        {
            if (!AppendEntryPoint(words, i, n, s, target, result))
                return false;
        }
        else if (k_op_variable == op && n >= 4 && i < s.first_function && words[i + 2] < s.bound &&
                 target[words[i + 2]] && k_sc_output == words[i + 3])
        {
            const u32 ptr_id = next_id++;
            result.push_back((4u << 16) | k_op_type_pointer);
            result.push_back(ptr_id);
            result.push_back(k_sc_private);
            result.push_back(s.pointee[words[i + 1]]);
            result.push_back(words[i]);
            result.push_back(ptr_id);
            result.push_back(words[i + 2]);
            result.push_back(k_sc_private);
            result.insert(result.end(), words + i + 4, words + i + n); // initialiser, if any
        }
        else
            result.insert(result.end(), words + i, words + i + n);
        i += n;
    }

    result[3] = next_id;
    out.swap(result);
    return true;
}

// ---------------------------------------------------------------------------
// FXC register linkage (see vkInterfaceFill.h)
// ---------------------------------------------------------------------------
namespace
{
constexpr u32 k_op_constant = 43;
constexpr u32 k_op_type_matrix = 24, k_op_type_array = 28;
constexpr u32 k_dec_user_semantic = 5635; // HlslSemanticGOOGLE / UserSemantic

enum TypeKind : u8
{
    TK_NONE = 0,
    TK_FLOAT32,
    TK_SINT32,
    TK_UINT32,
    TK_OTHER_SCALAR, // bool, 8/16/64-bit
    TK_VECTOR,       // of a 32-bit scalar
    TK_ARRAY,
    TK_MATRIX,
    TK_OTHER,        // struct, pointer, image...
};

// Literal string operand starting at words[first] up to words[end).
xr_string DecodeLiteralString(const u32* words, size_t first, size_t end)
{
    xr_string s;
    for (size_t i = first; i < end; ++i)
        for (u32 b = 0; b < 4; ++b)
        {
            const char ch = char((words[i] >> (8 * b)) & 0xFFu);
            if (0 == ch)
                return s;
            s.push_back(ch);
        }
    return s;
}

// "TEXCOORD12" -> ("TEXCOORD", 12), upper-cased. A name with no trailing digits
// has index 0.
void SplitSemantic(const xr_string& full, xr_string& name, u32& index)
{
    size_t digits = full.size();
    while (digits > 0 && full[digits - 1] >= '0' && full[digits - 1] <= '9')
        --digits;
    name.assign(full, 0, digits);
    for (char& c : name)
        if (c >= 'a' && c <= 'z')
            c = char(c - 'a' + 'A');
    index = 0;
    for (size_t i = digits; i < full.size() && index < 100000; ++i)
        index = index * 10 + u32(full[i] - '0');
}

bool StartsWithSV(const xr_string& s)
{
    return s.size() >= 3 && (s[0] == 'S' || s[0] == 's') && (s[1] == 'V' || s[1] == 'v') && s[2] == '_';
}

// BuiltIns FXC gives a signature register of their own: SV_Position (Position on a producer, FragCoord on
// a pixel stage), SV_ClipDistance, SV_CullDistance, SV_PrimitiveID, SV_RenderTargetArrayIndex,
// SV_ViewportArrayIndex, SV_IsFrontFace and SV_SampleIndex. Coverage and the depth outputs do not sit in
// the interface registers.
bool BuiltinTakesRegister(u32 builtin)
{
    switch (builtin)
    {
    case 0:  // Position
    case 3:  // ClipDistance
    case 4:  // CullDistance
    case 7:  // PrimitiveId
    case 9:  // Layer
    case 10: // ViewportIndex
    case 15: // FragCoord
    case 17: // FrontFacing
    case 18: // SampleId
        return true;
    default:
        return false;
    }
}

xr_string UpperCase(const char* s)
{
    xr_string r = s ? s : "";
    for (char& c : r)
        if (c >= 'a' && c <= 'z')
            c = char(c - 'a' + 'A');
    return r;
}

xr_string KeyName(const xr_string& sem, u32 index)
{
    char buf[16];
    snprintf(buf, sizeof(buf), "%u", index);
    return sem + buf;
}

// One Location of an interface: the variable that covers it and the offset of
// the Location inside an array/matrix variable.
struct Slot
{
    const R5IfaceVar* var = nullptr;
    u32 offset = 0;
};

// location -> Slot over every slot of every variable. FALSE when two variables
// overlap (the interface is then not reasoned about).
bool BuildSlots(const R5StageIface& iface, xr_vector<Slot>& slots)
{
    u32 top = 0;
    for (const R5IfaceVar& v : iface.vars)
        top = std::max(top, v.location + v.slots);
    if (top > 4096)
        return false;
    slots.assign(top, Slot());
    for (const R5IfaceVar& v : iface.vars)
        for (u32 r = 0; r < v.slots; ++r)
        {
            Slot& s = slots[v.location + r];
            if (s.var)
                return false;
            s.var = &v;
            s.offset = r;
        }
    return true;
}

bool SameSemanticSlot(const Slot& a, const Slot& b)
{
    return a.var->semantic == b.var->semantic && a.var->sem_index + a.offset == b.var->sem_index + b.offset &&
        a.var->width == b.var->width && a.var->base == b.var->base;
}

void BitsOf(u8 mask, u32 bits[4], u32& n)
{
    n = 0;
    for (u32 c = 0; c < 4; ++c)
        if ((mask >> c) & 1u)
            bits[n++] = c;
}

// DX11 source of a (register, component): the FXC producer output element
// covering it and whether the producer writes it.
struct FxcSource
{
    enum State : u8
    {
        None = 0,
        Written,
        Unwritten,
        SystemValue
    };
    State state = None;
    const R5FxcElement* element = nullptr;
    u32 k = 0; // component index inside the element's declared mask
};

class FxcRegisterMap
{
public:
    explicit FxcRegisterMap(const R5FxcSignature& sig)
    {
        u32 top = 0;
        for (const R5FxcElement& e : sig.out)
            if (0 == e.stream)
                top = std::max(top, e.reg + 1);
        if (top > 64)
            return;
        m_map.assign(size_t(top) * 4, FxcSource());
        for (const R5FxcElement& e : sig.out)
        {
            if (e.stream != 0)
                continue;
            const u32 written = e.mask & ~e.rw & 15u;
            u32 bits[4], n;
            BitsOf(e.mask, bits, n);
            for (u32 k = 0; k < n; ++k)
            {
                FxcSource& s = m_map[size_t(e.reg) * 4 + bits[k]];
                s.element = &e;
                s.k = k;
                s.state = (e.sysval && StartsWithSV(e.semantic)) ? FxcSource::SystemValue
                    : ((written >> bits[k]) & 1u)               ? FxcSource::Written
                                                                : FxcSource::Unwritten;
            }
        }
    }
    FxcSource Get(u32 reg, u32 comp) const
    {
        const size_t i = size_t(reg) * 4 + comp;
        return i < m_map.size() ? m_map[i] : FxcSource();
    }

private:
    xr_vector<FxcSource> m_map;
};

const R5FxcElement* FindFxc(const xr_vector<R5FxcElement>& list, const xr_string& sem, u32 index)
{
    for (const R5FxcElement& e : list)
        if (0 == e.stream && e.index == index && e.semantic == sem)
            return &e;
    return nullptr;
}
} // namespace

bool r5_fxc_skips_define(const char* name)
{
    return 0 == strcmp(name, "R5_SHADING_RATE");
}

uint64_t r5_fxc_hash(uint64_t seed, const void* data, size_t size)
{
    return vk_hash::Fnv1a64(data, size, seed);
}

bool r5_spirv_stage_interface(const u32* words, size_t count, bool outputs, R5StageIface& out)
{
    out = R5StageIface();
    if (!words || count < k_header_words || k_spv_magic != words[0])
        return false;
    const u32 bound = words[3];
    if (0 == bound || bound > k_max_bound)
        return false;

    xr_vector<u8> kind(bound, TK_NONE), vwidth(bound, 0), vbase(bound, 0);
    xr_vector<u32> elem(bound, 0), length_id(bound, 0), constant(bound, 0), pointee(bound, 0);
    xr_vector<u32> location(bound, k_no_location), component(bound, k_no_location);
    xr_vector<u32> builtin(bound, k_no_location); // [id] -> BuiltIn value, k_no_location when not BuiltIn-decorated
    xr_vector<u8> interp(bound, 0);
    xr_vector<int> semantic_of(bound, -1);
    xr_vector<xr_string> semantics;
    xr_vector<Variable> variables;
    const u32 wanted = outputs ? k_sc_output : k_sc_input;

    for (size_t i = k_header_words; i < count;)
    {
        const u32 op = words[i] & 0xFFFFu;
        const u32 n = words[i] >> 16;
        if (0 == n || n > count - i)
            return false;
        if (k_op_function == op)
            break; // every global precedes the first function
        switch (op)
        {
        case k_op_entry_point:
            if (n >= 2 && ~0u == out.model)
                out.model = words[i + 1];
            break;
        case k_op_type_bool:
            if (n >= 2 && words[i + 1] < bound)
                kind[words[i + 1]] = TK_OTHER_SCALAR;
            break;
        case k_op_type_int:
            // OpTypeInt <id> <width> <signedness>
            if (n >= 4 && words[i + 1] < bound)
                kind[words[i + 1]] = 32 != words[i + 2] ? TK_OTHER_SCALAR : (words[i + 3] ? TK_SINT32 : TK_UINT32);
            break;
        case k_op_type_float:
            if (n >= 3 && words[i + 1] < bound)
                kind[words[i + 1]] = 32 != words[i + 2] ? TK_OTHER_SCALAR : TK_FLOAT32;
            break;
        case k_op_type_vector:
            // OpTypeVector <id> <element> <count>
            if (n >= 4 && words[i + 1] < bound && words[i + 2] < bound)
            {
                const u8 ek = kind[words[i + 2]];
                const bool ok = ek >= TK_FLOAT32 && ek <= TK_UINT32 && words[i + 3] >= 2 && words[i + 3] <= 4;
                kind[words[i + 1]] = ok ? TK_VECTOR : TK_OTHER;
                if (ok)
                {
                    vwidth[words[i + 1]] = u8(words[i + 3]);
                    vbase[words[i + 1]] = u8(ek - TK_FLOAT32);
                    elem[words[i + 1]] = words[i + 2];
                }
            }
            break;
        case k_op_type_matrix:
            // OpTypeMatrix <id> <column type> <columns>
            if (n >= 4 && words[i + 1] < bound && words[i + 2] < bound)
            {
                kind[words[i + 1]] = TK_MATRIX;
                elem[words[i + 1]] = words[i + 2];
                constant[words[i + 1]] = words[i + 3];
            }
            break;
        case k_op_type_array:
            // OpTypeArray <id> <element> <length id>
            if (n >= 4 && words[i + 1] < bound && words[i + 2] < bound && words[i + 3] < bound)
            {
                kind[words[i + 1]] = TK_ARRAY;
                elem[words[i + 1]] = words[i + 2];
                length_id[words[i + 1]] = words[i + 3];
            }
            break;
        case k_op_constant:
            if (n >= 4 && words[i + 2] < bound)
                constant[words[i + 2]] = words[i + 3];
            break;
        case k_op_type_pointer:
            if (n >= 4 && words[i + 1] < bound)
                pointee[words[i + 1]] = words[i + 3];
            break;
        case k_op_decorate:
            if (n >= 3 && words[i + 1] < bound)
            {
                if (k_dec_location == words[i + 2] && n >= 4)
                    location[words[i + 1]] = words[i + 3];
                else if (k_dec_component == words[i + 2] && n >= 4)
                    component[words[i + 1]] = words[i + 3];
                else if (k_dec_builtin == words[i + 2] && n >= 4)
                    builtin[words[i + 1]] = words[i + 3];
                else if (k_dec_flat == words[i + 2])
                    interp[words[i + 1]] |= 1;
                else if (k_dec_no_perspective == words[i + 2])
                    interp[words[i + 1]] |= 2;
                else if (k_dec_centroid == words[i + 2])
                    interp[words[i + 1]] |= 4;
                else if (k_dec_sample == words[i + 2])
                    interp[words[i + 1]] |= 8;
            }
            break;
        case k_op_decorate_string:
            if (n >= 4 && words[i + 1] < bound && k_dec_user_semantic == words[i + 2])
            {
                semantic_of[words[i + 1]] = int(semantics.size());
                semantics.push_back(DecodeLiteralString(words, i + 3, i + n));
            }
            break;
        case k_op_variable:
            if (n >= 4)
                variables.push_back(Variable{i, words[i + 1], words[i + 2], words[i + 3]});
            break;
        default:
            break;
        }
        i += n;
    }
    if (~0u == out.model)
        return false;

    out.modelled = true;
    u32 builtins_seen = 0;
    for (const Variable& v : variables)
    {
        if (v.storage != wanted || v.id >= bound)
            continue;
        if (k_no_location != builtin[v.id])
        {
            if (BuiltinTakesRegister(builtin[v.id]))
                ++builtins_seen;
            continue;
        }
        if (v.type >= bound || 0 == pointee[v.type] || pointee[v.type] >= bound || k_no_location == location[v.id])
        {
            out.modelled = false;
            continue;
        }
        R5IfaceVar var;
        var.id = v.id;
        var.location = location[v.id];
        var.component = k_no_location == component[v.id] ? 0 : component[v.id];
        var.interp = interp[v.id];
        var.builtins_before = builtins_seen;
        if (semantic_of[v.id] >= 0)
            SplitSemantic(semantics[size_t(semantic_of[v.id])], var.semantic, var.sem_index);

        const u32 type = pointee[v.type];
        const u8 tk = kind[type];
        if (tk >= TK_FLOAT32 && tk <= TK_UINT32)
        {
            var.width = 1;
            var.base = u8(tk - TK_FLOAT32);
        }
        else if (TK_VECTOR == tk)
        {
            var.width = vwidth[type];
            var.base = vbase[type];
        }
        else if (TK_ARRAY == tk || TK_MATRIX == tk)
        {
            // An array of (or a matrix made of) 32-bit scalar/vector Locations.
            const u32 e = elem[type];
            const u8 ek = kind[e];
            const u32 n_slots = TK_ARRAY == tk ? constant[length_id[type]] : constant[type];
            if (ek >= TK_FLOAT32 && ek <= TK_UINT32 && n_slots >= 1 && n_slots <= 64)
            {
                var.width = 1;
                var.base = u8(ek - TK_FLOAT32);
                var.slots = n_slots;
                var.aggregate = true;
            }
            else if (TK_VECTOR == ek && n_slots >= 1 && n_slots <= 64)
            {
                var.width = vwidth[e];
                var.base = vbase[e];
                var.slots = n_slots;
                var.aggregate = true;
            }
            else
                out.modelled = false;
        }
        else
            out.modelled = false;
        out.vars.push_back(std::move(var));
    }

    xr_vector<Slot> slots;
    if (out.modelled && !BuildSlots(out, slots))
        out.modelled = false;

    // The inputs the zero-fill can rewrite, so a plan can park one of them.
    if (!outputs && !out.vars.empty())
    {
        Scan s;
        if (ScanModule(words, count, s) && k_model_fragment == s.exec_model)
        {
            xr_vector<u32> candidate(s.bound, k_no_location);
            FillCandidates(words, count, s, candidate);
            for (R5IfaceVar& var : out.vars)
                var.fillable = var.id < s.bound && k_no_location != candidate[var.id];
        }
    }
    return true;
}

// ---- DXBC signature chunks

bool r5_fxc_parse_signature(const void* dxbc, size_t size, R5FxcSignature& out)
{
    out = R5FxcSignature();
    const u8* b = static_cast<const u8*>(dxbc);
    auto rd32 = [&](size_t at, u32& v) {
        if (at + 4 > size)
            return false;
        memcpy(&v, b + at, 4);
        return true;
    };
    u32 chunks = 0;
    if (!b || size < 36 || 0 != memcmp(b, "DXBC", 4) || !rd32(28, chunks) || chunks > 64)
        return false;
    for (u32 ci = 0; ci < chunks; ++ci)
    {
        u32 off = 0, csize = 0;
        if (!rd32(32 + size_t(ci) * 4, off) || !rd32(size_t(off) + 4, csize) || size_t(off) + 8 + csize > size)
            return false;
        const char* tag = reinterpret_cast<const char*>(b + off);
        const u8* c = b + off + 8;
        bool is_in = false;
        size_t stride = 24;
        bool has_stream = false;
        if (0 == memcmp(tag, "ISGN", 4))
            is_in = true;
        else if (0 == memcmp(tag, "OSGN", 4))
            is_in = false;
        else if (0 == memcmp(tag, "ISG1", 4))
        {
            is_in = true;
            stride = 32;
            has_stream = true;
        }
        else if (0 == memcmp(tag, "OSG1", 4))
        {
            stride = 32;
            has_stream = true;
        }
        else if (0 == memcmp(tag, "OSG5", 4))
        {
            stride = 28;
            has_stream = true;
        }
        else
            continue;
        if (csize < 8)
            return false;
        u32 n = 0;
        memcpy(&n, c, 4);
        if (n > 256 || 8 + size_t(n) * stride > csize)
            return false;
        for (u32 i = 0; i < n; ++i)
        {
            const u8* e = c + 8 + size_t(i) * stride;
            u32 f[6] = {};
            const size_t words_read = has_stream ? 6 : 5;
            memcpy(f, e, words_read * 4);
            R5FxcElement el;
            u32 name_off;
            if (has_stream)
            {
                el.stream = f[0];
                name_off = f[1];
                el.index = f[2];
                el.sysval = f[3];
                el.reg = f[5];
            }
            else
            {
                name_off = f[0];
                el.index = f[1];
                el.sysval = f[2];
                el.reg = f[4];
            }
            el.mask = e[words_read * 4];
            el.rw = e[words_read * 4 + 1];
            if (name_off >= csize)
                return false;
            const char* name = reinterpret_cast<const char*>(c + name_off);
            size_t len = 0;
            while (name_off + len < csize && name[len])
                ++len;
            if (name_off + len >= csize)
                return false;
            el.semantic = UpperCase(name);
            (is_in ? out.in : out.out).push_back(std::move(el));
        }
    }
    return true; // a stage with no inputs or no outputs has empty chunks or none
}

void r5_fxc_serialise_signature(const R5FxcSignature& sig, xr_vector<u8>& out)
{
    out.clear();
    auto put32 = [&](u32 v) {
        const u8* p = reinterpret_cast<const u8*>(&v);
        out.insert(out.end(), p, p + 4);
    };
    auto put_list = [&](const xr_vector<R5FxcElement>& l) {
        put32(u32(l.size()));
        for (const R5FxcElement& e : l)
        {
            put32(u32(e.semantic.size()));
            out.insert(out.end(), e.semantic.begin(), e.semantic.end());
            put32(e.index);
            put32(e.reg);
            put32(e.sysval);
            put32(e.stream);
            put32(u32(e.mask) | (u32(e.rw) << 8));
        }
    };
    put_list(sig.in);
    put_list(sig.out);
}

bool r5_fxc_deserialise_signature(const u8* data, size_t size, R5FxcSignature& out)
{
    out = R5FxcSignature();
    size_t at = 0;
    auto get32 = [&](u32& v) {
        if (at + 4 > size)
            return false;
        memcpy(&v, data + at, 4);
        at += 4;
        return true;
    };
    auto get_list = [&](xr_vector<R5FxcElement>& l) {
        u32 n;
        if (!get32(n) || n > 256)
            return false;
        for (u32 i = 0; i < n; ++i)
        {
            R5FxcElement e;
            u32 len, rwm;
            if (!get32(len) || len > 64 || at + len > size)
                return false;
            e.semantic.assign(reinterpret_cast<const char*>(data + at), len);
            at += len;
            if (!get32(e.index) || !get32(e.reg) || !get32(e.sysval) || !get32(e.stream) || !get32(rwm))
                return false;
            e.mask = u8(rwm & 0xFF);
            e.rw = u8((rwm >> 8) & 0xFF);
            l.push_back(std::move(e));
        }
        return true;
    };
    return get_list(out.in) && get_list(out.out) && at == size;
}

// ---- d3dcompiler_47

namespace
{
// d3dcommon.h's ID3DInclude / D3D_SHADER_MACRO / ID3DBlob by layout. The header is not included: the
// engine's own D3D alias headers (xrD3DDefs.h) name some of the same enums, and nothing here links against
// d3dcompiler.
struct R5FxcMacro
{
    LPCSTR Name;
    LPCSTR Definition;
};

struct R5FxcIncludeIface
{
    virtual HRESULT STDMETHODCALLTYPE Open(int include_type, LPCSTR name, LPCVOID parent, LPCVOID* data,
                                           UINT* bytes) = 0;
    virtual HRESULT STDMETHODCALLTYPE Close(LPCVOID data) = 0;
};

struct R5FxcBlob : public IUnknown
{
    virtual LPVOID STDMETHODCALLTYPE GetBufferPointer() = 0;
    virtual SIZE_T STDMETHODCALLTYPE GetBufferSize() = 0;
};

typedef HRESULT(WINAPI* PFN_R5_D3DCOMPILE)(LPCVOID, SIZE_T, LPCSTR, const R5FxcMacro*, R5FxcIncludeIface*, LPCSTR,
                                           LPCSTR, UINT, UINT, R5FxcBlob**, R5FxcBlob**);
PFN_R5_D3DCOMPILE s_d3dcompile = nullptr;
uint64_t s_fxc_identity = 0;
std::once_flag s_fxc_once;

void LoadFxc()
{
    HMODULE m = ::LoadLibraryW(L"d3dcompiler_47.dll");
    if (!m)
        return;
    PFN_R5_D3DCOMPILE fn = reinterpret_cast<PFN_R5_D3DCOMPILE>(::GetProcAddress(m, "D3DCompile"));
    if (!fn)
    {
        ::FreeLibrary(m);
        return;
    }
    // The compiler's build identity from its PE headers. The headers sit in the first region of the mapped
    // image: read them only when e_lfanew leaves the NT headers inside that region, else the identity
    // stays 1.
    uint64_t id = 1;
    MEMORY_BASIC_INFORMATION mbi;
    const IMAGE_DOS_HEADER* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(m);
    if (::VirtualQuery(m, &mbi, sizeof(mbi)) && IMAGE_DOS_SIGNATURE == dos->e_magic &&
        dos->e_lfanew >= LONG(sizeof(IMAGE_DOS_HEADER)) &&
        size_t(dos->e_lfanew) + sizeof(IMAGE_NT_HEADERS) <= mbi.RegionSize)
    {
        const IMAGE_NT_HEADERS* nt =
            reinterpret_cast<const IMAGE_NT_HEADERS*>(reinterpret_cast<const u8*>(m) + dos->e_lfanew);
        if (IMAGE_NT_SIGNATURE == nt->Signature)
            id = (uint64_t(nt->FileHeader.TimeDateStamp) << 32) | uint64_t(nt->OptionalHeader.SizeOfImage);
    }
    s_fxc_identity = id;
    s_d3dcompile = fn;
}

// What the includer resolves an include name by: the same file whatever the case or slash direction, and
// (as in R4's `includer` class, r4.cpp) whatever file included it.
xr_string NormalizeIncludeName(const char* name)
{
    xr_string key = name ? name : "";
    for (char& c : key)
    {
        if ('\\' == c)
            c = '/';
        else if (c >= 'A' && c <= 'Z')
            c = char(c - 'A' + 'a');
    }
    return key;
}

// R4's includer (class `includer` in r4.cpp), over a caller-supplied file source. A header included from
// several places is read and hashed once per compile and recorded in the closure once; every later Open
// hands FXC the same buffer, which lives until the includer does.
class FxcIncluder final : public R5FxcIncludeIface
{
public:
    FxcIncluder(R5FxcIncludeSource& src, xr_vector<std::pair<xr_string, uint64_t>>& closure)
        : m_src(src), m_closure(closure)
    {
    }

    HRESULT STDMETHODCALLTYPE Open(int, LPCSTR name, LPCVOID, LPCVOID* data, UINT* bytes) override
    {
        const xr_string key = NormalizeIncludeName(name);
        auto it = m_files.find(key);
        if (it == m_files.end())
        {
            xr_vector<char> file;
            if (!m_src.Read(name, file))
                return E_FAIL;
            const uint64_t hash = r5_fxc_hash(R5_FXC_HASH_SEED, file.data(), file.size());
            file.push_back(0); // NUL-terminated, as every buffer handed to FXC has been
            m_closure.emplace_back(xr_string(name), hash);
            it = m_files.emplace(key, std::move(file)).first;
        }
        *data = it->second.data();
        *bytes = UINT(it->second.size() - 1);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Close(LPCVOID) override { return S_OK; }

private:
    R5FxcIncludeSource& m_src;
    xr_vector<std::pair<xr_string, uint64_t>>& m_closure;
    std::map<xr_string, xr_vector<char>> m_files; // node-based: the buffers FXC holds never move
};
} // namespace

bool r5_fxc_available()
{
    std::call_once(s_fxc_once, LoadFxc);
    return nullptr != s_d3dcompile;
}

uint64_t r5_fxc_compiler_identity()
{
    return r5_fxc_available() ? s_fxc_identity : 0;
}

bool r5_fxc_compile_signature(const char* source, size_t source_len, const char* entry, const char* profile,
                              const R5FxcDefines& defines, R5FxcIncludeSource& includes, R5FxcSignature& sig,
                              xr_vector<std::pair<xr_string, uint64_t>>& closure, xr_string& err)
{
    sig = R5FxcSignature();
    closure.clear();
    err.clear();
    if (!r5_fxc_available())
    {
        err = "d3dcompiler_47.dll is not available";
        return false;
    }
    xr_vector<R5FxcMacro> macros;
    macros.reserve(defines.size() + 1);
    for (const auto& d : defines)
    {
        R5FxcMacro m;
        m.Name = d.first.c_str();
        m.Definition = d.second.c_str();
        macros.push_back(m);
    }
    macros.push_back(R5FxcMacro{nullptr, nullptr});

    FxcIncluder includer(includes, closure);
    R5FxcBlob* code = nullptr;
    R5FxcBlob* errors = nullptr;
    constexpr UINT k_pack_matrix_row_major = 1u << 3; // D3DCOMPILE_PACK_MATRIX_ROW_MAJOR, what the D3D11 renderer passes
    const HRESULT hr = s_d3dcompile(source, source_len, "", macros.data(), &includer, entry, profile,
                                    k_pack_matrix_row_major, 0, &code, &errors);
    if (errors)
    {
        if (FAILED(hr))
            err.assign(static_cast<const char*>(errors->GetBufferPointer()), errors->GetBufferSize());
        errors->Release();
    }
    if (FAILED(hr) || !code)
    {
        if (code)
            code->Release();
        if (err.empty())
        {
            char buf[48];
            snprintf(buf, sizeof(buf), "D3DCompile failed 0x%08X", unsigned(hr));
            err = buf;
        }
        return false;
    }
    const bool parsed = r5_fxc_parse_signature(code->GetBufferPointer(), code->GetBufferSize(), sig);
    code->Release();
    if (!parsed)
        err = "FXC blob has no readable signature";
    return parsed;
}

// ---- the link itself

u32 r5_iface_fxc_gate(const R5StageIface& producer, const R5StageIface& ps)
{
    if (!producer.modelled || !ps.modelled || ps.vars.empty())
        return 0;
    xr_vector<Slot> pslots, vslots;
    if (!BuildSlots(producer, vslots) || !BuildSlots(ps, pslots))
        return 0;
    for (const R5IfaceVar& v : producer.vars)
        if (v.semantic.empty())
            return 0;

    // Only inputs narrower than a register can share one with a neighbour.
    u32 narrow = 0;
    for (const R5IfaceVar& v : ps.vars)
        if (v.width >= 1 && v.width <= 3 && !v.aggregate)
            ++narrow;

    u32 gate = 0;
    for (const R5IfaceVar& v : ps.vars)
    {
        if (v.semantic.empty())
            return (gate & R5_GATE_SLOT) ? gate : 0;
        bool matched = true;
        for (u32 r = 0; r < v.slots; ++r)
        {
            const u32 loc = v.location + r;
            if (loc >= vslots.size() || !vslots[loc].var || !SameSemanticSlot(pslots[loc], vslots[loc]))
            {
                gate |= R5_GATE_SLOT;
                matched = false;
            }
        }
        if (!matched)
            continue;
        // Same element on both sides: do the two compilers still count the
        // registers in front of it, and pack it beside its neighbours, alike?
        const R5IfaceVar& pv = *vslots[v.location].var;
        if (pv.builtins_before != v.builtins_before)
            gate |= R5_GATE_BUILTIN;
        if (pv.interp != v.interp && narrow >= 2 && v.width >= 1 && v.width <= 3 && !v.aggregate)
            gate |= R5_GATE_INTERP;
    }
    return gate;
}

xr_string r5_iface_gate_describe(u32 gate)
{
    xr_string text;
    auto add = [&](u32 bit, const char* name) {
        if (!(gate & bit))
            return;
        if (!text.empty())
            text += '+';
        text += name;
    };
    add(R5_GATE_SLOT, "slot");
    add(R5_GATE_BUILTIN, "builtin-order");
    add(R5_GATE_INTERP, "interpolation");
    return text;
}

bool r5_iface_needs_fxc(const R5StageIface& producer, const R5StageIface& ps)
{
    return 0 != r5_iface_fxc_gate(producer, ps);
}

void r5_fxc_plan_link(const R5StageIface& producer, const R5StageIface& ps, const R5FxcSignature& producer_sig,
                      const R5FxcSignature& ps_sig, R5LinkPlan& plan)
{
    plan = R5LinkPlan();
    if (!producer.modelled || !ps.modelled)
        return;
    plan.gate = r5_iface_fxc_gate(producer, ps);
    xr_vector<Slot> vslots;
    if (!BuildSlots(producer, vslots))
        return;
    const FxcRegisterMap regs(producer_sig);

    struct Tentative
    {
        const R5IfaceVar* var;
        u32 to;
        xr_string source;
        bool alive;
    };
    xr_vector<Tentative> tent;

    // An input that has no producer Location to move to (nothing FXC links it to is a producer user
    // output) or that FXC never reads. It stays put and blocks any move that wants its Location, unless it
    // is parked: given a Location no producer output uses, where the zero-fill makes it read 0. Only a
    // zero-fill candidate can be parked, and only when the producer's outputs are all plain Locations
    // below 32 (else the module is never zero-filled and a parked input would read an unwritten
    // Location).
    struct Parkable
    {
        const R5IfaceVar* var;
        xr_string source;     // what the rewrite lists as the element it reads
        xr_string unresolved; // reported when it is not parked; empty = nothing to report
        u32 to;
        bool parked;
    };
    xr_vector<Parkable> parkable;
    bool producer_fillable = true;
    for (const R5IfaceVar& v : producer.vars)
        if (v.aggregate || v.location >= 32)
            producer_fillable = false;

    auto note = [&](const R5IfaceVar& v, const char* why) {
        char buf[192];
        snprintf(buf, sizeof(buf), "%s Location %u: %s", KeyName(v.semantic, v.sem_index).c_str(), v.location, why);
        plan.unresolved.push_back(buf);
    };

    for (const R5IfaceVar& v : ps.vars)
    {
        if (0 == v.width || v.aggregate || v.semantic.empty() || 0 != v.component)
            continue;
        const R5FxcElement* x = FindFxc(ps_sig.in, v.semantic, v.sem_index);
        if (!x || x->sysval || StartsWithSV(x->semantic))
            continue;
        const u32 consumed = x->mask & x->rw & 15u;
        if (!consumed)
        {
            if (v.fillable && producer_fillable)
                parkable.push_back(Parkable{&v, "(parked: FXC never reads it)", xr_string(), 0, false});
            continue;
        }
        u32 bits[4], nbits;
        BitsOf(x->mask, bits, nbits);
        if (nbits != v.width)
        {
            note(v, "FXC and DXC disagree on the input width");
            continue;
        }

        const R5FxcElement* source = nullptr;
        const R5FxcElement* system_value = nullptr; // the producer SV_* element FXC feeds a component from
        u32 highest = 0;
        bool consistent = true;
        for (u32 k = 0; k < nbits; ++k)
        {
            if (!((consumed >> bits[k]) & 1u))
                continue;
            const FxcSource s = regs.Get(x->reg, bits[k]);
            // A register no producer element covers, or the position slot, is DX11 reading nothing
            // meaningful. An element the producer declares but never writes is followed anyway: its data
            // is undefined on D3D11 too, but the input still has to sit on that element's Location, or it
            // would take a neighbour's (the GAMMA tree branch pair shifts VEL_CURRENT, VEL_PREVIOUS and
            // SSS_EXTRA together).
            if (FxcSource::SystemValue == s.state && !system_value)
                system_value = s.element;
            if (FxcSource::Written != s.state && FxcSource::Unwritten != s.state)
                continue;
            if (s.k != k || (source && source != s.element))
            {
                consistent = false;
                break;
            }
            source = s.element;
            highest = std::max(highest, k + 1);
        }
        if (!consistent)
        {
            note(v, "components come from more than one producer element or from shifted components");
            continue;
        }
        if (!source)
        {
            // Every consumed component comes from a producer system value (the PS omits or reorders
            // SV_Position, so its first register is the producer's position register): no Location
            // carries that.
            if (system_value)
            {
                char text[96];
                snprintf(text, sizeof(text), "FXC feeds it from the producer's %s, which has no Location",
                         KeyName(system_value->semantic, system_value->index).c_str());
                if (v.fillable && producer_fillable)
                    parkable.push_back(Parkable{&v, "(parked: " + KeyName(system_value->semantic, system_value->index) +
                                                        " has no Location)",
                                                xr_string(text), 0, false});
                else
                    note(v, text);
            }
            continue;
        }

        // The producer's DXC Location for that element.
        const Slot* hit = nullptr;
        u32 hit_loc = 0;
        for (u32 loc = 0; loc < vslots.size(); ++loc)
        {
            const Slot& s = vslots[loc];
            if (s.var && s.var->semantic == source->semantic && s.var->sem_index + s.offset == source->index)
            {
                hit = &s;
                hit_loc = loc;
                break;
            }
        }
        if (!hit)
        {
            note(v, "the producing element is not in the DXC module");
            continue;
        }
        if (0 == hit->var->width || hit->var->base != v.base || hit->var->width < highest || 0 != hit->var->component)
        {
            note(v, "the producing element is not a compatible 32-bit scalar/vector");
            continue;
        }
        if (hit_loc == v.location)
            continue;
        tent.push_back(Tentative{&v, hit_loc, KeyName(source->semantic, source->index), true});
    }

    // Final Locations must be unique. Where a move lands on an input that has nowhere to go itself, that
    // input is parked at a free Location (below 32, none of the producer's); every other collision drops
    // the moves that take part in it, until none does.

    auto mover_of = [&](const R5IfaceVar* v) -> Tentative* {
        for (Tentative& t : tent)
            if (t.alive && t.var == v)
                return &t;
        return nullptr;
    };
    auto parkable_of = [&](const R5IfaceVar* v) -> Parkable* {
        for (Parkable& p : parkable)
            if (!p.parked && p.var == v)
                return &p;
        return nullptr;
    };
    for (bool changed = true; changed;)
    {
        changed = false;
        xr_vector<std::pair<u32, const R5IfaceVar*>> occupied;
        u32 taken = 0; // Locations below 32 some pixel input holds or the producer writes
        for (const R5IfaceVar& v : ps.vars)
        {
            u32 loc = v.location;
            for (const Tentative& t : tent)
                if (t.alive && t.var == &v)
                    loc = t.to;
            for (const Parkable& p : parkable)
                if (p.parked && p.var == &v)
                    loc = p.to;
            for (u32 r = 0; r < v.slots; ++r)
            {
                occupied.emplace_back(loc + r, &v);
                if (loc + r < 32)
                    taken |= 1u << (loc + r);
            }
        }
        for (u32 loc = 0; loc < 32 && loc < vslots.size(); ++loc)
            if (vslots[loc].var)
                taken |= 1u << loc;
        std::sort(occupied.begin(), occupied.end(),
                  [](const std::pair<u32, const R5IfaceVar*>& a, const std::pair<u32, const R5IfaceVar*>& b) {
                      return a.first < b.first;
                  });
        for (size_t i = 1; i < occupied.size(); ++i)
        {
            if (occupied[i].first != occupied[i - 1].first || occupied[i].second == occupied[i - 1].second)
                continue;
            const R5IfaceVar* a = occupied[i - 1].second;
            const R5IfaceVar* b = occupied[i].second;
            Parkable* yields = nullptr; // the stationary input a mover is landing on
            if (mover_of(a) && !mover_of(b))
                yields = parkable_of(b);
            else if (mover_of(b) && !mover_of(a))
                yields = parkable_of(a);
            bool no_free_location = false;
            if (yields)
            {
                u32 free_loc = 0;
                while (free_loc < 32 && ((taken >> free_loc) & 1u))
                    ++free_loc;
                if (free_loc < 32)
                {
                    yields->to = free_loc;
                    yields->parked = true;
                    changed = true;
                    break; // the occupancy is stale now
                }
                no_free_location = true;
            }
            for (Tentative& t : tent)
                if (t.alive && (t.var == a || t.var == b))
                {
                    t.alive = false;
                    note(*t.var, no_free_location ? "moving it would put two inputs on one Location and no free "
                                                    "Location below 32 is left to park the other"
                                                  : "moving it would put two inputs on one Location");
                    changed = true;
                }
        }
    }

    // What stayed unresolved and unparked is reported.
    for (const Parkable& p : parkable)
        if (!p.parked && !p.unresolved.empty())
            note(*p.var, p.unresolved.c_str());

    uint64_t digest = R5_FXC_HASH_SEED;
    auto add_rewrite = [&](const R5IfaceVar& v, u32 to, const xr_string& source) {
        R5LocationRewrite rw;
        rw.id = v.id;
        rw.from = v.location;
        rw.to = to;
        rw.semantic = KeyName(v.semantic, v.sem_index);
        rw.source = source;
        const u32 pair[2] = {rw.id, rw.to};
        digest = r5_fxc_hash(digest, pair, sizeof(pair));
        plan.rewrites.push_back(std::move(rw));
    };
    for (const Tentative& t : tent)
        if (t.alive)
            add_rewrite(*t.var, t.to, t.source);
    for (const Parkable& p : parkable)
        if (p.parked)
            add_rewrite(*p.var, p.to, p.source);
    plan.digest = plan.rewrites.empty() ? 0 : digest;
}

bool r5_spirv_retarget_inputs(const u32* words, size_t count, const xr_vector<R5LocationRewrite>& rewrites,
                              xr_vector<u32>& out)
{
    if (rewrites.empty() || !words || count < k_header_words || k_spv_magic != words[0])
        return false;
    xr_vector<u32> result;
    result.assign(words, words + count);
    size_t applied = 0;
    for (size_t i = k_header_words; i < count;)
    {
        const u32 op = words[i] & 0xFFFFu;
        const u32 n = words[i] >> 16;
        if (0 == n || n > count - i)
            return false;
        if (k_op_function == op)
            break;
        if (k_op_decorate == op && n >= 4 && k_dec_location == words[i + 2])
            for (const R5LocationRewrite& rw : rewrites)
                if (rw.id == words[i + 1])
                {
                    if (words[i + 3] != rw.from)
                        return false;
                    result[i + 3] = rw.to;
                    ++applied;
                }
        i += n;
    }
    if (applied != rewrites.size())
        return false;
    out.swap(result);
    return true;
}

void r5_fxc_compare(const R5StageIface& producer, const R5StageIface& ps, const R5FxcSignature& producer_sig,
                    const R5FxcSignature& ps_sig, const xr_vector<R5LocationRewrite>* rewrites, R5LinkStats& stats,
                    xr_vector<xr_string>* detail)
{
    stats = R5LinkStats();
    xr_vector<Slot> vslots;
    if (!BuildSlots(producer, vslots))
        return;
    const FxcRegisterMap regs(producer_sig);

    for (const R5FxcElement& x : ps_sig.in)
    {
        if (0 != x.stream || x.sysval || StartsWithSV(x.semantic))
            continue;
        const u32 consumed = x.mask & x.rw & 15u;
        if (!consumed)
            continue;
        // The DXC variable that carries this element (an array variable carries
        // several consecutive indices).
        const R5IfaceVar* pv = nullptr;
        u32 offset = 0;
        for (const R5IfaceVar& v : ps.vars)
            if (v.semantic == x.semantic && x.index >= v.sem_index && x.index < v.sem_index + v.slots)
            {
                pv = &v;
                offset = x.index - v.sem_index;
                break;
            }
        if (!pv)
            continue; // not in the DXC module (optimised away): nothing to compare
        u32 location = pv->location;
        if (rewrites)
            for (const R5LocationRewrite& rw : *rewrites)
                if (rw.id == pv->id)
                    location = rw.to;
        location += offset;
        const bool simple = 0 != pv->width && !pv->aggregate;

        u32 bits[4], nbits;
        BitsOf(x.mask, bits, nbits);
        for (u32 k = 0; k < nbits; ++k)
        {
            if (!((consumed >> bits[k]) & 1u))
                continue;
            const FxcSource dx = regs.Get(x.reg, bits[k]);

            // R5's source: the producer variable at the Location, or the zero
            // the fill/pad rules put there, or nothing (spec-invalid).
            enum
            {
                R5_Value,
                R5_Zero,
                R5_Invalid
            } r5 = R5_Invalid;
            const Slot* up = location < vslots.size() && vslots[location].var ? &vslots[location] : nullptr;
            bool r5_unwritten = false;
            xr_string r5_sem;
            u32 r5_index = 0;
            if (!up)
                r5 = simple ? R5_Zero : R5_Invalid;
            else if (k >= up->var->width)
                r5 = (simple && 0 != up->var->width && !up->var->aggregate) ? R5_Zero : R5_Invalid;
            else
            {
                r5 = R5_Value;
                r5_sem = up->var->semantic;
                r5_index = up->var->sem_index + up->offset;
                const R5FxcElement* pe = FindFxc(producer_sig.out, r5_sem, r5_index);
                if (pe)
                {
                    u32 pbits[4], pn;
                    BitsOf(pe->mask, pbits, pn);
                    if (k < pn && 0 == (((pe->mask & ~pe->rw & 15u) >> pbits[k]) & 1u))
                        r5_unwritten = true;
                }
            }

            // FxcLinkage's classes
            const char* cls;
            if (R5_Invalid == r5)
            {
                cls = "c";
                ++stats.c;
            }
            else if (FxcSource::Written != dx.state)
            {
                cls = "b";
                ++stats.b;
            }
            else if (R5_Value == r5 && dx.element->semantic == r5_sem && dx.element->index == r5_index && dx.k == k)
            {
                cls = "ok";
                ++stats.ok;
            }
            else if (R5_Zero == r5)
            {
                cls = "a2";
                ++stats.a2;
            }
            else if (r5_unwritten)
            {
                cls = "a1u";
                ++stats.a1u;
            }
            else
            {
                cls = "a1";
                ++stats.a1;
            }
            if (detail && 'o' != cls[0] && 'b' != cls[0])
            {
                xr_string line = cls;
                line += " ";
                line += KeyName(x.semantic, x.index);
                line += ".";
                line += "xyzw"[bits[k]];
                line += ": DX11 ";
                if (FxcSource::Written == dx.state)
                    line += KeyName(dx.element->semantic, dx.element->index) + "." + "xyzw"[dx.k];
                else
                    line += "unwritten";
                line += ", R5 ";
                if (R5_Value == r5)
                    line += KeyName(r5_sem, r5_index) + "." + "xyzw"[k];
                else
                    line += R5_Zero == r5 ? "zero" : "nothing";
                detail->push_back(line);
            }
        }
    }
}
