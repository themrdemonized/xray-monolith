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

#pragma once

#include <luabind/prefix.hpp>
#include <luabind/config.hpp>
#include <luabind/lua_include.hpp>

namespace luabind { 
    
    struct scope; 

} // namespace luabind

namespace luabind::detail
 {
    struct LUABIND_API registration
    {
        registration();
        registration(const registration&) = delete;
        virtual ~registration();

        friend struct scope;
        registration* m_next;

        virtual void register_(lua_State*) const = 0;

#ifdef LUABIND_SIGNATURES
        // documentation for lua_help (scope::doc(), scope::args()); ignored by default
        virtual void set_doc(const char*) {}
        virtual void set_args(const char*) {}
#endif
    };
}

namespace luabind {

    struct LUABIND_API scope
    {
        scope() noexcept;
        explicit scope(detail::registration* reg) noexcept;
        scope(scope const& other_) = delete;
        scope& operator= (const scope&) = delete;

        scope(scope&& other_) noexcept
            : m_chain(other_.m_chain)
        {
            other_.m_chain = nullptr;
        }

        scope& operator= (scope&& that) noexcept
        {
            std::swap(m_chain, that.m_chain);
            return *this;
        }

        ~scope();

        scope&& operator,(scope&& s) &&;

        // Documentation for lua_help, of the last registration in this scope: a free function
        // overload, def("name", &f).args("id").doc("..."), or a namespace_ (its doc only).
        // doc: a description, "\n" between lines; args: the parameters' names, comma-separated.
        // Both must outlive the Lua state (string literals). Kept only with LUABIND_SIGNATURES
        // (otherwise ignored).
        scope&& doc(const char* text) &&;
        scope&& args(const char* names) &&;

        void register_(lua_State* L) const;

    private:
        detail::registration* m_chain;
    };

    class LUABIND_API namespace_ : public scope
    {
    public:
        explicit namespace_(char const* name);
        namespace_(const namespace_&) = delete;

        namespace_(namespace_&& that) noexcept
            : scope(std::move(that)),
              m_registration(that.m_registration)
        {
            that.m_registration = nullptr;
        }

        namespace_&& operator[](scope&& s) &&;

        // Documentation for lua_help, of this namespace: namespace_("x").doc("...")[...] (or
        // after the [...] block). As scope::doc(): "\n" between lines, a string that outlives
        // the Lua state, kept only with LUABIND_SIGNATURES.
        namespace_&& doc(const char* text) &&;

        namespace_& operator= (const namespace_&) = delete;

        namespace_& operator= (namespace_&& that) noexcept
        {
            scope::operator= (std::move(that));
            std::swap(m_registration, that.m_registration);
            return *this;
        }

    private:
        struct registration_;

        namespace_(registration_*);

        registration_* m_registration;
    };

	namespace
	{
		struct lua_pop_stack
		{
			lua_pop_stack(lua_State* L) : m_state(L) {}
			~lua_pop_stack() { lua_pop(m_state, 1); }
			lua_State* m_state;
		};
	} // namespace

	class LUABIND_API module_
    {
    public:
        module_(lua_State* L_, char const* name);

		// Documentation for lua_help, of the named table this module registers into:
		// module(L, "level").doc("...")[...]. As scope::doc(): "\n" between lines, a string
		// that outlives the Lua state, kept only with LUABIND_SIGNATURES (ignored without a name).
		module_&& doc([[maybe_unused]] const char* text) &&
		{
#ifdef LUABIND_SIGNATURES
			m_doc = text;
#endif
			return std::move(*this);
		}

		template <typename... Args> void operator[](Args&&... args)
		{
			push_global_table();
			lua_pop_stack guard(m_state);
			(std::forward<Args>(args).register_(m_state), ...);
		}

        module_(const module_&) = delete;

        module_(module_&& that) noexcept
            : m_state(that.m_state),
              m_name(that.m_name)
#ifdef LUABIND_SIGNATURES
            , m_doc(that.m_doc)
#endif
        {
            that.m_state = nullptr;
            that.m_name = nullptr;
#ifdef LUABIND_SIGNATURES
            that.m_doc = nullptr;
#endif
        }

        module_& operator= (const module_&) = delete;

        module_& operator= (module_&& that) noexcept
        {
            m_state = that.m_state;
            m_name = that.m_name;
            that.m_state = nullptr;
            that.m_name = nullptr;
#ifdef LUABIND_SIGNATURES
            m_doc = that.m_doc;
            that.m_doc = nullptr;
#endif
            return *this;
        }

    private:
        lua_State* m_state;
        char const* m_name;
#ifdef LUABIND_SIGNATURES
        char const* m_doc = nullptr;
#endif
		void push_global_table();
	};

    inline module_ module(lua_State* L, char const* name = 0)
    {
        return module_(L, name);
    }

#ifdef LUABIND_SIGNATURES
    // The documentation of the namespace table at index (namespace_::doc(), module_::doc()), or
    // null; for lua_help. Kept in the registry, keyed by the table.
    LUABIND_API const char* get_namespace_doc(lua_State* L, int index);

    namespace detail
    {
        LUABIND_API void set_namespace_doc(lua_State* L, int index, const char* doc);
    }
#endif

} // namespace luabind
