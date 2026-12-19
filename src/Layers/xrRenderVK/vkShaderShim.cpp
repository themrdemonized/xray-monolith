// vkShaderShim.cpp : pre-compile HLSL source transforms.
// Applied as text replacements before DXC compilation. Anchored conservatively.
// If no pattern matches, source passes through untouched. Never make a mod
// worse than stock DXC.
//
// Every rule works on tokens, not raw text: a per-character mask (see
// r5_code_mask) marks comments and string literals, and a rule only ever
// matches or rewrites characters the mask calls code. A "[unroll (4)]" or an
// "s_smap.Load(" that only appears in a comment is left alone.
//
// Also compiled by src/utils/r5_shader_validator (R5_STANDALONE_VALIDATOR),
// which has no engine, no xrCore and no Vulkan: its own stdafx.h stands in for
// the engine's, so this file needs no conditional around the include.

#include "stdafx.h"
#include <algorithm>
#include "vkShaderShim.h"

const char* CShaderShimVK::BuildStamp()
{
    return __DATE__ " " __TIME__;
}

static bool r5_is_ident_char(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

// Per-character classification. Comments and literals are both "not code" for
// every scan; they differ only in that a scan hopping over whitespace skips
// comment characters but stops at a literal (Rule 3 matches "pow2" itself).
static const char R5M_COMMENT = 0; // inside // or /* */ (delimiters included)
static const char R5M_CODE = 1;
static const char R5M_STRING = 2;  // inside "..." or '...' (delimiters included)

static inline bool r5_is_code(const xr_vector<char>& code, size_t i)
{
    return code[i] == R5M_CODE;
}

// Per-character mask over `src`. Lets a scan ignore a `main(` or `return` that
// only appears in a comment or a literal.
static xr_vector<char> r5_code_mask(const xr_string& src)
{
    xr_vector<char> code(src.size(), R5M_CODE);
    const size_t n = src.size();
    size_t i = 0;
    while (i < n)
    {
        const char c = src[i];
        if (c == '/' && i + 1 < n && src[i + 1] == '/')
        {
            while (i < n && src[i] != '\n')
                code[i++] = R5M_COMMENT;
        }
        else if (c == '/' && i + 1 < n && src[i + 1] == '*')
        {
            code[i++] = R5M_COMMENT;
            code[i++] = R5M_COMMENT;
            while (i < n && !(src[i] == '*' && i + 1 < n && src[i + 1] == '/'))
                code[i++] = R5M_COMMENT;
            if (i < n) // closing "*/"
            {
                code[i++] = R5M_COMMENT;
                code[i++] = R5M_COMMENT;
            }
        }
        else if (c == '"' || c == '\'')
        {
            code[i++] = R5M_STRING;
            while (i < n && src[i] != c && src[i] != '\n')
            {
                if (src[i] == '\\' && i + 1 < n)
                    code[i++] = R5M_STRING;
                code[i++] = R5M_STRING;
            }
            if (i < n && src[i] == c)
                code[i++] = R5M_STRING;
        }
        else
            ++i;
    }
    return code;
}

// The text being shimmed plus its code mask. The mask is built on first use
// and rebuilt after a rule edits the text, so a rule that finds nothing (the
// common case) costs a plain substring search and no mask.
class R5_ShimSource
{
public:
    explicit R5_ShimSource(xr_string& s) : text(s), m_valid(false) {}
    xr_string& text;

    const xr_vector<char>& code()
    {
        if (!m_valid)
        {
            m_mask = r5_code_mask(text);
            m_valid = true;
        }
        return m_mask;
    }
    // Call after every edit of `text`. Any reference returned by code() is stale.
    void changed() { m_valid = false; }

private:
    xr_vector<char> m_mask;
    bool m_valid;
};

// First index >= i (and < end) that is neither whitespace nor a comment.
static size_t r5_skip_ws(const xr_string& src, const xr_vector<char>& code, size_t i, size_t end = xr_string::npos)
{
    if (end > src.size())
        end = src.size();
    while (i < end && (code[i] == R5M_COMMENT || (code[i] == R5M_CODE && isspace((unsigned char)src[i]))))
        ++i;
    return i;
}

// Exclusive end of the last real token before `i`: steps back over whitespace
// and comments.
static size_t r5_skip_ws_back(const xr_string& src, const xr_vector<char>& code, size_t i)
{
    while (i > 0 && (code[i - 1] == R5M_COMMENT || (code[i - 1] == R5M_CODE && isspace((unsigned char)src[i - 1]))))
        --i;
    return i;
}

// TRUE when the whole word `word` starts at `p` in real code.
static bool r5_match_word(const xr_string& src, const xr_vector<char>& code, size_t p, const char* word)
{
    const size_t len = strlen(word);
    if (p + len > src.size() || !r5_is_code(code, p) || src.compare(p, len, word) != 0)
        return false;
    if (p > 0 && r5_is_ident_char(src[p - 1]))
        return false;
    return p + len >= src.size() || !r5_is_ident_char(src[p + len]);
}

// index of the ')' matching the '(' at `open`, or npos. Parentheses in
// comments / literals are ignored.
static size_t r5_match_paren(const xr_string& src, size_t open, const xr_vector<char>& code)
{
    int depth = 0;
    for (size_t i = open; i < src.size(); ++i)
    {
        if (!r5_is_code(code, i))
            continue;
        if (src[i] == '(')
            ++depth;
        else if (src[i] == ')')
        {
            --depth;
            if (depth == 0)
                return i;
        }
    }
    return xr_string::npos;
}

// Occurrences of the whole word `ident` in real code.
static u32 r5_count_ident(const xr_string& src, const xr_string& ident, const xr_vector<char>& code)
{
    u32 n = 0;
    size_t at = 0;
    while ((at = src.find(ident, at)) != xr_string::npos)
    {
        const size_t end = at + ident.size();
        const bool leftOk = (at == 0) || !r5_is_ident_char(src[at - 1]);
        const bool rightOk = (end >= src.size()) || !r5_is_ident_char(src[end]);
        if (leftOk && rightOk && r5_is_code(code, at))
            ++n;
        at = end;
    }
    return n;
}

// Locates "<entryPoint> (" as a whole word in real code, scanning from `from`.
// Returns the '(' index (npos when absent) and, through `entryAt`, the index of
// the entry-point identifier.
static size_t r5_find_entry_open(const xr_string& src, LPCSTR entryPoint, size_t& entryAt, const xr_vector<char>& code,
                                 size_t from = 0)
{
    size_t at = from;
    const size_t entryLen = strlen(entryPoint);
    while ((at = src.find(entryPoint, at)) != xr_string::npos)
    {
        if (!r5_is_code(code, at)) // inside a comment or literal
        {
            at += entryLen;
            continue;
        }
        const bool leftOk = (at == 0) || !r5_is_ident_char(src[at - 1]);
        const size_t p = r5_skip_ws(src, code, at + entryLen);
        if (leftOk && p < src.size() && src[p] == '(' && r5_is_code(code, p))
        {
            entryAt = at;
            return p;
        }
        at += entryLen;
    }
    return xr_string::npos;
}

// One replacement of src[begin, end) by `text`.
struct R5_Edit
{
    size_t begin;
    size_t end;
    xr_string text;
};

// Applies the edits in source order. An edit that starts inside an earlier
// one is dropped (a nested match); the caller's next pass finds it again on
// the rewritten text. Returns how many edits were applied.
static size_t r5_apply_edits(xr_string& src, xr_vector<R5_Edit>& edits)
{
    if (edits.empty())
        return 0;
    std::stable_sort(edits.begin(), edits.end(),
        [](const R5_Edit& a, const R5_Edit& b) { return a.begin < b.begin; });

    xr_string out;
    out.reserve(src.size() + 64);
    size_t cursor = 0;
    size_t applied = 0;
    for (const R5_Edit& e : edits)
    {
        if (e.begin < cursor)
            continue;
        out.append(src, cursor, e.begin - cursor);
        out.append(e.text);
        cursor = e.end;
        ++applied;
    }
    out.append(src, cursor, xr_string::npos);
    src.swap(out);
    return applied;
}

// ---------------------------------------------------------------------------
// Rule 1: Load offset rewrite
//   <obj>.Load(<coord>, int2(<ox>, <oy>)) -> <obj>.Load(<coord> + int3(<ox>, <oy>, 0))
//   A coordinate that is an int4(...)/uint4(...) constructor (Texture2DArray:
//   x, y, slice, mip) gets int4(<ox>, <oy>, 0, 0) instead - an int4 + int3 sum
//   is not legal HLSL.
//   Bit-identical: the offset is a plain integer add. DXC validates the
//   offset-must-be-immediate rule before loop unrolling, FXC after, so a
//   shadow-filter loop (shadow.h: s_smap.Load(uv, int2(col, row))) is rejected
//   by DXC and accepted by FXC.
//
//   Any object, not only s_smap: the guard is the call's shape. Exactly two
//   top-level arguments, the second one `int2(...)` and nothing else. That
//   shape is what makes it safe - Texture2DMS.Load(coord, sampleIdx) has no
//   int2 second argument and is never touched, a 3-argument form (status
//   out-parameter) is never touched, and an offset made only of integer
//   literals (ssao_hdao.ps: Load(int3(..), int2(1,0))) is already a legal
//   immediate for DXC and is left exactly as written.
//
//   A 4-component coordinate is recognised two ways: an int4(...)/uint4(...)
//   constructor, or a plain identifier whose nearest preceding declaration in
//   the file is a 4-wide scalar/vector type (`int4 uv = ...;`, a parameter).
//   An identifier with no visible declaration keeps the int3 offset.
//
//   The first argument is parenthesised only when it holds a top-level
//   operator that binds looser than '+' (?:, comparison, shift, bit ops),
//   so the common `uv` / `int3(..)` spelling comes out byte-identical to the
//   original rule.
//
//   The rewrite is bounded by the Load call's own closing paren. Nested loads
//   are handled by re-scanning the rewritten text.
// ---------------------------------------------------------------------------

// TRUE when [begin, end) holds a top-level operator weaker than binary '+'.
static bool r5_expr_needs_parens(const xr_string& src, const xr_vector<char>& code, size_t begin, size_t end)
{
    int depth = 0;
    for (size_t i = begin; i < end; ++i)
    {
        if (!r5_is_code(code, i))
            continue;
        const char c = src[i];
        if (c == '(' || c == '[' || c == '{')
            ++depth;
        else if (c == ')' || c == ']' || c == '}')
            --depth;
        else if (depth == 0 && (c == '?' || c == ':' || c == '<' || c == '>' || c == '=' || c == '&' ||
                                   c == '|' || c == '^'))
            return true;
    }
    return false;
}

// TRUE when every top-level, comma-separated component of src[begin, end) is a
// plain integer literal ("1", "-2", "0u").
static bool r5_components_all_int_literals(const xr_string& src, const xr_vector<char>& code, size_t begin, size_t end)
{
    size_t compBegin = begin;
    int depth = 0;
    for (size_t i = begin; i <= end; ++i)
    {
        if (i < end)
        {
            if (!r5_is_code(code, i))
            {
                // a comment/literal inside the offset: not a plain literal
                if (code[i] == R5M_STRING)
                    return false;
                continue;
            }
            const char c = src[i];
            if (c == '(' || c == '[' || c == '{') { ++depth; continue; }
            if (c == ')' || c == ']' || c == '}') { --depth; continue; }
            if (!(c == ',' && depth == 0))
                continue;
        }

        // component [compBegin, i)
        size_t s = r5_skip_ws(src, code, compBegin, i);
        size_t e = r5_skip_ws_back(src, code, i);
        if (s >= e)
            return false;
        if (src[s] == '+' || src[s] == '-')
            ++s;
        size_t digits = 0;
        while (s < e && src[s] >= '0' && src[s] <= '9')
        {
            ++s;
            ++digits;
        }
        if (digits == 0)
            return false;
        if (s < e && (src[s] == 'u' || src[s] == 'U'))
            ++s;
        if (s != e)
            return false;
        compBegin = i + 1;
    }
    return true;
}

// TRUE when src[begin, end) is exactly one int4(...) or uint4(...) constructor
// call. The coordinate's type is not visible in the text otherwise, so this is
// the only 4-component shape Rule 1 can recognise.
static bool r5_is_4comp_ctor(const xr_string& src, const xr_vector<char>& code, size_t begin, size_t end)
{
    const size_t s = r5_skip_ws(src, code, begin, end);
    const size_t e = r5_skip_ws_back(src, code, end);
    if (s >= e)
        return false;
    if (!r5_match_word(src, code, s, "int4") && !r5_match_word(src, code, s, "uint4"))
        return false;
    const size_t open = r5_skip_ws(src, code, s + 4, e);
    if (open >= e || src[open] != '(' || !r5_is_code(code, open))
        return false;
    const size_t close = r5_match_paren(src, open, code);
    return close != xr_string::npos && close + 1 == e;
}

// Component count of a scalar/vector type name ("float4" -> 4, "uint" -> 1),
// 0 when `t` is not one.
static u32 r5_numeric_type_width(const xr_string& t)
{
    static const char* const bases[] = {"float", "half", "int", "uint", "bool", "double", "min16float",
                                        "min10float", "min16int", "min12int", "min16uint", "dword"};
    for (const char* base : bases)
    {
        const size_t len = strlen(base);
        if (t.size() == len && t.compare(0, len, base) == 0)
            return 1;
        if (t.size() == len + 1 && t.compare(0, len, base) == 0 && t[len] >= '1' && t[len] <= '4')
            return u32(t[len] - '0');
    }
    return 0;
}

// TRUE when src[begin, end) is a single identifier whose nearest declaration
// before `useAt` ("<type> <ident>" followed by one of = ; , ) [ :) has a
// 4-component scalar/vector type. Scoping is not tracked: the closest
// preceding declaration wins, which is the in-scope one for any variable
// declared before use in the same function or parameter list.
static bool r5_is_4comp_variable(const xr_string& src, const xr_vector<char>& code, size_t begin, size_t end,
                                 size_t useAt)
{
    const size_t s = r5_skip_ws(src, code, begin, end);
    const size_t e = r5_skip_ws_back(src, code, end);
    if (s >= e)
        return false;
    for (size_t i = s; i < e; ++i)
        if (!r5_is_code(code, i) || !r5_is_ident_char(src[i]))
            return false;
    if (src[s] >= '0' && src[s] <= '9')
        return false;
    const xr_string ident = src.substr(s, e - s);

    u32 width = 0;
    size_t at = 0;
    while ((at = src.find(ident, at)) != xr_string::npos && at < useAt)
    {
        const size_t p = at;
        at += ident.size();
        if (!r5_match_word(src, code, p, ident.c_str()))
            continue;
        const size_t n = r5_skip_ws(src, code, p + ident.size());
        if (n >= src.size() || !r5_is_code(code, n))
            continue;
        const char nc = src[n];
        if (!(nc == '=' || nc == ';' || nc == ',' || nc == ')' || nc == '[' || nc == ':'))
            continue;
        if (nc == '=' && n + 1 < src.size() && src[n + 1] == '=')
            continue; // a comparison, not an initialiser
        const size_t te = r5_skip_ws_back(src, code, p);
        size_t ts = te;
        while (ts > 0 && r5_is_ident_char(src[ts - 1]) && r5_is_code(code, ts - 1))
            --ts;
        if (ts == te)
            continue;
        const u32 w = r5_numeric_type_width(src.substr(ts, te - ts));
        if (w)
            width = w;
    }
    return width == 4;
}

static bool apply_load_offset(R5_ShimSource& ss)
{
    xr_string& src = ss.text;
    if (src.find("Load") == xr_string::npos)
        return false;

    bool changedAny = false;
    for (u32 pass = 0; pass < 8; ++pass)
    {
        const xr_vector<char>& code = ss.code();
        xr_vector<R5_Edit> edits;
        size_t at = 0;
        while ((at = src.find("Load", at)) != xr_string::npos)
        {
            const size_t word = at;
            at += 4;
            if (!r5_is_code(code, word))
                continue;
            if (word + 4 < src.size() && r5_is_ident_char(src[word + 4]))
                continue; // LoadFoo

            // `<object>.Load`: a '.' before it, an identifier or ']' before that
            const size_t dotEnd = r5_skip_ws_back(src, code, word);
            if (dotEnd == 0 || src[dotEnd - 1] != '.' || !r5_is_code(code, dotEnd - 1))
                continue;
            const size_t objEnd = r5_skip_ws_back(src, code, dotEnd - 1);
            if (objEnd == 0 || !r5_is_code(code, objEnd - 1) ||
                !(r5_is_ident_char(src[objEnd - 1]) || src[objEnd - 1] == ']'))
                continue;

            const size_t open = r5_skip_ws(src, code, word + 4);
            if (open >= src.size() || src[open] != '(' || !r5_is_code(code, open))
                continue;
            const size_t close = r5_match_paren(src, open, code);
            if (close == xr_string::npos)
                continue;

            // exactly one top-level comma inside this call
            size_t comma = xr_string::npos;
            bool extraComma = false;
            int depth = 0;
            for (size_t i = open + 1; i < close; ++i)
            {
                if (!r5_is_code(code, i))
                    continue;
                const char c = src[i];
                if (c == '(' || c == '[' || c == '{')
                    ++depth;
                else if (c == ')' || c == ']' || c == '}')
                    --depth;
                else if (c == ',' && depth == 0)
                {
                    if (comma == xr_string::npos)
                        comma = i;
                    else
                    {
                        extraComma = true;
                        break;
                    }
                }
            }
            if (comma == xr_string::npos || extraComma)
                continue;

            // second argument must be exactly int2( ... )
            const size_t arg2 = r5_skip_ws(src, code, comma + 1, close);
            if (!r5_match_word(src, code, arg2, "int2"))
                continue;
            const size_t int2Open = r5_skip_ws(src, code, arg2 + 4, close);
            if (int2Open >= close || src[int2Open] != '(' || !r5_is_code(code, int2Open))
                continue;
            const size_t int2Close = r5_match_paren(src, int2Open, code);
            if (int2Close == xr_string::npos || int2Close >= close)
                continue;

            // nothing but whitespace/comments may follow the int2(...) inside the call
            if (r5_skip_ws(src, code, int2Close + 1, close) != close)
                continue;

            // literal offsets are already a legal immediate - leave them alone
            if (r5_components_all_int_literals(src, code, int2Open + 1, int2Close))
                continue;

            const xr_string int2Contents = src.substr(int2Open + 1, int2Close - int2Open - 1);

            const bool coord4 = r5_is_4comp_ctor(src, code, open + 1, comma) ||
                                r5_is_4comp_variable(src, code, open + 1, comma, open);

            R5_Edit e;
            e.end = close;
            if (r5_expr_needs_parens(src, code, open + 1, comma))
            {
                e.begin = open + 1;
                e.text = "(";
                e.text += src.substr(open + 1, comma - open - 1);
                e.text += ") + ";
            }
            else
            {
                e.begin = comma;
                e.text = " + ";
            }
            e.text += coord4 ? "int4(" : "int3(";
            e.text += int2Contents;
            e.text += coord4 ? ", 0, 0)" : ", 0)";
            edits.push_back(std::move(e));
        }

        const size_t total = edits.size();
        const size_t applied = r5_apply_edits(src, edits);
        if (applied == 0)
            break;
        ss.changed();
        changedAny = true;
        if (applied == total) // nothing was skipped as nested: no rescan needed
            break;
    }
    return changedAny;
}

// ---------------------------------------------------------------------------
// Rule 2: [unroll (expr)] -> [unroll]
//   FXC evaluates const expressions in attributes; DXC does not.
//   Token scan: '[' ws "unroll" ws '(' <balanced> ')' ws ']' in real code, so
//   "[unroll(4)]", "[unroll (SSFX_IL_QUALITY)]" and nested forms like
//   "[unroll (q_ssr_steps[SSFX_SSR_QUALITY])]" are all replaced whole, and a
//   commented-out attribute is not. "[unroll]" itself is not touched.
// ---------------------------------------------------------------------------
static bool apply_unroll_strip(R5_ShimSource& ss)
{
    xr_string& src = ss.text;
    if (src.find("unroll") == xr_string::npos)
        return false;

    const xr_vector<char>& code = ss.code();
    xr_vector<R5_Edit> edits;
    size_t at = 0;
    while ((at = src.find('[', at)) != xr_string::npos)
    {
        const size_t lb = at++;
        if (!r5_is_code(code, lb))
            continue;
        size_t p = r5_skip_ws(src, code, lb + 1);
        if (!r5_match_word(src, code, p, "unroll"))
            continue;
        p = r5_skip_ws(src, code, p + 6);
        if (p >= src.size() || src[p] != '(' || !r5_is_code(code, p))
            continue;
        const size_t close = r5_match_paren(src, p, code);
        if (close == xr_string::npos)
            continue;
        const size_t rb = r5_skip_ws(src, code, close + 1);
        if (rb >= src.size() || src[rb] != ']' || !r5_is_code(code, rb))
            continue;

        R5_Edit e;
        e.begin = lb;
        e.end = rb + 1;
        e.text = "[unroll]";
        edits.push_back(std::move(e));
        at = rb + 1;
    }

    if (r5_apply_edits(src, edits) == 0)
        return false;
    ss.changed();
    return true;
}

// ---------------------------------------------------------------------------
// Rule 3: [partitioning("pow2")] -> [partitioning("integer")]
//   DXC rejects pow2 partitioning for SPIR-V target. Every occurrence, any
//   whitespace between the tokens; only the literal is rewritten.
// ---------------------------------------------------------------------------
static bool apply_partitioning_fix(R5_ShimSource& ss)
{
    xr_string& src = ss.text;
    if (src.find("pow2") == xr_string::npos)
        return false;

    static const char literal[] = "\"pow2\"";
    const size_t literalLen = sizeof(literal) - 1;

    const xr_vector<char>& code = ss.code();
    xr_vector<R5_Edit> edits;
    size_t at = 0;
    while ((at = src.find('[', at)) != xr_string::npos)
    {
        const size_t lb = at++;
        if (!r5_is_code(code, lb))
            continue;
        size_t p = r5_skip_ws(src, code, lb + 1);
        if (!r5_match_word(src, code, p, "partitioning"))
            continue;
        p = r5_skip_ws(src, code, p + 12);
        if (p >= src.size() || src[p] != '(' || !r5_is_code(code, p))
            continue;
        p = r5_skip_ws(src, code, p + 1);
        if (p + literalLen > src.size() || code[p] != R5M_STRING || src.compare(p, literalLen, literal) != 0)
            continue;
        const size_t literalAt = p;
        p = r5_skip_ws(src, code, p + literalLen);
        if (p >= src.size() || src[p] != ')' || !r5_is_code(code, p))
            continue;
        p = r5_skip_ws(src, code, p + 1);
        if (p >= src.size() || src[p] != ']' || !r5_is_code(code, p))
            continue;

        R5_Edit e;
        e.begin = literalAt;
        e.end = literalAt + literalLen;
        e.text = "\"integer\"";
        edits.push_back(std::move(e));
        at = p + 1;
    }

    if (r5_apply_edits(src, edits) == 0)
        return false;
    ss.changed();
    return true;
}

// ---------------------------------------------------------------------------
// Rule 4: duplicate input semantic on an entry point.
//   models_lfo_light_dot_weapons.ps (Boomsticks and Sharpsticks) declares
//     float4 main (p_flat I, float4 pos2d: SV_Position, float2 tc0: TEXCOORD0)
//   while p_flat::tcdh already carries TEXCOORD0 (common_iostructs.h,
//   pulled in via common.h). FXC tolerates the duplicate, DXC rejects it.
//
//   The conflict is between a struct member and a loose parameter, so the fix
//   belongs on the loose parameter: commenting the header line would delete a
//   member every shader in the game reads. tc0 is unused in the body, so
//   dropping the parameter is inert - it only removes an interpolator.
//
//   General, not name-gated. On a top-level source it parses the parameter
//   list of main(...) from real code and drops a loose scalar/vector input
//   parameter when ALL of these hold:
//     - it carries a non-system-value semantic (SV_* is never touched);
//     - that semantic collides with another loose parameter's semantic, or
//       with a semantic of a known io struct parameter (g_knownStructs: the
//       unconditional members of common_iostructs.h);
//     - it is never referenced in real code anywhere else in the file.
//   A used parameter, an out/inout parameter, an array, a struct parameter and
//   a parameter list with templates (<>) are never touched, so a VS parameter
//   only goes when it is a confirmed duplicate. Any guard failing = no-op and
//   the untouched source goes to DXC.
//
//   Why a table and not the include graph: this shim sees one source at a
//   time, never the resolved includes. The table only lists members that are
//   present in every preprocessor branch of the stock header, so a collision
//   it reports is a collision DXC would have reported too - dropping a
//   parameter that did not collide would shift the interface locations.
// ---------------------------------------------------------------------------
struct R5_KnownStruct
{
    const char* name;
    const char* semantics; // space separated, normalised (upper case, explicit index)
};

// Generated from the stock r3\common_iostructs.h: every v_/v2p_/p_ struct,
// members outside SV_* that are in every #if branch (or outside any).
static const R5_KnownStruct g_knownStructs[] =
{
    {"v_TL0uv_positiont", "COLOR0 POSITIONT0"},
    {"v_TL0uv", "COLOR0 POSITION0"},
    {"v2p_TL0uv", "COLOR0"},
    {"p_TL0uv", "COLOR0"},
    {"v_TL_positiont", "COLOR0 POSITIONT0 TEXCOORD0"},
    {"v_TL", "COLOR0 POSITION0 TEXCOORD0"},
    {"v2p_TL", "COLOR0 TEXCOORD0"},
    {"p_TL", "COLOR0 TEXCOORD0"},
    {"v_TL2uv", "COLOR0 POSITIONT0 TEXCOORD0 TEXCOORD1"},
    {"v2p_TL2uv", "COLOR0 TEXCOORD0 TEXCOORD1"},
    {"p_TL2uv", "COLOR0 TEXCOORD0 TEXCOORD1"},
    {"v_postpr", "COLOR0 COLOR1 POSITIONT0 TEXCOORD0 TEXCOORD1 TEXCOORD2"},
    {"v2p_postpr", "COLOR0 COLOR1 TEXCOORD0 TEXCOORD1 TEXCOORD2"},
    {"p_postpr", "COLOR0 COLOR1 TEXCOORD0 TEXCOORD1 TEXCOORD2"},
    {"v_build", "POSITIONT0 TEXCOORD0 TEXCOORD1 TEXCOORD2 TEXCOORD3"},
    {"v2p_build", "TEXCOORD0 TEXCOORD1 TEXCOORD2 TEXCOORD3"},
    {"p_build", "TEXCOORD0 TEXCOORD1 TEXCOORD2 TEXCOORD3"},
    {"v_filter", "POSITIONT0 TEXCOORD0 TEXCOORD1 TEXCOORD2 TEXCOORD3 TEXCOORD4 TEXCOORD5 TEXCOORD6 TEXCOORD7"},
    {"v2p_filter", "TEXCOORD0 TEXCOORD1 TEXCOORD2 TEXCOORD3 TEXCOORD4 TEXCOORD5 TEXCOORD6 TEXCOORD7"},
    {"p_filter", "TEXCOORD0 TEXCOORD1 TEXCOORD2 TEXCOORD3 TEXCOORD4 TEXCOORD5 TEXCOORD6 TEXCOORD7"},
    {"v_aa_AA", "POSITIONT0 TEXCOORD0 TEXCOORD1 TEXCOORD2 TEXCOORD3 TEXCOORD4 TEXCOORD5 TEXCOORD6"},
    {"v2p_aa_AA", "TEXCOORD0 TEXCOORD1 TEXCOORD2 TEXCOORD3 TEXCOORD4 TEXCOORD5 TEXCOORD6"},
    {"p_aa_AA", "TEXCOORD0 TEXCOORD1 TEXCOORD2 TEXCOORD3 TEXCOORD4 TEXCOORD5 TEXCOORD6"},
    {"p_aa_AA_sun", "TEXCOORD0 TEXCOORD1 TEXCOORD2 TEXCOORD3 TEXCOORD4 TEXCOORD5"},
    {"v_dumb", "POSITION0"},
    {"v2p_volume", "TEXCOORD0"},
    {"p_volume", "TEXCOORD0"},
    {"v_static", "BINORMAL0 NORMAL0 POSITION0 TANGENT0 TEXCOORD0"},
    {"v_static_color", "BINORMAL0 COLOR0 NORMAL0 POSITION0 TANGENT0 TEXCOORD0"},
    {"v2p_bumped", "TEXCOORD0 TEXCOORD1 TEXCOORD2 TEXCOORD3 TEXCOORD4"},
    {"p_bumped", "TEXCOORD0 TEXCOORD1 TEXCOORD2 TEXCOORD3 TEXCOORD4"},
    {"v2p_flat", "TEXCOORD0 TEXCOORD1 TEXCOORD2"},
    {"p_flat", "TEXCOORD0 TEXCOORD1 TEXCOORD2"},
    {"v_shadow_direct_aref", "POSITION0 TEXCOORD0"},
    {"v_shadow_direct", "POSITION0"},
    {"v2p_shadow_direct_aref", "TEXCOORD1"},
    {"p_shadow_direct_aref", "TEXCOORD1"},
    {"v_model", "BINORMAL0 NORMAL0 POSITION0 TANGENT0 TEXCOORD0"},
    {"v_tree", "BINORMAL0 NORMAL0 POSITION0 TANGENT0 TEXCOORD0"},
    {"v_detail", "POSITION0 TEXCOORD0"},
    {"p_screen", "TEXCOORD0"},
    {"v2p_screen", "TEXCOORD0"},
    {"v_ssss", "POSITIONT0 TEXCOORD0"},
    {"v2p_ssss", "TEXCOORD0"},
};

static const char* r5_known_struct_semantics(const xr_string& type)
{
    for (const R5_KnownStruct& s : g_knownStructs)
        if (type == s.name)
            return s.semantics;
    return nullptr;
}

// TRUE when the space separated `list` holds `sem` as a whole token.
static bool r5_semantic_in_list(const char* list, const xr_string& sem)
{
    const size_t len = sem.size();
    const char* p = list;
    while (*p)
    {
        while (*p == ' ')
            ++p;
        const char* q = p;
        while (*q && *q != ' ')
            ++q;
        if (size_t(q - p) == len && 0 == strncmp(p, sem.c_str(), len))
            return true;
        p = q;
    }
    return false;
}

// Upper-cased semantic with an explicit index ("tc" -> unchanged, "TEXCOORD" ->
// "TEXCOORD0"). FALSE for a system-value semantic, which is never deduped.
static bool r5_normalize_semantic(const xr_string& raw, xr_string& out)
{
    out.clear();
    if (raw.empty())
        return false;
    for (size_t i = 0; i < raw.size(); ++i)
    {
        char c = raw[i];
        if (c >= 'a' && c <= 'z')
            c = char(c - 'a' + 'A');
        out.push_back(c);
    }
    if (out.size() >= 3 && out.compare(0, 3, "SV_") == 0)
        return false;
    if (!(out[out.size() - 1] >= '0' && out[out.size() - 1] <= '9'))
        out.push_back('0');
    return true;
}

static bool r5_is_scalar_or_vector_type(const xr_string& t)
{
    return r5_numeric_type_width(t) != 0;
}

static bool r5_is_param_modifier(const xr_string& t)
{
    static const char* const mods[] = {"in", "out", "inout", "uniform", "const", "linear", "centroid",
                                       "nointerpolation", "noperspective", "sample", "precise", "snorm",
                                       "unorm", "row_major", "column_major", "static", "volatile",
                                       "groupshared", "shared", "extern"};
    for (const char* m : mods)
        if (t == m)
            return true;
    return false;
}

struct R5_EntryParam
{
    size_t begin = 0;              // [begin, end): the text between the separators
    size_t end = 0;
    xr_string type;
    xr_string name;
    xr_string semantic;            // normalised, empty when none / system value
    const char* structSems = nullptr; // known io struct: its semantic list
    bool loose = false;            // scalar/vector input with a non-SV semantic
};

// Parses main(...)'s parameters. FALSE when the list is not something the rule
// understands (a template, an unbalanced list).
static bool r5_parse_entry_params(const xr_string& src, const xr_vector<char>& code, size_t open, size_t close,
                                  xr_vector<R5_EntryParam>& params)
{
    params.clear();
    size_t paramBegin = open + 1;
    int depth = 0;
    for (size_t i = open + 1; i <= close; ++i)
    {
        if (i < close)
        {
            if (!r5_is_code(code, i))
                continue;
            const char c = src[i];
            if (c == '<')
                return false; // InputPatch<..>, Texture2D<..>: not a loose-parameter entry
            if (c == '(' || c == '[' || c == '{') { ++depth; continue; }
            if (c == ')' || c == ']' || c == '}') { --depth; continue; }
            if (!(c == ',' && depth == 0))
                continue;
        }
        if (depth != 0)
            return false;

        R5_EntryParam p;
        p.begin = paramBegin;
        p.end = i;
        paramBegin = i + 1;

        // first top-level ':' in this parameter
        size_t colon = xr_string::npos;
        int d = 0;
        for (size_t k = p.begin; k < p.end; ++k)
        {
            if (!r5_is_code(code, k))
                continue;
            const char c = src[k];
            if (c == '(' || c == '[' || c == '{') ++d;
            else if (c == ')' || c == ']' || c == '}') --d;
            else if (c == ':' && d == 0)
            {
                colon = k;
                break;
            }
        }
        const size_t declEnd = (colon == xr_string::npos) ? p.end : colon;

        // identifier tokens of the declaration part, modifiers dropped
        xr_vector<xr_string> tokens;
        bool isOut = false;
        for (size_t k = p.begin; k < declEnd;)
        {
            if (r5_is_code(code, k) && r5_is_ident_char(src[k]))
            {
                size_t e = k;
                while (e < declEnd && r5_is_code(code, e) && r5_is_ident_char(src[e]))
                    ++e;
                const xr_string tok = src.substr(k, e - k);
                if (tok == "out" || tok == "inout")
                    isOut = true;
                if (!r5_is_param_modifier(tok))
                    tokens.push_back(tok);
                k = e;
            }
            else
                ++k;
        }
        if (tokens.size() >= 2)
        {
            p.type = tokens[tokens.size() - 2];
            p.name = tokens[tokens.size() - 1];
        }

        if (!p.name.empty() && !isOut)
        {
            if (colon == xr_string::npos)
                p.structSems = r5_known_struct_semantics(p.type);
            else
            {
                // `name[N] : SEM` is an array: not a loose scalar/vector
                const size_t last = r5_skip_ws_back(src, code, colon);
                const bool isArray = last > p.begin && src[last - 1] == ']';
                const size_t semBegin = r5_skip_ws(src, code, colon + 1, p.end);
                size_t semEnd = semBegin;
                while (semEnd < p.end && r5_is_code(code, semEnd) && r5_is_ident_char(src[semEnd]))
                    ++semEnd;
                const xr_string rawSem = src.substr(semBegin, semEnd - semBegin);
                if (!isArray && r5_is_scalar_or_vector_type(p.type) && r5_normalize_semantic(rawSem, p.semantic))
                    p.loose = true;
                else
                    p.semantic.clear();
            }
        }
        params.push_back(std::move(p));
    }
    return true;
}

// Occurrences of the whole word `ident` in real code within [begin, end).
static u32 r5_count_ident_range(const xr_string& src, const xr_string& ident, const xr_vector<char>& code,
                                size_t begin, size_t end)
{
    u32 n = 0;
    size_t at = begin;
    while ((at = src.find(ident, at)) != xr_string::npos && at < end)
    {
        const size_t after = at + ident.size();
        const bool leftOk = (at == 0) || !r5_is_ident_char(src[at - 1]);
        const bool rightOk = (after >= src.size()) || !r5_is_ident_char(src[after]);
        if (leftOk && rightOk && r5_is_code(code, at))
            ++n;
        at = after;
    }
    return n;
}

// One `<entry>(...)` occurrence: its parameter list and, for a definition, the
// closing brace of its body (npos for a prototype or a body the scan cannot
// follow).
struct R5_EntryDef
{
    size_t open;
    size_t close;
    size_t bodyEnd;
};

// Index of the '}' closing the function body that follows the parameter list
// ending at `close` (an optional `: SEMANTIC` return annotation may sit
// between), or npos when no body follows.
static size_t r5_function_body_end(const xr_string& src, const xr_vector<char>& code, size_t close)
{
    size_t p = r5_skip_ws(src, code, close + 1);
    if (p < src.size() && src[p] == ':' && r5_is_code(code, p))
    {
        p = r5_skip_ws(src, code, p + 1);
        while (p < src.size() && r5_is_code(code, p) && r5_is_ident_char(src[p]))
            ++p;
        p = r5_skip_ws(src, code, p);
    }
    if (p >= src.size() || src[p] != '{' || !r5_is_code(code, p))
        return xr_string::npos;
    int depth = 0;
    for (size_t i = p; i < src.size(); ++i)
    {
        if (!r5_is_code(code, i))
            continue;
        if (src[i] == '{')
            ++depth;
        else if (src[i] == '}' && --depth == 0)
            return i;
    }
    return xr_string::npos;
}

// TRUE when parameter `name` of definition `di` is never read. With one
// definition that is "the name occurs once in the whole file" (so a macro or
// global of the same name also counts as a use). With several - alternate
// mains behind #if/#else - each parameter list is its own scope: the name must
// occur once inside this definition and nowhere outside the definitions (a
// macro could still use it), while the other definitions' own parameters of
// the same name do not count.
static bool r5_param_unused(const xr_string& src, const xr_vector<char>& code, const xr_vector<R5_EntryDef>& defs,
                            size_t di, const xr_string& name)
{
    if (defs.size() == 1)
        return r5_count_ident(src, name, code) == 1;
    const R5_EntryDef& mine = defs[di];
    if (mine.bodyEnd == xr_string::npos)
        return false;
    if (r5_count_ident_range(src, name, code, mine.open, mine.bodyEnd + 1) != 1)
        return false;
    u32 inDefs = 0;
    for (const R5_EntryDef& d : defs)
        inDefs += r5_count_ident_range(src, name, code, d.open,
                                       (d.bodyEnd != xr_string::npos ? d.bodyEnd : d.close) + 1);
    return r5_count_ident(src, name, code) == inDefs;
}

// Drops one qualifying parameter from any `<entry>(...)` definition in the
// file, not only the first: the corpus keeps alternate mains behind #if/#else
// (USE_MSAA and friends) and the preprocessor, which runs after the shim,
// decides which one DXC sees. FALSE when none qualifies.
static bool apply_semantic_dedupe_once(R5_ShimSource& ss, LPCSTR entryPoint, xr_string& droppedName,
                                       xr_string& droppedSemantic)
{
    xr_string& src = ss.text;
    const xr_vector<char>& code = ss.code();

    xr_vector<R5_EntryDef> defs;
    for (size_t from = 0;;)
    {
        size_t entryAt = 0;
        const size_t open = r5_find_entry_open(src, entryPoint, entryAt, code, from);
        if (open == xr_string::npos)
            break;
        const size_t close = r5_match_paren(src, open, code);
        if (close == xr_string::npos)
            break;
        const R5_EntryDef d = {open, close, r5_function_body_end(src, code, close)};
        defs.push_back(d);
        from = (d.bodyEnd != xr_string::npos) ? d.bodyEnd + 1 : close + 1;
    }

    for (size_t di = 0; di < defs.size(); ++di)
    {
        const size_t open = defs[di].open;
        xr_vector<R5_EntryParam> params;
        if (!r5_parse_entry_params(src, code, open, defs[di].close, params))
            continue;

        for (size_t i = 0; i < params.size(); ++i)
        {
            const R5_EntryParam& cand = params[i];
            if (!cand.loose)
                continue;

            bool collides = false;
            for (size_t j = 0; j < params.size() && !collides; ++j)
            {
                if (j == i)
                    continue;
                const R5_EntryParam& other = params[j];
                if (other.loose && other.semantic == cand.semantic)
                    collides = true;
                else if (other.structSems && r5_semantic_in_list(other.structSems, cand.semantic))
                    collides = true;
            }
            if (!collides)
                continue;

            if (!r5_param_unused(src, code, defs, di, cand.name))
                continue;

            droppedName = cand.name;
            droppedSemantic = cand.semantic;

            // erase the parameter plus one separating comma
            size_t eraseFrom = cand.begin, eraseTo = cand.end;
            if (i + 1 < params.size())
                ++eraseTo;                    // trailing comma
            else if (cand.begin > open + 1)
                --eraseFrom;                  // leading comma (last parameter)
            src.erase(eraseFrom, eraseTo - eraseFrom);
            ss.changed();
            return true;
        }
    }
    return false;
}

static bool apply_semantic_dedupe(R5_ShimSource& ss, LPCSTR entryPoint, xr_string& droppedNames,
                                  xr_string& droppedSemantics)
{
    if (ss.text.find(entryPoint) == xr_string::npos || ss.text.find(':') == xr_string::npos)
        return false;

    bool any = false;
    for (u32 pass = 0; pass < 16; ++pass)
    {
        xr_string name, semantic;
        if (!apply_semantic_dedupe_once(ss, entryPoint, name, semantic))
            break;
        any = true;
        if (!droppedNames.empty())
        {
            droppedNames += ", ";
            droppedSemantics += ", ";
        }
        droppedNames += name;
        droppedSemantics += semantic;
    }
    return any;
}

// ---------------------------------------------------------------------------
// Rule 5: depth-only alpha-tested shadow caster PS - drop the SV_Target export.
//   shadow_direct_base_aref.ps is `float4 main(p_shadow_direct_aref I) :
//   SV_Target { ...; clip(C.w - def_aref); return C; }`. Every pipeline that
//   binds it is a smap scope with ZERO colour attachments (r5_set_single_RT(
//   nullptr, zb); the other zero-colour smap draws go through dumb.ps, which
//   has no discard and is dropped whole by the pipeline layer). D3D tolerates
//   a PS output with no RTV; Vulkan dynamic rendering validates it and reports
//   Undefined-Value-ShaderOutputNotConsumed-DynamicRendering once per draw.
//   The clip() must stay - it is what stops a killed texel writing depth - so
//   the stage cannot be dropped like dumb.ps; the export is what goes:
//     float4 main(...) : SV_Target   ->   void main(...)
//     return <expr>;                 ->   return;
//   Pixel-identical: the returned value was never consumed, and the texture
//   sample feeding clip() is untouched.
//
//   Name-gated at the call site and shape-guarded here, like Rule 4 once was:
//   the file name is also the VS's name (no stage is known), but a VS has no
//   ": SV_Target" so the guard fails and it compiles untouched, and so does a
//   mod overlay of this file that returns a struct. Any guard failing = no-op.
//   NEVER add a colour-pass PS to the gate: with this rule the module has no
//   colour output at all (vkPipeline.cpp logs if one is ever bound with a
//   colour attachment).
// ---------------------------------------------------------------------------
// True when evaluating src[begin,end) cannot have a side effect, so dropping
// it is pixel-identical: all real code (no comment / literal), no function or
// method call (identifier, ')' or ']' directly before '('), no assignment, no
// ++/--. Anything else (texture sample, user function, macro call) fails and
// the caller leaves the shader untouched rather than silently skip it.
static bool r5_expr_is_pure(const xr_string& src, const xr_vector<char>& code, size_t begin, size_t end)
{
    for (size_t i = begin; i < end; ++i)
    {
        if (!r5_is_code(code, i))
            return false;
        const char c = src[i];
        if (c == '=')
            return false;
        if ((c == '+' || c == '-') && i + 1 < end && src[i + 1] == c)
            return false;
        if (c == '(')
        {
            size_t j = i;
            while (j > begin && isspace((unsigned char)src[j - 1])) --j;
            if (j > begin)
            {
                const char prev = src[j - 1];
                if (r5_is_ident_char(prev) || prev == ')' || prev == ']')
                    return false;
            }
        }
    }
    return true;
}

// Rewrites the `<entry>(...)` definition at (entryAt, open). On success
// `resume` is where the scan for the next definition continues in the
// rewritten text.
static bool apply_strip_ps_target_at(R5_ShimSource& ss, size_t entryAt, size_t entryLen, size_t open,
                                     LPCSTR shaderName, size_t& resume)
{
    xr_string& src = ss.text;
    const xr_vector<char>& code = ss.code();
    const size_t close = r5_match_paren(src, open, code);
    if (close == xr_string::npos)
        return false;

    // ": SV_Target" (optionally SV_Target0) straight after the parameter list
    size_t p = close + 1;
    while (p < src.size() && isspace((unsigned char)src[p])) ++p;
    if (p >= src.size() || src[p] != ':')
        return false;
    const size_t colon = p;
    ++p;
    while (p < src.size() && isspace((unsigned char)src[p])) ++p;
    static const char semantic[] = "SV_Target";
    if (src.compare(p, sizeof(semantic) - 1, semantic) != 0)
        return false;
    p += sizeof(semantic) - 1;
    if (p < src.size() && src[p] == '0')
        ++p;
    if (p < src.size() && r5_is_ident_char(src[p]))
        return false; // SV_Target1.. or a longer identifier
    const size_t semanticEnd = p;

    // return type: the identifier right before the entry point
    size_t typeEnd = entryAt;
    while (typeEnd > 0 && isspace((unsigned char)src[typeEnd - 1])) --typeEnd;
    size_t typeStart = typeEnd;
    while (typeStart > 0 && r5_is_ident_char(src[typeStart - 1])) --typeStart;
    const xr_string retType = src.substr(typeStart, typeEnd - typeStart);
    if (retType != "float4" && retType != "half4")
        return false;

    // function body: the next '{' must follow the semantic directly
    size_t bodyOpen = semanticEnd;
    while (bodyOpen < src.size() && isspace((unsigned char)src[bodyOpen])) ++bodyOpen;
    if (bodyOpen >= src.size() || src[bodyOpen] != '{')
        return false;
    int depth = 0;
    size_t bodyClose = xr_string::npos;
    for (size_t i = bodyOpen; i < src.size(); ++i)
    {
        if (!r5_is_code(code, i))
            continue;
        if (src[i] == '{') ++depth;
        else if (src[i] == '}' && --depth == 0) { bodyClose = i; break; }
    }
    if (bodyClose == xr_string::npos)
        return false;

    // Rebuild on a copy so a mid-body guard failure leaves `src` untouched.
    // Every real-code `return <expr>;` becomes `return;`; any expression that
    // might have a side effect aborts the whole rewrite.
    xr_string rebuilt;
    rebuilt.reserve(src.size());
    rebuilt.append(src, 0, typeStart);
    rebuilt.append("void");
    rebuilt.append(src, typeEnd, colon - typeEnd);   // whitespace + entry + parameter list
    rebuilt.append(src, semanticEnd, bodyOpen - semanticEnd);
    size_t cursor = bodyOpen;
    u32 rewritten = 0;
    size_t at = bodyOpen;
    while ((at = src.find("return", at)) != xr_string::npos && at < bodyClose)
    {
        const size_t end = at + 6;
        const bool wordOk = (at == 0 || !r5_is_ident_char(src[at - 1])) &&
                            (end >= src.size() || !r5_is_ident_char(src[end]));
        // skip a `return` in a comment or string literal
        if (!wordOk || !r5_is_code(code, at))
        {
            at = end;
            continue;
        }
        size_t semi = end;
        while (semi < bodyClose && !(r5_is_code(code, semi) && src[semi] == ';')) ++semi;
        if (semi >= bodyClose)
            return false;
        if (!r5_expr_is_pure(src, code, end, semi))
        {
            static volatile LONG s_reported_impure_return = 0;
            if (0 == ::InterlockedExchange(&s_reported_impure_return, 1))
                VK_SHIM_LOG(Error, MainAndDedicated, "VK Shim [%s]: depth-only caster PS return expression has a call/assignment/comment, "
                    "SV_Target left in place (compiling untouched)",
                    shaderName);
            return false;
        }
        rebuilt.append(src, cursor, at - cursor);
        rebuilt.append("return;");
        cursor = semi + 1;
        at = cursor;
        ++rewritten;
    }
    if (rewritten == 0)
        return false;
    rebuilt.append(src, cursor, xr_string::npos);
    src.swap(rebuilt);
    ss.changed();
    // "void" replaced the return type, so the entry identifier moved by that
    // length difference.
    resume = typeStart + 4 + (entryAt - typeEnd) + entryLen;
    return true;
}

// Rule 5 over EVERY `<entry>(...)` definition: alternate mains behind #if/#else
// get the same strip, so the one the preprocessor keeps is rewritten whichever
// branch it is.
static bool apply_strip_ps_target(R5_ShimSource& ss, LPCSTR entryPoint, LPCSTR shaderName)
{
    const size_t entryLen = strlen(entryPoint);
    bool any = false;
    size_t from = 0;
    for (u32 guard = 0; guard < 64; ++guard)
    {
        size_t entryAt = 0;
        const size_t open = r5_find_entry_open(ss.text, entryPoint, entryAt, ss.code(), from);
        if (open == xr_string::npos)
            break;
        size_t resume = entryAt + entryLen;
        if (apply_strip_ps_target_at(ss, entryAt, entryLen, open, shaderName, resume))
            any = true;
        from = resume;
    }
    return any;
}

// ---------------------------------------------------------------------------
bool CShaderShimVK::IsDepthOnlyCasterPs(LPCSTR shaderName)
{
    return shaderName && strstr(shaderName, "shadow_direct_base_aref") != nullptr;
}

// ---------------------------------------------------------------------------
// Rule 6: skin bone palettes as cbuffers
//   uniform float4 sbones_array[<expr>];          (and sbones_array_prev)
//   ->
//   #ifdef R5_SKIN_BONE_UBO
//   cbuffer R5_SkeletonBones { float4 sbones_array[<expr>]; }
//   #else
//   uniform float4 sbones_array[<expr>];
//   #endif
// Only a declaration that starts its line, sits at brace depth 0 and has nothing
// but ';' and comments after its ']' is rewritten. Any other form (': register',
// '= ...', a use inside a function) is left alone and compiles as before.
// Without the define the preprocessed text is the original text, so the SPIR-V
// is byte-identical; with it DXC keeps only the cbuffer blocks a shader reads.
// The rewrite is always applied, so the shim output never depends on the define;
// the define alone selects the branch, and it is part of every cache key.
// ---------------------------------------------------------------------------
#if defined(R5_STANDALONE_VALIDATOR)
static const int r__vk_skin_bone_ubo = 1; // matches the R5_SKIN_BONE_UBO=1 the validator presets define
#else
extern int r__vk_skin_bone_ubo;
#endif

static bool apply_skin_bone_cbuffers(R5_ShimSource& ss, LPCSTR shaderName)
{
    xr_string& src = ss.text;
    if (src.find("sbones_array") == xr_string::npos)
        return false;
    if (src.find("R5_SKIN_BONE_UBO") != xr_string::npos)
        return false; // already rewritten (idempotent)

    struct Decl
    {
        const char* name;
        const char* block;
    };
    static const Decl decls[] = {
        {"sbones_array", "R5_SkeletonBones"},
        {"sbones_array_prev", "R5_SkeletonBonesPrev"},
    };

    const xr_vector<char>& code = ss.code();
    const size_t n = src.size();
    xr_vector<R5_Edit> edits;
    bool nested_seen = false;

    for (const Decl& d : decls)
    {
        const size_t len = strlen(d.name);
        size_t at = 0;
        while ((at = src.find(d.name, at)) != xr_string::npos)
        {
            const size_t p = at;
            at += len;
            if (!r5_match_word(src, code, p, d.name))
                continue;

            // Brace depth of the occurrence, from code characters only.
            int depth = 0;
            for (size_t k = 0; k < p; ++k)
            {
                if (code[k] != R5M_CODE)
                    continue;
                if (src[k] == '{')
                    ++depth;
                else if (src[k] == '}')
                    --depth;
            }
            if (depth != 0)
            {
                // Only a "float4 sbones_array[...]" declaration nested in a block is
                // a missed rewrite; plain reads inside function bodies are normal.
                const size_t tn = r5_skip_ws_back(src, code, p);
                if (tn >= 6 && r5_match_word(src, code, tn - 6, "float4"))
                    nested_seen = true;
                continue;
            }

            // "float4" [ "uniform" ] must precede the name, and the statement must
            // be the first thing on its line.
            const size_t t1 = r5_skip_ws_back(src, code, p);
            if (t1 < 6 || !r5_match_word(src, code, t1 - 6, "float4"))
                continue;
            size_t stmt = t1 - 6;
            const size_t t0 = r5_skip_ws_back(src, code, stmt);
            if (t0 >= 7 && r5_match_word(src, code, t0 - 7, "uniform"))
                stmt = t0 - 7;
            size_t line_start = stmt;
            while (line_start > 0 && src[line_start - 1] != '\n')
                --line_start;
            bool alone = true;
            for (size_t k = line_start; k < stmt && alone; ++k)
                alone = isspace((unsigned char)src[k]) != 0;
            if (!alone)
                continue;

            // "[" expr "]" then only ";" (and comments) before the end of the line.
            const size_t open = r5_skip_ws(src, code, p + len);
            if (open >= n || src[open] != '[' || !r5_is_code(code, open))
                continue;
            size_t close = xr_string::npos;
            int nest = 0;
            for (size_t k = open; k < n; ++k)
            {
                if (code[k] != R5M_CODE)
                    continue;
                if (src[k] == '[')
                    ++nest;
                else if (src[k] == ']' && --nest == 0)
                {
                    close = k;
                    break;
                }
                else if (src[k] == ';')
                    break;
            }
            if (close == xr_string::npos)
                continue;
            const size_t semi = r5_skip_ws(src, code, close + 1);
            if (semi >= n || src[semi] != ';' || !r5_is_code(code, semi))
                continue;
            size_t eol = semi + 1;
            bool tail_clear = true;
            for (; eol < n && src[eol] != '\n' && tail_clear; ++eol)
                tail_clear = code[eol] != R5M_CODE || isspace((unsigned char)src[eol]) != 0;
            if (!tail_clear)
                continue;
            const size_t end = eol < n ? eol + 1 : n;

            xr_string rep;
            rep += "#ifdef R5_SKIN_BONE_UBO\n";
            rep += "cbuffer ";
            rep += d.block;
            rep += " { float4 ";
            rep += d.name;
            rep += "[";
            rep.append(src, open + 1, close - open - 1);
            rep += "]; }\n#else\n";
            rep.append(src, line_start, end - line_start);
            if (rep.empty() || rep[rep.size() - 1] != '\n')
                rep += '\n';
            rep += "#endif\n";
            edits.push_back(R5_Edit{line_start, end, rep});
        }
    }

    // Diagnostic: with the switch on, a declaration nested inside a block (an
    // unbalanced #ifdef in a mod's skin.h, say) is left as written and the shader
    // silently falls back to the per-draw path. Say so once.
    if (nested_seen && r__vk_skin_bone_ubo == 1 && edits.empty())
    {
        static volatile LONG s_reported_skin_depth = 0;
        if (0 == ::InterlockedExchange(&s_reported_skin_depth, 1))
            VK_SHIM_LOG(Info, MainAndDedicated, "VK Shim [%s]: sbones_array seen at non-zero brace depth - not wrapped as a cbuffer (silent fallback)", shaderName);
    }

    if (0 == r5_apply_edits(src, edits))
        return false;
    ss.changed();
    return true;
}

// ---------------------------------------------------------------------------
// Rule 7: RWBuffer<T> storage format
//   RWBuffer<uint> b : register(u0);  ->  [[vk::image_format("r32ui")]] RWBuffer<uint> b ...
// HLSL spells the element format of a RWBuffer in its type, one Vulkan storage
// texel format per type, but DXC cannot see it through -fspv-use-unknown-image-
// format: an unannotated RWBuffer<uint> comes out as an SpvImageFormatUnknown
// image, which reflects as a 4-wide buffer (the engine binds a 4-wide view to a
// 1-wide shader) and is illegal SPIR-V under InterlockedAdd (VUID-Standalone
// Spirv-OpImageTexelPointer-04658). The attribute is injected for the types with
// a legal format only:
//   uint r32ui / int r32i / float r32f, uint2 rg32ui / int2 rg32i / float2 rg32f,
//   uint4 rgba32ui / int4 rgba32i / float4 rgba32f.
// uint3 and the rest have no Vulkan storage format and stay as written.
// Left alone: a declaration that already carries image_format in any of its
// [[...]] groups, a declaration inside a function or a parameter list, a typedef,
// and a line of a preprocessor directive. The attribute goes before everything
// else on the declaration (DXC rejects it after 'globallycoherent': "cannot be
// applied to types").
// ---------------------------------------------------------------------------
static const char* r5_rwbuffer_format(const xr_string& elem)
{
    static const struct
    {
        const char* type;
        const char* format;
    } map[] = {
        {"uint", "r32ui"},   {"int", "r32i"},   {"float", "r32f"},
        {"uint2", "rg32ui"}, {"int2", "rg32i"}, {"float2", "rg32f"},
        {"uint4", "rgba32ui"}, {"int4", "rgba32i"}, {"float4", "rgba32f"},
    };
    for (const auto& m : map)
        if (elem == m.type)
            return m.format;
    return nullptr;
}

// Declaration modifiers DXC accepts between the attributes and the type.
static bool r5_is_decl_modifier(const xr_string& w)
{
    return w == "globallycoherent" || w == "reordercoherent" || w == "extern" || w == "static" || w == "uniform" ||
        w == "const" || w == "volatile" || w == "precise";
}

// TRUE when `p` sits on a preprocessor directive's line (continuations included).
static bool r5_in_directive(const xr_string& src, size_t p)
{
    size_t line = p;
    for (;;)
    {
        while (line > 0 && src[line - 1] != '\n')
            --line;
        size_t k = line;
        while (k < p && (src[k] == ' ' || src[k] == '\t'))
            ++k;
        if (k < src.size() && src[k] == '#')
            return true;
        // the previous physical line continues into this one with a backslash
        size_t e = line;
        if (e > 0)
            --e; // the '\n'
        if (e > 0 && src[e - 1] == '\r')
            --e;
        if (line == 0 || e == 0 || src[e - 1] != '\\')
            return false;
        p = line = e - 1;
    }
}

static bool apply_rwbuffer_format(R5_ShimSource& ss)
{
    xr_string& src = ss.text;
    if (src.find("RWBuffer") == xr_string::npos)
        return false;

    const xr_vector<char>& code = ss.code();
    const size_t n = src.size();
    xr_vector<R5_Edit> edits;

    // brace / paren depth of the scan position, advanced as the matches ascend
    size_t depthAt = 0;
    int braces = 0, parens = 0;

    size_t at = 0;
    while ((at = src.find("RWBuffer", at)) != xr_string::npos)
    {
        const size_t p = at;
        at += 8;
        if (!r5_match_word(src, code, p, "RWBuffer"))
            continue;

        for (; depthAt < p; ++depthAt)
        {
            if (code[depthAt] != R5M_CODE)
                continue;
            const char ch = src[depthAt];
            braces += (ch == '{') - (ch == '}');
            parens += (ch == '(') - (ch == ')');
        }
        if (braces != 0 || parens != 0)
            continue; // a local or a parameter, not a global resource

        // "<" element ">" then a variable name
        size_t q = r5_skip_ws(src, code, p + 8);
        if (q >= n || src[q] != '<' || !r5_is_code(code, q))
            continue;
        q = r5_skip_ws(src, code, q + 1);
        const size_t elemBegin = q;
        while (q < n && r5_is_code(code, q) && r5_is_ident_char(src[q]))
            ++q;
        const xr_string elem(src.data() + elemBegin, q - elemBegin);
        q = r5_skip_ws(src, code, q);
        if (q >= n || src[q] != '>' || !r5_is_code(code, q))
            continue;
        const char* format = r5_rwbuffer_format(elem);
        if (!format)
            continue;
        q = r5_skip_ws(src, code, q + 1);
        if (q >= n || !r5_is_code(code, q) || !(isalpha((unsigned char)src[q]) || src[q] == '_'))
            continue; // not a declarator
        if (r5_in_directive(src, p))
            continue;

        // Walk back over modifiers and [[...]] groups to the start of the declaration.
        size_t start = p;
        bool annotated = false;
        for (;;)
        {
            const size_t e = r5_skip_ws_back(src, code, start);
            if (e >= 2 && src[e - 1] == ']' && src[e - 2] == ']' && r5_is_code(code, e - 1))
            {
                size_t open = e - 2;
                while (open >= 2 && !(src[open - 1] == '[' && src[open - 2] == '[' && r5_is_code(code, open - 1)))
                    --open;
                if (open < 2)
                    break;
                const xr_string group(src.data() + open, e - open);
                annotated |= group.find("image_format") != xr_string::npos;
                start = open - 2;
                continue;
            }
            size_t w = e;
            while (w > 0 && r5_is_ident_char(src[w - 1]) && r5_is_code(code, w - 1))
                --w;
            if (w < e && r5_is_decl_modifier(xr_string(src.data() + w, e - w)))
            {
                start = w;
                continue;
            }
            break;
        }
        if (annotated)
            continue;

        // A declaration only: what precedes it must end a statement (or a directive line).
        const size_t e = r5_skip_ws_back(src, code, start);
        if (e > 0 && r5_is_code(code, e - 1))
        {
            const char prev = src[e - 1];
            if (prev == '(' || prev == ',' || prev == '<' || prev == ':' || prev == '=')
                continue;
            size_t w = e;
            while (w > 0 && r5_is_ident_char(src[w - 1]) && r5_is_code(code, w - 1))
                --w;
            if (src.compare(w, e - w, "typedef") == 0 && e - w == 7)
                continue;
        }

        R5_Edit ed;
        ed.begin = ed.end = start;
        ed.text = "[[vk::image_format(\"";
        ed.text += format;
        ed.text += "\")]] ";
        edits.push_back(std::move(ed));
    }

    if (r5_apply_edits(src, edits) == 0)
        return false;
    ss.changed();
    return true;
}

bool CShaderShimVK::Apply(LPCSTR shaderName, LPCSTR source, UINT sourceLen, bool topLevel, xr_string& out)
{
    out.assign(source, sourceLen);
    R5_ShimSource ss(out);

    bool applied = false;

    // Rule 3 (partitioning) must be checked first; it is specific and cheap.
    if (apply_partitioning_fix(ss))
    {
        applied = true;
        if (VK_SHIM_VERBOSE())
            VK_SHIM_LOG(Info, DedicatedOnly, "VK Shim [%s]: partition pow2 -> integer", shaderName);
    }

    // Rule 2: unroll const-expr strip
    if (apply_unroll_strip(ss))
    {
        applied = true;
        if (VK_SHIM_VERBOSE())
            VK_SHIM_LOG(Info, DedicatedOnly, "VK Shim [%s]: [unroll (expr)] -> [unroll]", shaderName);
    }

    // Rule 1: Load offset
    if (apply_load_offset(ss))
    {
        applied = true;
        if (VK_SHIM_VERBOSE())
            VK_SHIM_LOG(Info, DedicatedOnly, "VK Shim [%s]: Load(coord, int2(..)) offset fix", shaderName);
    }

    // Rule 6: skin bone palettes as cbuffers. Runs on every source, includes too,
    // because skin.h is an include.
    if (apply_skin_bone_cbuffers(ss, shaderName))
    {
        applied = true;
        if (VK_SHIM_VERBOSE())
            VK_SHIM_LOG(Info, DedicatedOnly, "VK Shim [%s]: sbones_array/_prev declarations wrapped as cbuffers (R5_SKIN_BONE_UBO)", shaderName);
    }

    // Rule 7: unannotated RWBuffer<T> gets the one storage format its type has.
    // Includes too: a shared header can declare the lane buffers.
    if (apply_rwbuffer_format(ss))
    {
        applied = true;
        if (VK_SHIM_VERBOSE())
            VK_SHIM_LOG(Info, DedicatedOnly, "VK Shim [%s]: RWBuffer<T> declarations annotated with [[vk::image_format]]", shaderName);
    }

    // Rule 4: duplicate entry-point semantic. Top-level sources only: it edits
    // an entry-point parameter list, and an include never has one.
    if (topLevel)
    {
        xr_string names, semantics;
        if (apply_semantic_dedupe(ss, "main", names, semantics))
        {
            applied = true;
            // always logged the first time in a process, every time under -dxdebug
            static volatile LONG s_reported_dedupe = 0;
            if (VK_SHIM_VERBOSE() || 0 == ::InterlockedExchange(&s_reported_dedupe, 1))
                VK_SHIM_LOG(Info, MainAndDedicated, "VK Shim [%s]: dropped unused duplicate entry parameter(s) '%s' (semantic %s)", shaderName,
                    names.c_str(), semantics.c_str());
        }
    }

    // Rule 5: depth-only alpha-tested shadow caster PS. Top-level only. The
    // name is shared with the VS of the same pass, so a non-match is normal
    // and silent; see the rule comment.
    if (topLevel && IsDepthOnlyCasterPs(shaderName))
    {
        if (apply_strip_ps_target(ss, "main", shaderName))
        {
            applied = true;
            if (VK_SHIM_VERBOSE())
                VK_SHIM_LOG(Info, DedicatedOnly, "VK Shim [%s]: stripped unconsumed SV_Target export (depth-only caster PS)", shaderName);
        }
    }

    return applied;
}
