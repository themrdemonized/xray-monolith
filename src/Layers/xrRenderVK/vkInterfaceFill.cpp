// vkInterfaceFill.cpp : see vkInterfaceFill.h.
//
// Also compiled by src/utils/r5_shader_validator (R5_STANDALONE_VALIDATOR): its
// own stdafx.h stands in for the engine's, so this file needs no conditional.

#include "stdafx.h"
#include "vkInterfaceFill.h"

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
constexpr u32 k_op_load = 61;
constexpr u32 k_op_decorate = 71;
constexpr u32 k_op_member_decorate = 72, k_op_decoration_group = 73, k_op_group_decorate = 74,
              k_op_group_member_decorate = 75, k_op_decorate_id = 332, k_op_decorate_string = 5632,
              k_op_member_decorate_string = 5633;

constexpr u32 k_dec_builtin = 11;
constexpr u32 k_dec_invariant = 18;
constexpr u32 k_builtin_position = 0;
constexpr u32 k_dec_no_perspective = 13, k_dec_flat = 14, k_dec_patch = 15, k_dec_centroid = 16, k_dec_sample = 17;
constexpr u32 k_dec_location = 30, k_dec_component = 31, k_dec_index = 32;

constexpr u32 k_sc_input = 1, k_sc_output = 3, k_sc_private = 6;
constexpr u32 k_model_vertex = 0, k_model_tess_eval = 2, k_model_geometry = 3, k_model_fragment = 4;

constexpr u32 k_no_location = ~0u;

struct Variable
{
    size_t at;  // word index of the OpVariable
    u32 type;   // result type id (a pointer type)
    u32 id;
    u32 storage;
};

// What the rewriting and the interface queries need from one pass over the
// stream. Id-indexed tables are sized by the module's bound; every id read
// from the stream is range-checked before it indexes one.
struct Scan
{
    u32 bound = 0;
    u32 version = 0;
    u32 exec_model = ~0u; // first OpEntryPoint's execution model
    size_t first_function = 0;
    xr_vector<unsigned char> scalar_or_vector; // [type id]
    xr_vector<u32> pointee;                    // [pointer type id] -> pointee type id (0 = not a pointer)
    xr_vector<u32> location;                   // [id] -> Location decoration, k_no_location when none
    xr_vector<unsigned char> builtin;          // [id] -> BuiltIn-decorated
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
    s.builtin.assign(s.bound, 0);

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
                s.scalar_or_vector[words[i + 1]] = 1;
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

// TRUE for an opcode none of whose operands is a pointer id, so an id equal to
// an Input variable's can only be a coincidence of a literal (a shuffle index,
// an image-operand mask, an extended-instruction number...) and is not a use.
// Taken from the SPIR-V instruction list (spirv.core.grammar.json); the ranges
// skip the opcode numbers the grammar leaves unassigned (153, 192, 193, 206),
// so a SPIR-V revision that assigns one cannot silently join the list. The
// pointer-taking ops are
// deliberately absent: OpExtInst (InterpolateAt*), OpCopyMemory*, OpAccessChain
// and the other pointer derivations (65-70, 83), OpFunctionCall, OpSelect,
// OpPhi, OpStore, OpImageTexelPointer, the pointer conversions (117, 120-124),
// OpReturnValue, atomics, OpSpecConstantOp, decoration groups, and every
// opcode this list has never heard of. An op outside the list is scanned
// operand by operand, so an unknown op can only cost a fill, never break one.
bool IsPointerFreeOp(u32 op)
{
    return op <= 8 || op == 10 || op == 11 || (op >= 14 && op <= 17) || (op >= 19 && op <= 39) ||
        (op >= 41 && op <= 46) || (op >= 48 && op <= 51) || (op >= 54 && op <= 56) || op == 71 || op == 72 ||
        (op >= 77 && op <= 82) || op == 84 || (op >= 86 && op <= 107) || (op >= 109 && op <= 116) || op == 118 ||
        op == 119 || (op >= 126 && op <= 152) || (op >= 154 && op <= 168) || (op >= 170 && op <= 191) ||
        (op >= 194 && op <= 205) || (op >= 207 && op <= 215) || op == 224 || op == 225 ||
        (op >= 246 && op <= 253) || op == 255 || op == 317 || op == 5632 || op == 5633;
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

    // The variable may be used as the pointer of an OpLoad and named by
    // decorations, names and the entry point's interface - nothing else. Any
    // other use (an OpExtInst InterpolateAt* interpolant, which must stay
    // Input storage class; an access chain, copy, select, phi or call, whose
    // result type or operand type names the storage class) is not rewritable.
    // Rather than list the offending ops, every instruction that is neither
    // an OpLoad nor IsPointerFreeOp has its operand words matched against the
    // candidates; operand words only, so the literal words of the ops that
    // carry some (OpExtInst's instruction number, OpVariable's storage class)
    // are skipped.
    for (size_t i = k_header_words; i < count;)
    {
        const u32 op = words[i] & 0xFFFFu;
        const u32 n = words[i] >> 16;
        if (k_op_load != op && !IsPointerFreeOp(op))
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
} // namespace

u32 r5_spirv_vertex_output_locations(const u32* words, size_t count)
{
    Scan s;
    if (!ScanModule(words, count, s) || k_model_vertex != s.exec_model)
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

u32 r5_spirv_fragment_fill_candidates(const u32* words, size_t count)
{
    Scan s;
    if (!ScanModule(words, count, s) || k_model_fragment != s.exec_model)
        return 0;
    xr_vector<u32> ids(s.bound, k_no_location);
    return FillCandidates(words, count, s, ids);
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
        else if (k_op_entry_point == op && s.version < k_version_1_4)
        {
            // OpEntryPoint <model> <id> <name...> <interface ids...>: below 1.4
            // the interface lists Input and Output variables only.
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
        }
        else if (k_op_variable == op && n >= 4 && i < s.first_function && words[i + 2] < s.bound &&
                 target[words[i + 2]] && k_sc_input == words[i + 3])
        {
            const u32 pointee = s.pointee[words[i + 1]];
            const u32 ptr_id = next_id++;
            const u32 null_id = next_id++;
            // OpTypePointer Private <T>; OpConstantNull <T>; the variable with
            // that constant as its initialiser. T is declared before the Input
            // pointer type that named it, so all three are in order here.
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

namespace
{
// Instructions of the annotation section: the decorations, which the module
// layout keeps contiguous between the debug instructions and the types.
bool IsAnnotationOp(u32 op)
{
    return k_op_decorate == op || k_op_member_decorate == op || k_op_decoration_group == op ||
           k_op_group_decorate == op || k_op_group_member_decorate == op || k_op_decorate_id == op ||
           k_op_decorate_string == op || k_op_member_decorate_string == op;
}
} // namespace

bool r5_spirv_invariant_position(const u32* words, size_t count, xr_vector<u32>& out)
{
    if (!words || count < k_header_words || k_spv_magic != words[0])
        return false;
    const u32 bound = words[3];
    if (0 == bound || bound > k_max_bound)
        return false;

    constexpr unsigned char f_position = 1, f_invariant = 2, f_output_var = 4;
    xr_vector<unsigned char> flags(bound, 0);
    bool any_entry = false;
    bool all_eligible = true;
    size_t insert_at = 0; // word index just past the last annotation instruction

    // Annotations and global variables both precede the first OpFunction, so
    // the walk stops there; the tail is copied verbatim.
    for (size_t i = k_header_words; i < count;)
    {
        const u32 op = words[i] & 0xFFFFu;
        const u32 n = words[i] >> 16;
        if (0 == n || n > count - i)
            return false;
        if (k_op_function == op)
            break;

        if (k_op_entry_point == op && n >= 2)
        {
            any_entry = true;
            const u32 model = words[i + 1];
            if (k_model_vertex != model && k_model_tess_eval != model && k_model_geometry != model)
                all_eligible = false;
        }
        else if (k_op_decorate == op && n >= 3 && words[i + 1] < bound)
        {
            if (n >= 4 && k_dec_builtin == words[i + 2] && k_builtin_position == words[i + 3])
                flags[words[i + 1]] |= f_position;
            else if (k_dec_invariant == words[i + 2])
                flags[words[i + 1]] |= f_invariant;
        }
        else if (k_op_variable == op && n >= 4 && words[i + 2] < bound && k_sc_output == words[i + 3])
            flags[words[i + 2]] |= f_output_var;

        if (IsAnnotationOp(op))
            insert_at = i + n;
        i += n;
    }
    if (!any_entry || !all_eligible || 0 == insert_at)
        return false;

    // Exactly Position + Output, no Invariant yet: the Input side of a
    // geometry/domain stage and an already-invariant variable stay as they are.
    xr_vector<u32> targets;
    for (u32 id = 1; id < bound; ++id)
        if ((f_position | f_output_var) == flags[id])
            targets.push_back(id);
    if (targets.empty())
        return false;

    xr_vector<u32> result;
    result.reserve(count + 3 * targets.size());
    result.assign(words, words + insert_at);
    for (const u32 id : targets)
    {
        result.push_back((3u << 16) | k_op_decorate);
        result.push_back(id);
        result.push_back(k_dec_invariant);
    }
    result.insert(result.end(), words + insert_at, words + count);
    out.swap(result);
    return true;
}

const char* r5_spirv_passes_build_stamp()
{
    return __DATE__ " " __TIME__;
}
