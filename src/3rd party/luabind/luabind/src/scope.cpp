#include "luabind_api.h"
// Copyright (c) 2004 Daniel Wallin and Arvid Norberg

// Permission is hereby granted, free of charge, to any person obtaining a
// copy of this software and associated documentation files (the "Software"),
// to deal in the Software without restriction, including without limitation
// the rights to use, copy, modify, merge, publish, distribute, sublicense,
// and/or sell copies of the Software, and to permit persons to whom the
// Software is furnished to do so, subject to the following conditions:

// The above copyright notice and this permission notice shall be included
// in all copies or substantial portions of the Software.

// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF
// ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED
// TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A
// PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT
// SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR
// ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN
// ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE
// OR OTHER DEALINGS IN THE SOFTWARE.
#include <cassert>

#include <luabind/lua_include.hpp>
#include <luabind/error.hpp>
#include <luabind/scope.hpp>
#include <luabind/detail/stack_utils.hpp>

namespace luabind { namespace detail {

    registration::registration()
        : m_next(nullptr)
    {
    }

    registration::~registration()
    {
        luabind_delete	(m_next);
    }

    } // namespace detail
    
    scope::scope() noexcept
        : m_chain(nullptr)
    {
    }
    
    scope::scope(detail::registration* reg) noexcept
        : m_chain(reg)
    {
    }

    scope::~scope()
    {
        luabind_delete	(m_chain);
    }
    
    scope&& scope::operator,(scope&& s) &&
    {
        if (!m_chain) 
        {
            m_chain = s.m_chain;
            s.m_chain = nullptr;
            return std::move(*this);
        }
        
        for (detail::registration* c = m_chain;; c = c->m_next)
        {
            if (!c->m_next)
            {
                c->m_next = s.m_chain;
                s.m_chain = nullptr;
                break;
            }
        }

        return std::move(*this);
    }

    scope&& scope::doc([[maybe_unused]] const char* text) &&
    {
#ifdef LUABIND_SIGNATURES
        if (detail::registration* last = m_chain)
        {
            while (last->m_next) last = last->m_next;
            last->set_doc(text);
        }
#endif
        return std::move(*this);
    }

    scope&& scope::args([[maybe_unused]] const char* names) &&
    {
#ifdef LUABIND_SIGNATURES
        if (detail::registration* last = m_chain)
        {
            while (last->m_next) last = last->m_next;
            last->set_args(names);
        }
#endif
        return std::move(*this);
    }

    void scope::register_(lua_State* L) const
    {
		if (::luabind::get_pregister_callback()) ::luabind::get_pregister_callback()(L, true);

        for (detail::registration* r = m_chain; r != nullptr; r = r->m_next)
            r->register_(L);

        if (::luabind::get_pregister_callback()) ::luabind::get_pregister_callback()(L, false);
    }

} // namespace luabind

namespace luabind {
    
    module_::module_(lua_State* L, char const* name = 0)
        : m_state(L)
        , m_name(name)
    {
    }

    void module_::push_global_table()
    {
        if (m_name)
        {
            lua_pushstring(m_state, m_name);
            lua_gettable(m_state, LUA_GLOBALSINDEX);

            if (!lua_istable(m_state, -1))
            {
                lua_pop(m_state, 1);

                lua_newtable(m_state);
                lua_pushstring(m_state, m_name);
                lua_pushvalue(m_state, -2);
                lua_settable(m_state, LUA_GLOBALSINDEX);
            }
        }
		else { lua_pushvalue(m_state, LUA_GLOBALSINDEX); }

#ifdef LUABIND_SIGNATURES
        if (m_name && m_doc)
            detail::set_namespace_doc(m_state, -1, m_doc);
#endif
	}

#ifdef LUABIND_SIGNATURES
    namespace
    {
        // its address keys the table of namespace docs in the registry: { [namespace table] = doc }
        char namespace_docs_key;

        // pushes the table of namespace docs (nil if there is none and create is false)
        void push_namespace_docs(lua_State* L, bool create)
        {
            lua_pushlightuserdata(L, &namespace_docs_key);
            lua_rawget(L, LUA_REGISTRYINDEX);
            if (lua_istable(L, -1) || !create)
                return;
            lua_pop(L, 1);
            lua_newtable(L);
            lua_newtable(L); // weak keys: a doc doesn't keep its namespace table alive
            lua_pushstring(L, "__mode");
            lua_pushstring(L, "k");
            lua_rawset(L, -3);
            lua_setmetatable(L, -2);
            lua_pushlightuserdata(L, &namespace_docs_key);
            lua_pushvalue(L, -2);
            lua_rawset(L, LUA_REGISTRYINDEX);
        }

        int absolute_index(lua_State* L, int index)
        {
            return (index < 0 && index > LUA_REGISTRYINDEX) ? lua_gettop(L) + index + 1 : index;
        }
    }

    void detail::set_namespace_doc(lua_State* L, int index, const char* doc)
    {
        index = absolute_index(L, index);
        push_namespace_docs(L, true);
        lua_pushvalue(L, index);
        lua_pushlightuserdata(L, const_cast<char*>(doc));
        lua_rawset(L, -3);
        lua_pop(L, 1);
    }

    const char* get_namespace_doc(lua_State* L, int index)
    {
        index = absolute_index(L, index);
        push_namespace_docs(L, false);
        const char* doc = nullptr;
        if (lua_istable(L, -1))
        {
            lua_pushvalue(L, index);
            lua_rawget(L, -2);
            doc = static_cast<const char*>(lua_touserdata(L, -1));
            lua_pop(L, 1);
        }
        lua_pop(L, 1);
        return doc;
    }
#endif

    struct namespace_::registration_ : detail::registration
    {
        registration_(char const* name)
            : m_name(name)
        {
        }

        void register_(lua_State* L) const
        {
            assert(lua_gettop(L) >= 1);

            lua_pushstring(L, m_name);
            lua_gettable(L, -2);

			detail::stack_pop p(L, 1); // pops the table on exit

            if (!lua_istable(L, -1))
            {
                lua_pop(L, 1);

                lua_newtable(L);
                lua_pushstring(L, m_name);
                lua_pushvalue(L, -2);
                lua_settable(L, -4);
            }

#ifdef LUABIND_SIGNATURES
            if (m_doc)
                detail::set_namespace_doc(L, -1, m_doc);
#endif

            m_scope.register_(L);
        }

#ifdef LUABIND_SIGNATURES
        void set_doc(const char* text) override { m_doc = text; }
        const char* m_doc = nullptr;
#endif

        char const* m_name;
        scope m_scope;
    };

    namespace_::namespace_(char const* name)
        : namespace_(luabind_new<registration_>(name))
    {
    }

    namespace_::namespace_(registration_* reg)
        : scope(reg),
          m_registration(reg)
    {
    }

    namespace_&& namespace_::operator[](scope&& s) &&
    {
        m_registration->m_scope = std::move(m_registration->m_scope).operator,(std::move(s));
        return std::move(*this);
    }

    namespace_&& namespace_::doc([[maybe_unused]] const char* text) &&
    {
#ifdef LUABIND_SIGNATURES
        m_registration->set_doc(text);
#endif
        return std::move(*this);
    }

} // namespace luabind

