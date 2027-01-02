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
#include "luabind_api.h"
#include <luabind/lua_include.hpp>
#include <luabind/config.hpp>
#include <luabind/class.hpp>
#include <luabind/detail/class_registry.hpp>

#include <cstring>
//#include <iostream>

namespace luabind { namespace detail {
    
	struct method_name
	{
		method_name(char const* n): name(n) {}
		bool operator()(method_rep const& o) const
		{ return std::strcmp(o.name, name) == 0; }
		char const* name;
	};

    struct class_registration : registration
    {   
        class_registration(char const* name);

        void register_(lua_State* L) const;

        const char* m_name;

        mutable list_class<detail::method_rep> m_methods;

        // datamembers, some members may be readonly, and
        // only have a getter function
        mutable map_class<const char*, detail::class_rep::callback, detail::ltstr> m_getters;
        mutable map_class<const char*, detail::class_rep::callback, detail::ltstr> m_setters;

        // the operators in lua
        mutable vector_class<detail::class_rep::operator_callback> m_operators[detail::number_of_operators]; 
        mutable map_class<const char*, int, detail::ltstr> m_static_constants;

        mutable vector_class<class_base::base_desc> m_bases;
        mutable detail::construct_rep m_constructor;

        void(*m_destructor)(void*);
        void(*m_const_holder_destructor)(void*);

        void*(*m_extractor)(void*);
        const void*(*m_const_extractor)(void*);

        void(*m_const_converter)(void*,void*);

        void(*m_construct_holder)(void*, void*);
        void(*m_construct_const_holder)(void*, void*);

        void(*m_default_construct_holder)(void*);
        void(*m_default_construct_const_holder)(void*);

		void(*m_adopt_fun)(void*);

        int m_holder_size;
        int m_holder_alignment;

        LUABIND_TYPE_INFO m_type;
        LUABIND_TYPE_INFO m_holder_type;
        LUABIND_TYPE_INFO m_const_holder_type;

        scope m_scope;

#ifdef LUABIND_SIGNATURES
        // documentation (class_::doc(), class_::args()) goes to the member registered last: the
        // class itself before any, nothing after an enum_()[...] or scope[...] block (enum
        // values are documented with value(...).doc(), inner scopes' members with their own)
        enum class doc_target { none, class_itself, method, constructor, property };
        doc_target m_doc_target = doc_target::class_itself;
        method_rep* m_doc_method = nullptr; // doc_target::method: in m_methods (a list: stable)
        size_t m_doc_overload = 0;          // doc_target::method: the overload's index
        const char* m_doc_name = nullptr;   // doc_target::property

        const char* m_doc = nullptr;        // the class's
        mutable map_class<const char*, const char*, ltstr> m_static_constant_docs;

        void set_doc(const char* text) override;
        void set_args(const char* names) override;
#endif
    };

#ifdef LUABIND_SIGNATURES
    void class_registration::set_doc(const char* text)
    {
        switch (m_doc_target)
        {
        case doc_target::none: break;
        case doc_target::class_itself: m_doc = text; break;
        case doc_target::method: m_doc_method->overload(m_doc_overload).set_doc(text); break;
        case doc_target::constructor: m_constructor.overloads.back().set_doc(text); break;
        case doc_target::property: m_getters[m_doc_name].doc = text; break;
        }
    }

    void class_registration::set_args(const char* names)
    {
        // parameter names: for functions and constructors only
        switch (m_doc_target)
        {
        case doc_target::method: m_doc_method->overload(m_doc_overload).set_arg_names(names); break;
        case doc_target::constructor: m_constructor.overloads.back().set_arg_names(names); break;
        default: break;
        }
    }
#endif

    class_registration::class_registration(char const* name)
    {
        m_name = name;
    }

    void class_registration::register_(lua_State* L) const
    {
        assert(lua_type(L, -1) == LUA_TTABLE);

        lua_pushstring(L, m_name);

        detail::class_rep* crep;

        detail::class_registry* r = detail::class_registry::get_registry(L);
        // create a class_rep structure for this class.
        // allocate it within lua to let lua collect it on
        // lua_close(). This is better than allocating it
        // as a static, since it will then be destructed
        // when the program exits instead.
        // warning: we assume that lua will not
        // move the userdata memory.
        lua_newuserdata(L, sizeof(detail::class_rep));
        crep = reinterpret_cast<detail::class_rep*>(lua_touserdata(L, -1));

        new(crep) detail::class_rep(
            m_type
            , m_name
            , L
            , m_destructor
            , m_const_holder_destructor
            , m_holder_type
            , m_const_holder_type
            , m_extractor
            , m_const_extractor
            , m_const_converter
            , m_construct_holder
            , m_construct_const_holder
            , m_default_construct_holder
            , m_default_construct_const_holder
			, m_adopt_fun
            , m_holder_size
            , m_holder_alignment);

        // register this new type in the class registry
        r->add_class(m_type, crep);
        if (!(LUABIND_TYPE_INFO_EQUAL(m_holder_type, LUABIND_INVALID_TYPE_INFO)))
        {
            // if we have a held type
            // we have to register it in the class-table
            // but only for the base class, if it already
            // exists, we don't have to register it
            detail::class_rep* c = r->find_class(m_holder_type);
            if (c == nullptr)
            {
                r->add_class(m_holder_type, crep);
                r->add_class(m_const_holder_type, crep);
            }
        }

        // constructors
        m_constructor.swap(crep->m_constructor);

        crep->m_getters.swap(m_getters);
        crep->m_setters.swap(m_setters);

        for (int i = 0; i < detail::number_of_operators; ++i)
            crep->m_operators[i].swap(m_operators[i]);

        crep->m_static_constants.swap(m_static_constants);
#ifdef LUABIND_SIGNATURES
        crep->m_static_constant_docs.swap(m_static_constant_docs);
        crep->m_doc = m_doc;
#endif

		typedef list_class<detail::method_rep> methods_t;

		detail::class_registry* registry = detail::class_registry::get_registry(L);

        for (vector_class<class_base::base_desc>::iterator i = m_bases.begin();
            i != m_bases.end(); ++i)
        {
            // the baseclass' class_rep structure
            detail::class_rep* bcrep = registry->find_class(i->type);

            detail::class_rep::base_info base;
            base.pointer_offset = i->ptr_offset;
            base.base = bcrep;

            crep->add_base_class(base);

            // copy base class table
			crep->get_table(L);
			bcrep->get_table(L);
            lua_pushnil(L);

            while (lua_next(L, -2))
            {
                lua_pushvalue(L, -2); // copy key
                lua_insert(L, -2);
                lua_settable(L, -5);
            }
            lua_pop(L, 2);

            // copy base class detaults table
			crep->get_default_table(L);
			bcrep->get_default_table(L);
            lua_pushnil(L);

            while (lua_next(L, -2))
            {
                lua_pushvalue(L, -2); // copy key
                lua_insert(L, -2);
                lua_settable(L, -5);
            }
            lua_pop(L, 2);

		}

        // add methods
        for (list_class<detail::method_rep>::iterator i 
            = m_methods.begin(); i != m_methods.end(); ++i)
        {
			crep->add_method(std::move(*i));
		}

		crep->register_methods(L);

        m_methods.clear();

        crep->get_default_table(L);
        m_scope.register_(L);
        lua_pop(L, 1);

        lua_settable(L, -3);
    }
    
    // -- interface ---------------------------------------------------------

    class_base::class_base(char const* name)
        : class_base(luabind_new<class_registration>(name))
    {
    }

    class_base::class_base(class_registration* reg)
        : scope(reg),
          m_registration(reg)
    {
    }

    void class_base::init(
        LUABIND_TYPE_INFO type_
        , LUABIND_TYPE_INFO holder_type
        , LUABIND_TYPE_INFO const_holder_type
        , void*(*extractor)(void*)
        , const void*(*const_extractor)(void*)
        , void(*const_converter_)(void*,void*)
        , void(*holder_constructor_)(void*,void*)
        , void(*const_holder_constructor_)(void*,void*)
        , void(*holder_default_constructor_)(void*)
        , void(*const_holder_default_constructor_)(void*)
		, void(*adopt_fun)(void*)
        , void(*destructor)(void*)
        , void(*const_holder_destructor)(void*)
        , int holder_size
        , int holder_alignment)
    {
        m_registration->m_type = type_;
        m_registration->m_holder_type = holder_type;
        m_registration->m_const_holder_type = const_holder_type;
        m_registration->m_extractor = extractor;
        m_registration->m_const_extractor = const_extractor;
        m_registration->m_const_converter = const_converter_;
        m_registration->m_construct_holder = holder_constructor_;
        m_registration->m_construct_const_holder = const_holder_constructor_;
        m_registration->m_default_construct_holder = holder_default_constructor_;
        m_registration->m_default_construct_const_holder = const_holder_default_constructor_;
        m_registration->m_destructor = destructor;
        m_registration->m_const_holder_destructor = const_holder_destructor;
		m_registration->m_adopt_fun = adopt_fun;
        m_registration->m_holder_size = holder_size;
        m_registration->m_holder_alignment = holder_alignment;
    }

    void class_base::add_getter(
        const char* name
        , std::function<int(lua_State*, ptrdiff_t)> g
        , [[maybe_unused]] detail::property_type_ptr type_ptr)
    {
        detail::class_rep::callback c;
        c.func = std::move(g);
        c.pointer_offset = 0;
#ifdef LUABIND_SIGNATURES
        c.sig = type_ptr;
#endif

        const char* key = name;
        m_registration->m_getters[key] = std::move(c);
#ifdef LUABIND_SIGNATURES
        m_registration->m_doc_target = class_registration::doc_target::property;
        m_registration->m_doc_name = key;
#endif
    }

#ifdef LUABIND_NO_ERROR_CHECKING
    void class_base::add_setter(const char* name, std::function<int(lua_State*, ptrdiff_t)> s)
#else
    void class_base::add_setter(
        const char* name
        , std::function<int(lua_State*, ptrdiff_t)> s
        , int (*match)(lua_State*, int)
        , void (*get_sig_ptr)(lua_State*, string_class&))
#endif
    {
        detail::class_rep::callback c;
        c.func = std::move(s);
        c.pointer_offset = 0;

#ifndef LUABIND_NO_ERROR_CHECKING
        c.match = match;
        c.sig = get_sig_ptr;
#endif

        const char* key = name;
        m_registration->m_setters[key] = std::move(c);
    }

    void class_base::add_base(const base_desc& b)
    {
        m_registration->m_bases.push_back(b);
    }

    void class_base::add_constructor(const detail::construct_rep::overload_t& o)
    {
        auto copy = o;
        add_constructor(std::move(copy));
    }

    void class_base::add_constructor(detail::construct_rep::overload_t&& o)
    {
        m_registration->m_constructor.overloads.push_back(std::move(o));
#ifdef LUABIND_SIGNATURES
        m_registration->m_doc_target = class_registration::doc_target::constructor;
#endif
    }

    void class_base::add_method(const char* name, const detail::overload_rep& o)
    {
        auto copy = o;
        add_method(name, std::move(copy));
    }

    void class_base::add_method(const char* name, detail::overload_rep&& o)
    {
        using methods_t = list_class<detail::method_rep>;

        auto m = std::find_if(
            m_registration->m_methods.begin()
            , m_registration->m_methods.end()
            , method_name(name));
        if (m == m_registration->m_methods.end())
        {
            m_registration->m_methods.push_back(method_rep());
            m = m_registration->m_methods.end();
            std::advance(m, -1);
            m->name = name;
        }

        [[maybe_unused]] const size_t overload = m->add_overload(std::move(o));
        m->crep = nullptr;
#ifdef LUABIND_SIGNATURES
        m_registration->m_doc_target = class_registration::doc_target::method;
        m_registration->m_doc_method = &*m;
        m_registration->m_doc_overload = overload;
#endif
    }

#ifndef LUABIND_NO_ERROR_CHECKING
    void class_base::add_operator(
        int op_id,  int(*func)(lua_State*), int(*matcher)(lua_State*)
        , overload_rep_base::get_sig_ptr sig, int arity)
#else
    void class_base::add_operator(
        int op_id,  int(*func)(lua_State*)
        , int(*matcher)(lua_State*), int arity)
#endif
    {
        detail::class_rep::operator_callback o;
        o.set_fun(func);
        o.set_match_fun(matcher);
        o.set_arity(arity);

#ifndef LUABIND_NO_ERROR_CHECKING

        o.set_sig_fun(sig);

#endif
        m_registration->m_operators[op_id].push_back(o);
    }

    const char* class_base::name() const 
    { 
        return m_registration->m_name; 
    }

    void class_base::add_static_constant(const char* name, int val)
    {
        m_registration->m_static_constants[name] = val;
#ifdef LUABIND_SIGNATURES
        // a value registered again: its old doc doesn't describe it (the doc overload sets the new one)
        m_registration->m_static_constant_docs.erase(name);
        // an enum value (enum_()[...]): a following class_::doc() documents nothing
        m_registration->m_doc_target = class_registration::doc_target::none;
#endif
    }

#ifdef LUABIND_SIGNATURES
    void class_base::add_static_constant(const char* name, int val, const char* doc)
    {
        add_static_constant(name, val);
        if (doc) m_registration->m_static_constant_docs[name] = doc;
    }

    void class_base::set_doc(const char* text)
    {
        m_registration->set_doc(text);
    }

    void class_base::set_args(const char* names)
    {
        m_registration->set_args(names);
    }
#endif

    void class_base::add_inner_scope(scope&& s)
    {
        m_registration->m_scope = std::move(m_registration->m_scope).operator,(std::move(s));
#ifdef LUABIND_SIGNATURES
        // a following class_::doc() documents nothing (not the member before the scope)
        m_registration->m_doc_target = class_registration::doc_target::none;
#endif
    }

	template<class T>
	void add_custom_name(T i, string_class& s) {}

	void add_custom_name(std::type_info const* i, string_class& s)
	{
		s += " [";
		s += i->name();
		s += "]";
	}

    string_class get_class_name(lua_State* L, LUABIND_TYPE_INFO i)
    {
        string_class ret;

		assert(L);

		class_registry* r = class_registry::get_registry(L);
        class_rep* crep = r->find_class(i);

        if (crep == 0)
        {
            ret = "custom";
			add_custom_name(i, ret);
        }
        else
        {
            if (LUABIND_TYPE_INFO_EQUAL(i, crep->holder_type()))
            {
                ret += "smart_ptr<";
                ret += crep->name();
                ret += ">";
            }
            else if (LUABIND_TYPE_INFO_EQUAL(i, crep->const_holder_type()))
            {
                ret += "smart_ptr<const ";
                ret += crep->name();
                ret += ">";
            }
            else
            {
                ret += crep->name();
            }
        }
        return ret;
    };

#ifdef LUABIND_SIGNATURES
    // -- signature_builder (get_signature.hpp) -----------------------------------------------

    // appends " <name>" for the index-th name in a comma-separated list, if it has one
    static void append_arg_name(string_class& s, const char* names, int index)
    {
        if (!names) return;
        const char* p = names;
        for (int i = 0; ; ++i)
        {
            while (*p == ' ' || *p == '\t') ++p;
            const char* e = p;
            while (*e && *e != ',') ++e;
            if (i == index)
            {
                const char* end = e;
                while (end > p && (end[-1] == ' ' || end[-1] == '\t')) --end;
                if (end > p)
                {
                    s += " ";
                    s.append(p, size_t(end - p));
                }
                return;
            }
            if (!*e) return;
            p = e + 1;
        }
    }

    string_class signature_type_text(string_class name)
    {
        static const auto replace_all = [](string_class& s, const char* what, const char* with)
        {
            const size_t length = std::strlen(what);
            for (size_t i = s.find(what); i != string_class::npos; i = s.find(what, i))
            {
                s.replace(i, length, with);
                i += std::strlen(with);
            }
        };
        replace_all(name, "custom [", "");
        replace_all(name, "]", "");
        replace_all(name, "float", "number");
        return name;
    }

    signature_builder::signature_builder(lua_State* L, const char* names)
        : m_L(L), m_names(names), m_visible(0)
    {
    }

    signature_builder::~signature_builder() = default;

    void signature_builder::param(signature_type_name type)
    {
        if (m_visible) m_params += ", ";
        m_params += signature_type_text(type(m_L));
        append_arg_name(m_params, m_names, m_visible);
        ++m_visible;
    }

    void signature_builder::result(signature_type_name type)
    {
        m_results = signature_type_text(type(m_L));
    }

    void signature_builder::result(const char* text)
    {
        m_results = text;
    }

    void signature_builder::out(signature_type_name type)
    {
        if (!m_outs.empty()) m_outs += ", ";
        m_outs += signature_type_text(type(m_L));
    }

    void signature_builder::write(string_class& s, const char* qualifier) const
    {
        s += "(";
        s += m_params;
        s += ")";
        s += qualifier;
        if (!m_results.empty() || !m_outs.empty())
        {
            s += " -> ";
            s += m_results;
            if (!m_results.empty() && !m_outs.empty()) s += ", ";
            s += m_outs;
        }
    }
#endif

}} // namespace luabind::detail

