#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

// A conservative source pass, not a general Lua optimizer. Complete legacy ID
// scans need object-lookup evidence, possibly behind cache/capacity guards or
// through inferred wrappers. Online lookups use the ALife snapshot too.
// The original body and every newline survive; files on disk are never edited.
namespace script_object_ids
{
    struct Diagnostic
    {
        std::size_t line;
        std::string reason; // empty for a replaced loop
        std::string original;
        std::string replacement;
    };

    struct Result
    {
        std::string source; // empty when no replacement was made
        std::vector<Diagnostic> diagnostics;
    };

    // Keep multiline headers and their whitespace visible in one log entry.
    inline std::string log_header(std::string_view header)
    {
        std::string escaped;
        for (const char c : header)
        {
            switch (c)
            {
            case '\\':
                escaped += "\\\\";
                break;
            case '"':
                escaped += "\\\"";
                break;
            case '\n':
                escaped += "\\n";
                break;
            case '\r':
                escaped += "\\r";
                break;
            case '\t':
                escaped += "\\t";
                break;
            case '\v':
                escaped += "\\v";
                break;
            case '\f':
                escaped += "\\f";
                break;
            default:
                escaped += c;
                break;
            }
        }
        return escaped;
    }

    namespace detail
    {
        struct Token
        {
            std::size_t begin, end;
            std::string_view text;
        };

        inline bool letter(char c)
        {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
        }
        inline bool digit(char c)
        {
            return c >= '0' && c <= '9';
        }
        inline bool name(std::string_view s)
        {
            return !s.empty() && letter(s.front());
        }

        // Return the end of a long string/comment, or the starting position when this
        // is an ordinary '['. Unterminated literals consume the rest of the chunk;
        // Lua itself will report their syntax error without us rewriting their text.
        inline std::size_t long_literal(std::string_view source, std::size_t begin)
        {
            std::size_t p = begin + 1;
            while (p < source.size() && source[p] == '=')
                ++p;
            if (p == source.size() || source[p] != '[')
                return begin;
            const std::string closing = "]" + std::string(p - begin - 1, '=') + "]";
            const auto end = source.find(closing, p + 1);
            return end == source.npos ? source.size() : end + closing.size();
        }

        inline std::vector<Token> tokenize(std::string_view source)
        {
            std::vector<Token> tokens;
            for (std::size_t p = 0; p < source.size();)
            {
                const auto begin = p;
                const char c = source[p];
                if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v')
                {
                    ++p;
                    continue;
                }
                if (source.substr(p, 2) == "--")
                {
                    p += 2;
                    const auto end = p < source.size() && source[p] == '[' ? long_literal(source, p) : p;
                    if (end != p)
                        p = end;
                    else
                    {
                        while (p < source.size() && source[p] != '\r' && source[p] != '\n')
                            ++p;
                    }
                    continue;
                }
                if (c == '\'' || c == '"')
                {
                    ++p;
                    while (p < source.size())
                    {
                        if (source[p] == '\\')
                        {
                            ++p;
                            if (p < source.size())
                                ++p;
                        }
                        else if (source[p++] == c)
                            break;
                    }
                }
                else if (c == '[' && long_literal(source, p) != p)
                    p = long_literal(source, p);
                else if (letter(c))
                {
                    while (++p < source.size() && (letter(source[p]) || digit(source[p])))
                    {
                    }
                }
                else if (digit(c))
                {
                    // Keep a numeric literal whole, including hexadecimal/exponent forms.
                    ++p;
                    while (p < source.size() && (letter(source[p]) || digit(source[p]) || source[p] == '.' ||
                                                 ((source[p] == '+' || source[p] == '-') &&
                                                  (source[p - 1] == 'e' || source[p - 1] == 'E' || source[p - 1] == 'p' || source[p - 1] == 'P'))))
                        ++p;
                }
                else
                {
                    ++p;
                    const auto pair = source.substr(begin, 2);
                    if (pair == "==" || pair == "~=" || pair == "<=" || pair == ">=" || pair == ".." || pair == "::")
                        ++p;
                }
                tokens.push_back({begin, p, source.substr(begin, p - begin)});
            }
            return tokens;
        }

        inline bool integer(std::string_view text, unsigned value)
        {
            unsigned parsed = 0, base = 10;
            std::size_t p = 0;
            if (text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X'))
            {
                base = 16;
                p = 2;
            }
            if (p == text.size())
                return false;
            for (; p < text.size(); ++p)
            {
                const char c = text[p];
                const unsigned d = digit(c) ? unsigned(c - '0') : (c >= 'a' && c <= 'f') ? unsigned(c - 'a' + 10)
                                                              : (c >= 'A' && c <= 'F')   ? unsigned(c - 'A' + 10)
                                                                                         : base;
                if (d >= base || parsed > 65535 / base)
                    return false;
                parsed = parsed * base + d;
            }
            return parsed == value;
        }

        enum class Binding
        {
            unknown,
            simulator,
            object_method,
            online_lookup,
            nil_consumer,
            raw_get
        };

        struct Scope
        {
            enum Kind
            {
                root,
                function,
                block,
                loop
            } kind = block;
            bool awaiting_do = false;
            std::unordered_map<std::string, Binding> bindings;
            std::unordered_set<std::string> outer_writes;
            std::string function_name, first_parameter;
            std::size_t body_begin = 0;
            std::size_t identity = 0;
            explicit Scope(Kind type = block, bool pending = false) : kind(type), awaiting_do(pending)
            {
            }
        };

        class Rewriter
        {
            std::string_view source;
            std::vector<Token> tokens;
            std::vector<Scope> scopes = {Scope{Scope::root}};
            std::unordered_set<std::size_t> declarations;
            std::vector<std::size_t> block_end, first_then, paired;
            std::unordered_set<std::size_t> branching;
            std::unordered_map<std::string, Binding> members;
            std::unordered_set<std::string> ambiguous_members;
            std::size_t copied = 0;
            Result result;

            std::string_view at(std::size_t p) const
            {
                return p < tokens.size() ? tokens[p].text : std::string_view();
            }
            void index_blocks()
            {
                const auto missing = tokens.size();
                block_end.assign(missing, missing);
                first_then.assign(missing, missing);
                paired.assign(missing, missing);
                struct Block
                {
                    std::size_t start, header;
                    bool pending;
                };
                std::vector<Block> blocks;
                std::vector<std::size_t> brackets;
                for (std::size_t p = 0; p < tokens.size(); ++p)
                {
                    const auto s = at(p);
                    if (s == "(" || s == "[" || s == "{")
                        brackets.push_back(p);
                    else if ((s == ")" || s == "]" || s == "}") && !brackets.empty())
                    {
                        paired[brackets.back()] = p;
                        paired[p] = brackets.back();
                        brackets.pop_back();
                    }
                    if (s == "function" || s == "if" || s == "for" || s == "while" || s == "repeat")
                        blocks.push_back({p, p, s == "for" || s == "while"});
                    else if (s == "do")
                    {
                        if (!blocks.empty() && blocks.back().pending)
                        {
                            blocks.back().pending = false;
                            blocks.back().header = p;
                        }
                        else
                            blocks.push_back({p, p, false});
                    }
                    else if (s == "then" && !blocks.empty() && at(blocks.back().start) == "if")
                    {
                        if (first_then[blocks.back().start] == missing)
                            first_then[blocks.back().start] = p;
                        blocks.back().header = p;
                    }
                    else if ((s == "else" || s == "elseif") && !blocks.empty())
                    {
                        branching.insert(blocks.back().start);
                        block_end[blocks.back().header] = p;
                        blocks.back().header = p;
                    }
                    else if ((s == "end" || s == "until") && !blocks.empty())
                    {
                        const auto b = blocks.back();
                        blocks.pop_back();
                        block_end[b.start] = p;
                        block_end[b.header] = p;
                    }
                }
            }
            std::size_t semicolons(std::size_t p) const
            {
                while (at(p) == ";")
                    ++p;
                return p;
            }
            void unparen(std::size_t& begin, std::size_t& end) const
            {
                while (begin < end && at(begin) == "(" && paired[begin] == end - 1)
                {
                    ++begin;
                    --end;
                }
            }
            bool bound(std::string_view variable) const
            {
                for (auto i = scopes.rbegin(); i != scopes.rend(); ++i)
                    if (i->bindings.count(std::string(variable)))
                        return true;
                return false;
            }
            Binding binding(std::string_view variable) const
            {
                for (auto i = scopes.rbegin(); i != scopes.rend(); ++i)
                {
                    const auto found = i->bindings.find(std::string(variable));
                    if (found != i->bindings.end())
                        return found->second;
                }
                return Binding::unknown;
            }
            bool alias(std::string_view variable) const
            {
                return binding(variable) == Binding::simulator;
            }
            std::string member_key(std::size_t begin, std::size_t end) const
            {
                std::size_t owner = 0;
                for (auto s = scopes.rbegin(); s != scopes.rend(); ++s)
                    if (s->bindings.count(std::string(at(begin))))
                    {
                        owner = s->identity;
                        break;
                    }
                std::string key = std::to_string(owner) + ":";
                for (auto p = begin; p < end; ++p)
                    key += at(p);
                return key;
            }
            Binding path_binding(std::size_t begin, std::size_t end) const
            {
                if (end == begin + 1)
                    return binding(at(begin));
                const auto key = member_key(begin, end);
                const auto found = members.find(key);
                return found == members.end() || ambiguous_members.count(key) ? Binding::unknown : found->second;
            }
            void assign(std::string_view variable, Binding value)
            {
                const std::string key(variable);
                if (!scopes.back().bindings.count(key))
                    scopes.back().outer_writes.insert(key);
                scopes.back().bindings[key] = value;
            }
            void pop_scope(std::size_t closing = 0)
            {
                if (scopes.size() == 1)
                    return;
                const auto summary = scopes.back().kind == Scope::function && closing ? summarize_function(scopes.back(), closing) : Binding::unknown;
                const auto old = std::move(scopes.back());
                scopes.pop_back();
                // A branch/loop can change an outer binding, but need not execute.
                // Function definitions do not execute their captured writes here.
                if (old.kind != Scope::function)
                    for (const auto& variable : old.outer_writes)
                        assign(variable, Binding::unknown);
                else if (!old.function_name.empty())
                    assign(old.function_name, summary);
            }
            bool expression_suffix(std::string_view s) const
            {
                return s == "." || s == ":" || s == "[" || s == "(" || s == "and" || s == "or" ||
                       s == "+" || s == "-" || s == "*" || s == "/" || s == "%" || s == "^" ||
                       s == ".." || s == "==" || s == "~=" || s == "<" || s == ">" || s == "<=" || s == ">=" ||
                       (!s.empty() && (s.front() == '\'' || s.front() == '"' || s.front() == '{'));
            }
            Binding initializer(std::size_t p) const
            {
                if (at(p) == "rawget" && !bound("rawget") && !expression_suffix(at(p + 1)))
                    return Binding::raw_get;
                if (at(p) == "alife" && !bound("alife") && at(p + 1) == "(" && at(p + 2) == ")")
                    return !expression_suffix(at(p + 3)) ? Binding::simulator : Binding::unknown;
                const auto end = path_end(p);
                if (end >= p + 3 && at(end - 2) == "." && at(end - 1) == "object" &&
                    path_binding(p, end - 2) == Binding::simulator && !expression_suffix(at(end)))
                    return Binding::object_method;
                if (at(p) == "level" && !bound("level") && at(p + 1) == "." && at(p + 2) == "object_by_id" && !expression_suffix(at(p + 3)))
                    return Binding::online_lookup;
                return end > p && !expression_suffix(at(end)) ? path_binding(p, end) : Binding::unknown;
            }
            Binding summarize_function(const Scope& function, std::size_t end) const
            {
                // Infer a nil-tolerant consumer from its control flow, not its name.
                // Either all work is inside `if arg [and ...] then ... end`, or the
                // function begins `if not arg then return end`.
                auto p = semicolons(function.body_begin);
                if (function.first_parameter.empty())
                    return Binding::unknown;
                Binding consumer = Binding::unknown;
                if (at(p) == "if" && block_end[p] < end && !branching.count(p))
                {
                    auto b = p + 1, e = first_then[p];
                    unparen(b, e);
                    bool has_or = false;
                    for (auto n = b; n < e; ++n)
                        if (at(n) == "or")
                            has_or = true;
                    if (!has_or && at(b) == function.first_parameter &&
                        (b + 1 == e || at(b + 1) == "and") && semicolons(block_end[p] + 1) == end)
                        consumer = Binding::nil_consumer;
                    if (at(b) == "not" && at(b + 1) == function.first_parameter && b + 2 == e &&
                        at(first_then[p] + 1) == "return" && semicolons(first_then[p] + 2) == block_end[p])
                        consumer = Binding::nil_consumer;
                }
                // Infer lookup wrappers by their returned values. Refuse unknown calls,
                // external writes, loops, and stale-ID accounting inside the wrapper.
                std::unordered_map<std::string, std::size_t> locals = {{function.first_parameter, end}};
                std::unordered_set<std::string> objects;
                std::unordered_set<std::size_t> lookup_tokens;
                bool returns_object = false;
                for (auto q = function.body_begin; q < end; ++q)
                {
                    for (auto local = locals.begin(); local != locals.end();)
                        if (local->second <= q)
                        {
                            objects.erase(local->first);
                            local = locals.erase(local);
                        }
                        else
                            ++local;
                    if (at(q) == "function" || at(q) == "for" || at(q) == "while" || at(q) == "repeat")
                        return consumer;
                    const auto lookup = lookup_end(q, function.first_parameter);
                    if (lookup)
                        for (auto n = q; n < lookup; ++n)
                            lookup_tokens.insert(n);
                    if (at(q) == "local")
                    {
                        auto lifetime = end;
                        for (auto n = function.body_begin; n < q; ++n)
                            if ((at(n) == "then" || at(n) == "else" || at(n) == "do" || at(n) == "repeat") &&
                                block_end[n] > q && block_end[n] < lifetime)
                                lifetime = block_end[n];
                        auto n = q + 1;
                        while (name(at(n)))
                        {
                            locals[std::string(at(n))] = lifetime;
                            if (at(n + 1) != ",")
                                break;
                            n += 2;
                        }
                    }
                    if (at(q) == "=")
                    {
                        if (!q || !locals.count(std::string(at(q - 1))) || (q > 1 && (at(q - 2) == "." || at(q - 2) == ":")))
                            return consumer;
                        if (at(q - 1) == function.first_parameter)
                        {
                            const bool unchanged = at(q + 1) == function.first_parameter && !expression_suffix(at(q + 2));
                            const bool numeric = at(q + 1) == "tonumber" && !bound("tonumber") && at(q + 2) == "(" &&
                                                 at(q + 3) == function.first_parameter && at(q + 4) == ")" && !expression_suffix(at(q + 5));
                            if (!unchanged && !numeric)
                                return consumer;
                        }
                        const auto value = lookup_end(q + 1, function.first_parameter);
                        const bool object = (value && !expression_suffix(at(value))) ||
                                            (objects.count(std::string(at(q + 1))) && !expression_suffix(at(q + 2)));
                        if (object)
                            objects.insert(std::string(at(q - 1)));
                        else
                            objects.erase(std::string(at(q - 1)));
                    }
                    if (at(q) == "return")
                    {
                        if (at(q + 1) == "end" || at(q + 1) == ";" || at(q + 1) == "nil")
                            continue;
                        const auto value = lookup_end(q + 1, function.first_parameter);
                        if ((value && !expression_suffix(at(value))) ||
                            (objects.count(std::string(at(q + 1))) && !expression_suffix(at(q + 2))))
                        {
                            returns_object = true;
                            continue;
                        }
                        // The actor shortcut is valid only in an explicit ID == AC_ID arm.
                        bool actor = false;
                        if (at(q + 1) == "db" && !bound("db") && at(q + 2) == "." && at(q + 3) == "actor" && !expression_suffix(at(q + 4)))
                            for (auto n = function.body_begin; n < q; ++n)
                                if (at(n) == "if" && block_end[n] > q && !branching.count(n))
                                {
                                    auto b = n + 1, e = first_then[n];
                                    unparen(b, e);
                                    if (b + 3 == e && at(b) == function.first_parameter && at(b + 1) == "==" && at(b + 2) == "AC_ID")
                                        actor = true;
                                }
                        if (!actor)
                            return consumer;
                    }
                    if (name(at(q)) && at(q + 1) == "(" && at(q) != "if" && at(q) != "elseif" &&
                        at(q) != "return" && at(q) != "not" && at(q) != "and" && at(q) != "or" && !lookup_tokens.count(q))
                    {
                        const bool pure = (at(q) == "type" || at(q) == "tonumber" || at(q) == "callstack") && !bound(at(q)) &&
                                          (q == 0 || (at(q - 1) != "." && at(q - 1) != ":"));
                        if (!pure)
                            return consumer;
                    }
                }
                return returns_object ? Binding::online_lookup : consumer;
            }
            void binding_list(std::size_t p, bool local)
            {
                std::vector<std::size_t> names;
                if (!name(at(p)))
                    return;
                names.push_back(p++);
                while (at(p) == "," && name(at(p + 1)))
                {
                    names.push_back(p + 1);
                    p += 2;
                }
                if (!local && at(p) != "=")
                    return;
                std::vector<Binding> values(names.size(), Binding::unknown);
                if (at(p) == "=")
                {
                    ++p;
                    for (std::size_t n = 0; n < names.size(); ++n)
                    {
                        values[n] = initializer(p);
                        // Only simple initializers are followed to another RHS value.
                        if (at(p) == "alife" && at(p + 1) == "(" && at(p + 2) == ")")
                            p += 3;
                        else
                            p = path_end(p) > p ? path_end(p) : p + 1;
                        if (at(p) != ",")
                            break;
                        ++p;
                    }
                }
                for (std::size_t n = 0; n < names.size(); ++n)
                {
                    declarations.insert(names[n]);
                    // Rebinding a container invalidates previously inferred members.
                    // The first declaration is allowed: member facts also come from
                    // initializer functions that are defined earlier in the chunk.
                    for (auto scope = scopes.rbegin(); scope != scopes.rend(); ++scope)
                    {
                        if (scope->bindings.count(std::string(at(names[n]))))
                        {
                            if (!local || scope == scopes.rbegin())
                            {
                                const auto prefix = std::to_string(scope->identity) + ":" + std::string(at(names[n])) + ".";
                                for (const auto& member : members)
                                    if (member.first.compare(0, prefix.size(), prefix) == 0)
                                        ambiguous_members.insert(member.first);
                            }
                            break;
                        }
                    }
                    if (local)
                        scopes.back().bindings[std::string(at(names[n]))] = values[n];
                    else
                        assign(at(names[n]), values[n]);
                }
            }
            std::string receiver(std::size_t p, std::string_view id) const
            {
                const bool condition = at(p) == "if";
                std::string_view object_variable;
                if (at(p) == "if")
                {
                    ++p;
                    while (at(p) == "(")
                        ++p;
                }
                else
                {
                    if (at(p) == "local")
                        ++p;
                    if (!name(at(p)) || at(p + 1) != "=")
                        return {};
                    object_variable = at(p);
                    p += 2;
                    while (at(p) == "(")
                        ++p;
                }
                // Vacancy searches enumerate absent IDs and must remain numeric. Reject
                // direct negative tests and assignments immediately followed by one.
                auto vacancy_test = [&](std::size_t end)
                {
                    while (at(end) == ")" || at(end) == ";")
                        ++end;
                    if (condition)
                        return at(end) == "==" && (at(end + 1) == "nil" || at(end + 1) == "false");
                    if (at(end) != "if")
                        return false;
                    ++end;
                    while (at(end) == "(")
                        ++end;
                    if (at(end) == "not")
                        return at(end + 1) == object_variable;
                    if (at(end++) != object_variable)
                        return false;
                    while (at(end) == ")")
                        ++end;
                    return at(end) == "==" && (at(end + 1) == "nil" || at(end + 1) == "false");
                };
                auto supported_end = [&](std::size_t end)
                {
                    while (at(end) == ")")
                        ++end;
                    if (!condition)
                        return !expression_suffix(at(end)) && !vacancy_test(end);
                    if (at(end) == "~=" && at(end + 1) == "nil")
                        end += 2;
                    while (at(end) == ")")
                        ++end;
                    return at(end) == "then";
                };
                auto online_lookup = [&](std::size_t start)
                {
                    if (binding(at(start)) == Binding::online_lookup)
                        return at(start + 1) == "(" && at(start + 2) == id && at(start + 3) == ")" && supported_end(start + 4);
                    return at(start) == "level" && !bound("level") && at(start + 1) == "." &&
                           at(start + 2) == "object_by_id" && at(start + 3) == "(" &&
                           at(start + 4) == id && at(start + 5) == ")" && supported_end(start + 6);
                };
                if (online_lookup(p))
                    return "alife()";
                if (binding(at(p)) == Binding::object_method && at(p + 1) == "(" && alias(at(p + 2)) &&
                    at(p + 3) == "," && at(p + 4) == id && at(p + 5) == ")" && supported_end(p + 6))
                    return "alife()";
                // Radio and similar mods prefer their Lua cache, then query the engine:
                // st[id] and st[id].object or level.object_by_id(id). Accept qualified
                // cache names too (db.storage), requiring the same cache and ID twice.
                if (!condition && name(at(p)))
                {
                    auto bracket = p + 1;
                    while (at(bracket) == "." && name(at(bracket + 1)))
                        bracket += 2;
                    if (at(bracket) == "[" && at(bracket + 1) == id && at(bracket + 2) == "]" && at(bracket + 3) == "and")
                    {
                        auto next = bracket + 4;
                        bool same_cache = true;
                        for (auto token = p; token < bracket; ++token, ++next)
                            if (at(token) != at(next))
                                same_cache = false;
                        if (same_cache && at(next) == "[" && at(next + 1) == id && at(next + 2) == "]" &&
                            at(next + 3) == "." && at(next + 4) == "object" && at(next + 5) == "or" && online_lookup(next + 6))
                            return "alife()";
                    }
                }
                if (at(p) == "alife_object" && !bound("alife_object") && !bound("alife") &&
                    at(p + 1) == "(" && at(p + 2) == id && at(p + 3) == ")")
                    return supported_end(p + 4) ? "alife()" : std::string();
                std::string object;
                if (at(p) == "alife" && !bound("alife") && at(p + 1) == "(" && at(p + 2) == ")")
                {
                    object = "alife()";
                    p += 3;
                }
                else
                {
                    const auto end = path_end(p);
                    if (end == p || path_binding(p, end) != Binding::simulator)
                        return {};
                    object = "alife()";
                    p = end;
                }
                return at(p) == ":" && at(p + 1) == "object" && at(p + 2) == "(" &&
                               at(p + 3) == id && at(p + 4) == ")" && supported_end(p + 5)
                           ? object
                           : std::string();
            }
            std::size_t lookup_end(std::size_t p, std::string_view id, unsigned depth = 0) const
            {
                if (depth > 8)
                    return 0;
                const auto bracket = path_end(p);
                if (bracket > p && at(bracket) == "[" && at(bracket + 1) == id && at(bracket + 2) == "]" && at(bracket + 3) == "and")
                {
                    auto next = bracket + 4;
                    bool same = true;
                    for (auto n = p; n < bracket; ++n, ++next)
                        if (at(n) != at(next))
                            same = false;
                    if (same && at(next) == "[" && at(next + 1) == id && at(next + 2) == "]" &&
                        at(next + 3) == "." && at(next + 4) == "object" && at(next + 5) == "or")
                        return lookup_end(next + 6, id, depth + 1);
                }
                if (((at(p) == "alife_object" && !bound("alife_object")) || binding(at(p)) == Binding::online_lookup) &&
                    at(p + 1) == "(" && at(p + 2) == id && at(p + 3) == ")")
                    return p + 4;
                if (at(p) == "level" && !bound("level") && at(p + 1) == "." && at(p + 2) == "object_by_id" &&
                    at(p + 3) == "(" && at(p + 4) == id && at(p + 5) == ")")
                    return p + 6;
                if (binding(at(p)) == Binding::object_method && at(p + 1) == "(" && alias(at(p + 2)) &&
                    at(p + 3) == "," && at(p + 4) == id && at(p + 5) == ")")
                    return p + 6;
                auto q = p;
                if (at(q) == "alife" && !bound("alife") && at(q + 1) == "(" && at(q + 2) == ")")
                    q += 3;
                else
                {
                    q = path_end(p);
                    if (q == p || path_binding(p, q) != Binding::simulator)
                        return 0;
                }
                return at(q) == ":" && at(q + 1) == "object" && at(q + 2) == "(" &&
                               at(q + 3) == id && at(q + 4) == ")"
                           ? q + 5
                           : 0;
            }
            std::size_t path_end(std::size_t p) const
            {
                if (!name(at(p)))
                    return p;
                ++p;
                while (at(p) == "." && name(at(p + 1)))
                    p += 2;
                return p;
            }
            bool cache_guard(std::size_t begin, std::size_t end, std::string_view id) const
            {
                unparen(begin, end);
                if (at(begin++) != "not")
                    return false;
                unparen(begin, end);
                if ((at(begin) == "rawget" && !bound("rawget")) || binding(at(begin)) == Binding::raw_get)
                {
                    if (at(begin + 1) != "(")
                        return false;
                    const auto p = path_end(begin + 2);
                    return at(p) == "," && at(p + 1) == id && at(p + 2) == ")" && p + 3 == end;
                }
                const auto p = path_end(begin);
                return p > begin && at(p) == "[" && at(p + 1) == id && at(p + 2) == "]" && p + 3 == end;
            }
            bool scan_prefix(std::size_t p, std::size_t end, std::string_view id, unsigned depth = 0)
            {
                if (depth > 32)
                    return false;
                p = semicolons(p);
                if (p >= end)
                    return false;
                if (!receiver(p, id).empty())
                    return true;
                if (binding(at(p)) == Binding::nil_consumer && at(p + 1) == "(")
                {
                    const auto lookup = lookup_end(p + 2, id);
                    if (lookup && at(lookup) == ")" && semicolons(lookup + 1) == end)
                        return true;
                }
                if (at(p) == "local" && name(at(p + 1)) && at(p + 1) != id && at(p + 2) == "=")
                {
                    const auto value = initializer(p + 3);
                    if (value == Binding::unknown)
                        return false;
                    auto next = p + 4;
                    if (at(p + 3) == "alife" && at(p + 4) == "(" && at(p + 5) == ")")
                        next = p + 6;
                    else
                        next = path_end(p + 3);
                    binding_list(p + 1, true);
                    return scan_prefix(next, end, id, depth + 1);
                }
                if (at(p) != "if" || first_then[p] >= end || block_end[p] >= end || branching.count(p))
                    return false;
                auto begin_condition = p + 1, end_condition = first_then[p];
                unparen(begin_condition, end_condition);
                // An iteration-independent capacity check may precede a guarded lookup.
                const auto count_end = path_end(begin_condition + 1);
                if (at(begin_condition) == "#" && count_end > begin_condition + 1 && at(count_end) == ">=" &&
                    count_end + 2 == end_condition && at(count_end + 1) != id && at(first_then[p] + 1) == "break" &&
                    semicolons(first_then[p] + 2) == block_end[p])
                    return scan_prefix(block_end[p] + 1, end, id, depth + 1);
                if (cache_guard(begin_condition, end_condition, id) && semicolons(block_end[p] + 1) == end)
                    return scan_prefix(first_then[p] + 1, block_end[p], id, depth + 1);
                return false;
            }
            bool scan_body(std::size_t begin, std::size_t end, std::string_view id)
            {
                // Speculative prefix declarations must not leak into the real token walk.
                auto saved_scopes = scopes;
                auto saved_declarations = declarations;
                scopes.push_back(Scope{});
                const bool matched = scan_prefix(begin, end, id);
                scopes = std::move(saved_scopes);
                declarations = std::move(saved_declarations);
                return matched;
            }
            void consider(std::size_t begin)
            {
                std::size_t p = begin + 1;
                if (!name(at(p)) || at(p + 1) != "=")
                    return;
                const auto id = at(p);
                p += 2;
                if ((!integer(at(p), 0) && !integer(at(p), 1)) || at(p + 1) != ",")
                    return;
                const bool actor = integer(at(p), 0);
                p += 2;
                if (!integer(at(p), 65534) && !integer(at(p), 65535))
                    return;
                ++p;
                if (at(p) == ",")
                {
                    ++p;
                    if (at(p) == "+")
                        ++p;
                    if (!integer(at(p++), 1))
                        return;
                }
                if (at(p) != "do")
                    return;
                std::size_t line = 1;
                for (std::size_t i = 0; i < tokens[begin].begin; ++i)
                    if (source[i] == '\n' || (source[i] == '\r' && (i + 1 == source.size() || source[i + 1] != '\n')))
                        ++line;
                const bool shadowed_simulator = alias("alife");
                if (!scan_body(p + 1, block_end[begin], id) || (bound("alife") && !shadowed_simulator) ||
                    (shadowed_simulator && bound("_G")))
                {
                    result.diagnostics.push_back({line, "unsupported object scan or unresolved/shadowed binding", {}, {}});
                    return;
                }
                result.source.append(source.substr(copied, tokens[begin].begin - copied));
                // Optimized mods may declare `local alife = alife()`. In that scope
                // only the global accessor is callable; the localized value is userdata.
                const auto accessor = shadowed_simulator ? "_G.alife()" : "alife()";
                std::string replacement = "for __, " + std::string(id) + " in ipairs(" + accessor + ":object_ids(false, " +
                                          (actor ? "true" : "false") + ")) do";
                result.source += replacement;
                // Relocate only header trivia after 'do', retaining comments and exact
                // line endings. The first body token stays on its original source line.
                for (auto i = begin; i < p; ++i)
                    result.source.append(source.substr(tokens[i].end, tokens[i + 1].begin - tokens[i].end));
                copied = tokens[p].end;
                result.diagnostics.push_back({line, {}, std::string(source.substr(tokens[begin].begin, tokens[p].end - tokens[begin].begin)), std::move(replacement)});
            }

        public:
            explicit Rewriter(std::string_view text) : source(text), tokens(tokenize(text))
            {
                index_blocks();
            }
            void walk(bool rewrite_loops)
            {
                unsigned table_depth = 0;
                for (std::size_t p = 0; p < tokens.size(); ++p)
                {
                    const auto s = at(p);
                    if (s == "{")
                        ++table_depth;
                    if (s == "}" && table_depth)
                        --table_depth;
                    if (s == "local")
                    {
                        if (at(p + 1) == "function")
                        {
                            scopes.back().bindings[std::string(at(p + 2))] = Binding::unknown;
                            declarations.insert(p + 2);
                        }
                        else
                            binding_list(p + 1, true);
                    }
                    else if (s == "function")
                    {
                        // A named declaration can replace a previously known alias.
                        if (name(at(p + 1)) && at(p + 2) == "(" && !declarations.count(p + 1))
                            assign(at(p + 1), Binding::unknown);
                        scopes.push_back(Scope{Scope::function});
                        scopes.back().identity = p + 1;
                        if (name(at(p + 1)) && at(p + 2) == "(")
                            scopes.back().function_name = std::string(at(p + 1));
                        auto params = p + 1;
                        while (params < tokens.size() && at(params) != "(")
                        {
                            if (at(params) == ":")
                                scopes.back().bindings["self"] = Binding::unknown;
                            ++params;
                        }
                        while (++params < tokens.size() && at(params) != ")")
                            if (name(at(params)))
                            {
                                if (scopes.back().first_parameter.empty())
                                    scopes.back().first_parameter = std::string(at(params));
                                scopes.back().bindings[std::string(at(params))] = Binding::unknown;
                                declarations.insert(params);
                            }
                        scopes.back().body_begin = params + 1;
                    }
                    else if (s == "for")
                    {
                        if (rewrite_loops)
                            consider(p);
                        scopes.push_back(Scope{Scope::loop, true});
                        scopes.back().identity = p + 1;
                        for (auto n = p + 1; name(at(n)); n += 2)
                        {
                            scopes.back().bindings[std::string(at(n))] = Binding::unknown;
                            declarations.insert(n);
                            if (at(n + 1) != ",")
                                break;
                        }
                    }
                    else if (s == "do")
                    {
                        if (scopes.back().awaiting_do)
                            scopes.back().awaiting_do = false;
                        else
                        {
                            scopes.push_back(Scope{});
                            scopes.back().identity = p + 1;
                        }
                    }
                    else if (s == "then" || s == "repeat")
                    {
                        scopes.push_back(Scope{});
                        scopes.back().identity = p + 1;
                    }
                    else if (s == "else")
                    {
                        pop_scope();
                        scopes.push_back(Scope{});
                        scopes.back().identity = p + 1;
                    }
                    else if (s == "elseif" || s == "end" || s == "until")
                        pop_scope(s == "end" ? p : 0);
                    else if (!table_depth && name(s) && !declarations.count(p) &&
                             (p == 0 || (at(p - 1) != "." && at(p - 1) != ":")))
                    {
                        const auto end = path_end(p);
                        if (end > p + 1 && at(end) == "=")
                        {
                            const auto key = member_key(p, end);
                            const auto value = initializer(end + 1);
                            const auto inserted = members.emplace(key, value);
                            if (!inserted.second && inserted.first->second != value)
                                ambiguous_members.insert(key);
                        }
                        else
                            binding_list(p, false);
                    }
                }
            }
            Result run()
            {
                // Collect factory-backed table members before rewriting. Conflicting
                // assignments, including ones in later function definitions, invalidate
                // the inferred member type. Lexical owner IDs keep shadowed tables apart.
                walk(false);
                scopes = {Scope{Scope::root}};
                declarations.clear();
                walk(true);
                if (copied)
                    result.source.append(source.substr(copied));
                return std::move(result);
            }
        };
    } // namespace detail

    inline Result rewrite(std::string_view source)
    {
        if (source.empty() || static_cast<unsigned char>(source.front()) == 0x1b)
            return {};
        return detail::Rewriter(source).run();
    }
} // namespace script_object_ids
