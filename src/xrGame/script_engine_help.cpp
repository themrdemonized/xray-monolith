////////////////////////////////////////////////////////////////////////////
//	Module 		: script_engine_help.cpp
//	Created 	: 01.04.2004
//  Modified 	: 01.04.2004
//	Author		: Dmitriy Iassenev
//	Description : Script Engine help
////////////////////////////////////////////////////////////////////////////

#include "pch_script.h"

// Built in every configuration (the lua_help console command). luabind records the C++ signature of
// every exported function and constructor overload, and the type of every property, unless
// LUABIND_NO_SIGNATURES is defined (luabind's config.hpp); without them lua_help lists the names,
// with "(...)" in place of each overload's parameters. luabind writes the types as lua_help prints
// them (signature_type_text()). Every line is a Msg() of its own: Msg() formats into a fixed buffer,
// which a class's or a method's whole output could overflow.
#ifdef LUABIND_SIGNATURES
#define LUA_HELP_SIGNATURE(rep, L, str) (rep).get_signature(L, str)
#define LUA_HELP_DOC(x) ((x).doc())
#else
#define LUA_HELP_SIGNATURE(rep, L, str) ((str) = "(...)")
#define LUA_HELP_DOC(x) ((LPCSTR) nullptr)
#endif

// A doc string given at registration (luabind's .doc()), as "// <line>" lines above the entry it
// documents, at its indentation: appended to out, each line followed by "\n".
static void append_doc(xr_string& out, LPCSTR doc, LPCSTR indent)
{
    if (!doc)
        return;
    for (LPCSTR line = doc;;)
    {
        LPCSTR end = strchr(line, '\n');
        const size_t length = end ? size_t(end - line) : xr_strlen(line);
        out.append(indent);
        out.append(length ? "// " : "//");
        out.append(line, length);
        out.append("\n");
        if (!end)
            break;
        line = end + 1;
    }
}

// text of several lines printed to the log, a Msg() per line; before: printed before the first line
static void print_lines(const xr_string& text, LPCSTR before = "")
{
    for (size_t begin = 0;;)
    {
        const size_t end = text.find('\n', begin);
        Msg("%s%s", begin ? "" : before, text.substr(begin, end == xr_string::npos ? xr_string::npos : end - begin).c_str());
        if (end == xr_string::npos)
            break;
        begin = end + 1;
    }
}

// a doc string printed to the log, above its entry; before: printed before the first line
static void print_doc(LPCSTR doc, LPCSTR indent, LPCSTR before = "")
{
    if (!doc)
        return;
    xr_string lines;
    append_doc(lines, doc, indent);
    lines.pop_back(); // the last "\n"
    print_lines(lines, before);
}

#ifndef BOOST_NO_STRINGSTREAM
//#	include <sstream>
#else
//#	include <strstream>
#endif

xr_string to_string(::luabind::object const& o)
{
    using namespace luabind;
    if (o.type() == LUA_TSTRING)
        return object_cast<::luabind::internal_string>(o).c_str();
    lua_State* L = o.lua_state();

    if (o.type() == LUA_TNUMBER)
    {
        char buffer[_CVTBUFSIZE];
        _gcvt_s(buffer, object_cast<float>(o), 16);
        return buffer;
    }

    return xr_string("<") + lua_typename(L, o.type()) + ">";
}

void strreplaceall(xr_string& str, LPCSTR S, LPCSTR N)
{
    LPCSTR A;
    int S_len = xr_strlen(S);
    while ((A = strstr(str.c_str(), S)) != 0)
        str.replace(A - str.c_str(), S_len, N);
}

// A Lua class field's value as lua_help prints it after "name = ": a string quoted, with '"', '\' and
// control characters escaped Lua style (\n, \r, \t, other ones as \ddd), so that it stays on one line
// and none of it reads as another line of lua_help output; cut after max_value_chars characters, with
// "..." after the closing quote, so one field can't flood the log. A boolean as true/false, anything
// else as to_string() does.
static const size_t max_value_chars = 200;
static xr_string value_to_string(::luabind::object const& o)
{
    if (o.type() == LUA_TBOOLEAN)
        return ::luabind::object_cast<bool>(o) ? "true" : "false";
    if (o.type() != LUA_TSTRING)
        return to_string(o);
    lua_State* L = o.lua_state();
    o.pushvalue();
    size_t length = 0;
    LPCSTR str = lua_tolstring(L, -1, &length);
    xr_string s = "\"";
    for (size_t i = 0; i < length && i < max_value_chars; ++i)
    {
        const unsigned char c = (unsigned char)str[i];
        switch (c)
        {
        case '"':
            s.append("\\\"");
            break;
        case '\\':
            s.append("\\\\");
            break;
        case '\n':
            s.append("\\n");
            break;
        case '\r':
            s.append("\\r");
            break;
        case '\t':
            s.append("\\t");
            break;
        default:
            if (c < 0x20 || c == 0x7f)
            {
                string16 code;
                xr_sprintf(code, "\\%03u", u32(c));
                s.append(code);
            }
            else
                s.push_back(char(c));
        }
    }
    s.append(length > max_value_chars ? "\"..." : "\"");
    lua_pop(L, 1);
    return s;
}

// a member that isn't a luabind method: a Lua function (a Lua class's method) as "    function name(...);",
// any other value as "    name = value;" (value_to_string())
static xr_string other_member_to_string(::luabind::object const& e, LPCSTR function_signature)
{
    xr_string s = function_signature;
    if (e.type() == LUA_TFUNCTION)
        return s + "(...);";
    const xr_string::size_type f = s.find("function ");
    if (f != xr_string::npos)
        s.erase(f, xr_strlen("function "));
    return s + " = " + value_to_string(e) + ";";
}

// a method's overloads, each after its doc lines, "\n" between lines (print_lines())
xr_string member_to_string(::luabind::object const& e, LPCSTR function_signature)
{
    using namespace luabind;
    lua_State* L = e.lua_state();

    if (e.type() == LUA_TFUNCTION)
    {
        e.pushvalue();
        detail::stack_pop p(L, 1);

        {
            if (lua_getupvalue(L, -1, 3) == 0)
                return other_member_to_string(e, function_signature);
            detail::stack_pop p2(L, 1);
            if (lua_touserdata(L, -1) != reinterpret_cast<void*>(0x1337))
                return other_member_to_string(e, function_signature);
        }

        // #ifdef BOOST_NO_STRINGSTREAM
        // 		std::strstream s;
        // #else
        // 		std::stringstream s;
        // #endif
        xr_string s = "";

        {
            lua_getupvalue(L, -1, 2);
            detail::stack_pop p2(L, 1);
        }

        {
            lua_getupvalue(L, -1, 1);
            detail::stack_pop p2(L, 1);
            detail::method_rep* m = static_cast<detail::method_rep*>(lua_touserdata(L, -1));

            for (std::vector<detail::overload_rep>::const_iterator i = m->overloads().begin();
                 i != m->overloads().end(); ++i)
            {
                ::luabind::internal_string str;
                LUA_HELP_SIGNATURE(*i, L, str);
                if (i != m->overloads().begin())
                    s += "\n";
                append_doc(s, LUA_HELP_DOC(*i), "    ");

                s += function_signature;
                s += str.c_str();
                s += ";";
            }
        }
#ifdef BOOST_NO_STRINGSTREAM
        s += "\n"; // std::ends;
#endif
        return s;
    }

    return other_member_to_string(e, function_signature);
}

void print_class(lua_State* L, ::luabind::detail::class_rep* crep)
{
    xr_string S;
    // print class and bases
    {
        print_doc(LUA_HELP_DOC(*crep), "");
        S = (crep->get_class_type() != ::luabind::detail::class_rep::cpp_class) ? "LUA class " : "C++ class ";
        S.append(crep->name());
        typedef ::luabind::internal_vector<::luabind::detail::class_rep::base_info> BASES;
        const BASES& bases = crep->bases();
        BASES::const_iterator I = bases.begin(), B = I;
        BASES::const_iterator E = bases.end();
        if (B != E)
            S.append(" : ");
        for (; I != E; ++I)
        {
            if (I != B)
                S.append(",");
            S.append((*I).base->name());
        }
        Msg("%s {", S.c_str());
    }
    // print class constants
    {
        const ::luabind::detail::class_rep::STATIC_CONSTANTS& constants = crep->static_constants();
        ::luabind::detail::class_rep::STATIC_CONSTANTS::const_iterator I = constants.begin();
        ::luabind::detail::class_rep::STATIC_CONSTANTS::const_iterator E = constants.end();
        for (; I != E; ++I)
        {
#if defined(LUABIND_SIGNATURES) && !defined(USE_NATIVE_LUA_STRINGS)
            const auto doc = crep->static_constant_docs().find((*I).first);
            if (doc != crep->static_constant_docs().end())
                print_doc(doc->second, "    ");
#endif
#ifndef USE_NATIVE_LUA_STRINGS
            Msg("    const %s = %d;", (*I).first, (*I).second);
#else
            Msg("    const %s = %d;", getstr((*I).first.m_object), (*I).second);
#endif
        }
        if (!constants.empty())
            Msg("    ");
    }
    // print class properties
    {
#ifndef USE_NATIVE_LUA_STRINGS
        typedef ::luabind::internal_map<const char*, ::luabind::detail::class_rep::callback, ::luabind::detail::ltstr> PROPERTIES;
#else
        typedef ::luabind::detail::class_rep::callback_map PROPERTIES;
#endif
        // properties() are the getters; a property without a setter is read-only
        const PROPERTIES& properties = crep->properties();
        PROPERTIES::const_iterator I = properties.begin();
        PROPERTIES::const_iterator E = properties.end();
        for (; I != E; ++I)
        {
            LPCSTR readonly = (crep->m_setters.find((*I).first) == crep->m_setters.end()) ? "readonly " : "";
            xr_string type;
#ifdef LUABIND_SIGNATURES
            print_doc((*I).second.doc, "    ");
            if ((*I).second.sig)
            {
                ::luabind::internal_string luaS;
                (*I).second.sig(L, luaS);
                type.assign(luaS.c_str());
                type.append(" ");
            }
#endif
#ifndef USE_NATIVE_LUA_STRINGS
            Msg("    %sproperty %s%s;", readonly, type.c_str(), (*I).first);
#else
            Msg("    %sproperty %s%s;", readonly, type.c_str(), getstr((*I).first.m_object));
#endif
        }
        if (!properties.empty())
            Msg("    ");
    }
    // print class constructors
    {
        typedef ::luabind::internal_vector<::luabind::detail::construct_rep::overload_t> Constructors;
        const Constructors& constructors = crep->constructors().overloads;
        Constructors::const_iterator I = constructors.begin();
        Constructors::const_iterator E = constructors.end();
        for (; I != E; ++I)
        {
            print_doc(LUA_HELP_DOC(*I), "    ");
            ::luabind::internal_string luaS;
            LUA_HELP_SIGNATURE(*I, L, luaS);
            Msg("    %s %s;", crep->name(), luaS.c_str());
        }
        if (!constructors.empty())
            Msg("    ");
    }
    // print class methods
    {
        crep->get_table(L);
        ::luabind::object table(L);
        table.set();
        for (::luabind::object::iterator i = table.begin(); i != table.end(); ++i)
        {
            ::luabind::object object = *i;
            xr_string S;
            S = "    function ";
            S.append(to_string(i.key()).c_str());

            strreplaceall(S, "function __add", "operator +");
            strreplaceall(S, "function __sub", "operator -");
            strreplaceall(S, "function __mul", "operator *");
            strreplaceall(S, "function __div", "operator /");
            strreplaceall(S, "function __pow", "operator ^");
            strreplaceall(S, "function __lt", "operator <");
            strreplaceall(S, "function __le", "operator <=");
            strreplaceall(S, "function __gt", "operator >");
            strreplaceall(S, "function __ge", "operator >=");
            strreplaceall(S, "function __eq", "operator ==");
            print_lines(member_to_string(object, S.c_str()));
        }
    }
    Msg("};\n");
}

// The tables listed under each table (by address): every table reachable from _G, under its shortest
// name. Found breadth first, so a table is named by its shallowest path whatever the iteration order:
// an engine namespace (a global) under its own name, not under a script module that keeps a reference
// to it. Script modules reference each other (and _G): each table is taken once, so the walk ends.
// Two names for one table at the same depth list it once, under the name met first. A table met first
// under _G or package (package.loaded holds every module) isn't listed at all. Tables deeper than
// max_namespace_depth aren't followed: engine namespaces are one or two levels deep, and a long chain
// of script data tables would otherwise nest print_free_functions as deep.
static const u32 max_namespace_depth = 8;
typedef xr_map<const void*, xr_vector<std::pair<xr_string, ::luabind::object>>> namespace_children;

static void find_namespaces(lua_State* L, const ::luabind::object& globals, namespace_children& children)
{
    xr_set<const void*> visited;
    xr_vector<std::pair<::luabind::object, u32>> queue; // a table and its depth
    queue.push_back(std::make_pair(globals, 0u));
    globals.pushvalue();
    visited.insert(lua_topointer(L, -1));
    lua_pop(L, 1);

    for (size_t q = 0; q < queue.size(); ++q)
    {
        if (queue[q].second >= max_namespace_depth)
            continue;
        const ::luabind::object parent = queue[q].first; // a copy: queue may grow below
        const u32 depth = queue[q].second;
        parent.pushvalue();
        const void* parent_key = lua_topointer(L, -1);
        lua_pushnil(L);
        while (lua_next(L, -2) != 0)
        {
            if (lua_type(L, -1) == LUA_TTABLE && lua_type(L, -2) == LUA_TSTRING && visited.insert(lua_topointer(L, -1)).second)
            {
                LPCSTR S = lua_tostring(L, -2);
                if (xr_strcmp("_G", S) && xr_strcmp("package", S))
                {
                    lua_pushvalue(L, -1);
                    ::luabind::object child(L);
                    child.set(); // pops the copy
                    children[parent_key].emplace_back(xr_string(S), child);
                    queue.push_back(std::make_pair(child, depth + 1));
                }
            }
            lua_pop(L, 1);
        }
        lua_pop(L, 1);
    }
}

void print_free_functions(lua_State* L, const ::luabind::object& object, LPCSTR header, const xr_string& indent, const namespace_children& children)
{
    // the header: before the first own function, or up front for a documented namespace (one that
    // holds only child namespaces or classes too); a namespace without either prints only its children
#ifdef LUABIND_SIGNATURES
    object.pushvalue();
    LPCSTR doc = ::luabind::get_namespace_doc(L, -1); // namespace_::doc(), module_::doc()
    lua_pop(L, 1);
#else
    LPCSTR doc = nullptr;
#endif
    bool opened = false;
    auto open_header = [&]()
    {
        if (opened)
            return;
        opened = true;
        if (doc)
        {
            print_doc(doc, indent.c_str(), "\n");
            Msg("%snamespace %s {", indent.c_str(), header);
        }
        else
            Msg("\n%snamespace %s {", indent.c_str(), header);
    };
    if (doc)
        open_header();
    ::luabind::object::iterator I = object.begin();
    ::luabind::object::iterator E = object.end();
    for (; I != E; ++I)
    {
        if ((*I).type() != LUA_TFUNCTION)
            continue;
        (*I).pushvalue();
        ::luabind::detail::free_functions::function_rep* rep = 0;
        if (lua_iscfunction(L, -1))
        {
            if (lua_getupvalue(L, -1, 2) != 0)
            {
                // check the magic number that identifies luabind's functions
                if (lua_touserdata(L, -1) == (void*)0x1337)
                {
                    if (lua_getupvalue(L, -2, 1) != 0)
                    {
                        open_header();
                        rep = static_cast<::luabind::detail::free_functions::function_rep*>(lua_touserdata(L, -1));
                        std::vector<::luabind::detail::free_functions::overload_rep>::const_iterator i = rep->overloads().begin();
                        std::vector<::luabind::detail::free_functions::overload_rep>::const_iterator e = rep->overloads().end();
                        for (; i != e; ++i)
                        {
                            print_doc(LUA_HELP_DOC(*i), (indent + "    ").c_str());
                            ::luabind::internal_string luaS;
                            LUA_HELP_SIGNATURE(*i, L, luaS);
                            Msg("    %sfunction %s%s;", indent.c_str(), rep->name(), luaS.c_str());
                        }
                        lua_pop(L, 1);
                    }
                }
                lua_pop(L, 1);
            }
        }
        lua_pop(L, 1);
    }
    {
        object.pushvalue();
        namespace_children::const_iterator own = children.find(lua_topointer(L, -1));
        lua_pop(L, 1);
        if (own != children.end())
        {
            xr_string _indent = indent;
            _indent.append("    ");
            for (const auto& child : own->second)
                print_free_functions(L, child.second, child.first.c_str(), _indent, children);
        }
    }
    if (opened)
        Msg("%s};", indent.c_str());
}

void print_help(lua_State* L)
{
    Msg("\nList of the classes exported to LUA\n");
    ::luabind::detail::class_registry::get_registry(L)->iterate_classes(L, &print_class);
    Msg("End of list of the classes exported to LUA\n");
    Msg("\nList of the namespaces exported to LUA\n");
    ::luabind::object globals = ::luabind::get_globals(L);
    namespace_children children;
    find_namespaces(L, globals, children);
    print_free_functions(L, globals, "", "", children);
    Msg("End of list of the namespaces exported to LUA\n");
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////
