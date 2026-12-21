// Copyright (c) 2003 Daniel Wallin and Arvid Norberg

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

#include <luabind/config.hpp>

namespace luabind { namespace detail
{
	// what a function's signature prints as its result (get_function_signature's Result): the
	// default, its C++ return type after the policies; otherwise the result's type (an
	// operator's, whose C++ function pushes the result itself)
	struct use_cpp_result {};
}}

#ifdef LUABIND_SIGNATURES

#include <type_traits>
#include <utility>
#include <luabind/detail/policy_cons.hpp>
#include <luabind/detail/signature_match.hpp>

namespace luabind { namespace detail
{

	string_class LUABIND_API get_class_name(lua_State* L, LUABIND_TYPE_INFO i);

	template<class T>
	string_class name_of_type(by_value<T>, lua_State* L, int) { return luabind::detail::get_class_name(L, LUABIND_TYPEID(T)); };
	template<class T>
	string_class name_of_type(by_reference<T>, lua_State* L, int) { return name_of_type(LUABIND_DECORATE_TYPE(T), L, 0L) + "&"; };
	template<class T>
	string_class name_of_type(by_pointer<T>, lua_State* L, int) { return name_of_type(LUABIND_DECORATE_TYPE(T), L, 0L) + "*"; };
	template<class T>
	string_class name_of_type(by_const_reference<T>, lua_State* L, int) { return "const " + name_of_type(LUABIND_DECORATE_TYPE(T), L, 0L) + "&"; };
	template<class T>
	string_class name_of_type(by_const_pointer<T>, lua_State* L, int) { return "const " + name_of_type(LUABIND_DECORATE_TYPE(T), L, 0L) + "*"; };

	inline string_class name_of_type(by_value<luabind::object>, lua_State*, int) { return "object"; };
	inline string_class name_of_type(by_const_reference<luabind::object>, lua_State*, int) { return "object"; };
	inline string_class name_of_type(by_value<bool>, lua_State*, int) { return "boolean"; }
	inline string_class name_of_type(by_value<char>, lua_State*, int) { return "number"; }
	inline string_class name_of_type(by_value<short>, lua_State*, int) { return "number"; }
	inline string_class name_of_type(by_value<int>, lua_State*, int) { return "number"; }
	inline string_class name_of_type(by_value<long>, lua_State*, int) { return "number"; }
	inline string_class name_of_type(by_value<unsigned char>, lua_State*, int) { return "number"; }
	inline string_class name_of_type(by_value<unsigned short>, lua_State*, int) { return "number"; }
	inline string_class name_of_type(by_value<unsigned int>, lua_State*, int) { return "number"; }
	inline string_class name_of_type(by_value<unsigned long>, lua_State*, int) { return "number"; }

	inline string_class name_of_type(by_value<const bool>, lua_State*, int) { return "boolean"; }
	inline string_class name_of_type(by_value<const char>, lua_State*, int) { return "number"; }
	inline string_class name_of_type(by_value<const short>, lua_State*, int) { return "number"; }
	inline string_class name_of_type(by_value<const int>, lua_State*, int) { return "number"; }
	inline string_class name_of_type(by_value<const long>, lua_State*, int) { return "number"; }
	inline string_class name_of_type(by_value<const unsigned char>, lua_State*, int) { return "number"; }
	inline string_class name_of_type(by_value<const unsigned short>, lua_State*, int) { return "number"; }
	inline string_class name_of_type(by_value<const unsigned int>, lua_State*, int) { return "number"; }
	inline string_class name_of_type(by_value<const unsigned long>, lua_State*, int) { return "number"; }

	template<class T>
	string_class name_of_type(by_value<luabind::functor<T> >, lua_State* L, long) { return "function<" + name_of_type(LUABIND_DECORATE_TYPE(T), L, 0L) + ">"; }

	inline string_class name_of_type(by_value<string_class>, lua_State*, int) { return "string"; }
	inline string_class name_of_type(by_const_pointer<char>, lua_State*, int) { return "string"; }
	inline string_class name_of_type(by_pointer<lua_State>, lua_State*, int) { return "lua_State*"; }

    template <typename T>
    struct type_name_unless_void
    {
        static void apply(string_class& s, lua_State* L, bool first)
        {
            if (!first) s += ", ";
            s += name_of_type(LUABIND_DECORATE_TYPE(T), L, 0L);
        }
    };

	template<>
	struct type_name_unless_void<void>
	{
		static void apply(string_class&, lua_State*, const bool) {}
	};

    template<typename T, typename C>
    void get_member_signature_impl(T(C::*)(), lua_State*, luabind::internal_string& s)
    {
        s += "()";
    }

    template<typename T, typename C, typename A, typename... Args>
    void get_member_signature_impl(T(C::*)(A, Args...), lua_State* L, luabind::internal_string& s)
    {
        s += "(";
        s += name_of_type(luabind::detail::decorated_type<A>::get(), L, 0L);
        const int expander[] = { 0, (type_name_unless_void<Args>::apply(s, L, false), 0)... };
        (void) expander;
        s += ")";
    }

    template<typename T, typename C>
    void get_member_signature_impl(T(C::*)() const, lua_State*, luabind::internal_string& s)
    {
        s += "() const";
    }

    template<typename T, typename C, typename A, typename... Args>
    void get_member_signature_impl(T(C::*)(A, Args...) const, lua_State* L, luabind::internal_string& s)
    {
        s += "(";
        s += name_of_type(luabind::detail::decorated_type<A>::get(), L, 0L);
        const int expander [] = { 0, (type_name_unless_void<Args>::apply(s, L, false), 0)... };
        (void) expander;
        s += ") const";
    }

    template<typename T>
    void get_member_signature_impl(T(*f)(), lua_State*, luabind::internal_string& s)
    {
        s += "()";
    }

    template<typename T, typename A, typename... Args>
    void get_member_signature_impl(T(*f)(A, Args...), lua_State* L, luabind::internal_string& s)
    {
        s += "(";
        s += name_of_type(luabind::detail::decorated_type<A>::get(), L, 0L);
        const int expander [] = { 0, (type_name_unless_void<Args>::apply(s, L, false), 0)... };
        (void) expander;
        s += ")";
    }

	template<typename F>
	struct get_member_signature
	{
		static void apply(lua_State* L, string_class& s)
		{
			get_member_signature_impl(static_cast<F>(nullptr), L, s);
		}
	};

	// -- signatures of exported functions as Lua sees them --------------------------------------
	//
	// "(<parameters>)[ const][ -> <results>]": the parameters Lua passes and the values it gets
	// back, after the policies. Policy indices count Lua's view of the call: 0 is the result,
	// 1 the first argument, which is self for a member function (so a member function's first
	// C++ parameter is index 2, a free function's index 1). The policies that matter here:
	//   pure_out_value<N>  argument N isn't passed; it is an extra result
	//   out_value<N>       argument N is passed and is also an extra result
	//   raw<N>             argument N (lua_State*) isn't passed
	//   return_reference_to<N>, discard_result, return_stl_iterator, return_stl_pair_iterator:
	//                      what the result is instead of the C++ return value
	// Results are the C++ return value (unless void or replaced), then the out values in
	// parameter order, as luabind pushes them. A result's type is printed without reference,
	// pointer and const: a Lua value. A function returning void has no result, also one with a
	// raw lua_State* that pushes values itself (its doc can say what it pushes).
	//
	// A method bound to a free function (Self, the class it's exported in, not void) gets self
	// as its first Lua argument: the first C++ parameter that isn't a raw lua_State*. Like a
	// member function's, it isn't printed, and " const" follows the parameters when it is a
	// const pointer or reference.
	//
	// arg_names (.args() at the registration, may be null): comma-separated names of the
	// parameters Lua passes, in order, self excluded; each is printed after its parameter's type.
	// Missing names are left out, extra ones ignored.

	template<size_t N> struct out_value_policy;
	template<size_t N> struct pure_out_value_policy;
	template<int N> struct return_reference_to_policy;
	template<int N> struct raw_policy;
	struct discard_result_policy;
	struct iterator_policy;
	struct iterator_pair_policy;

	template<typename P>
	struct signature_policy
	{
		static constexpr int out = -1;          // out_value<N>
		static constexpr int pure_out = -1;     // pure_out_value<N>
		static constexpr int raw = -1;          // raw<N>
		static constexpr int returns_arg = -1;  // return_reference_to<N>
		static constexpr bool discard = false;  // discard_result
		static constexpr bool iterator = false; // return_stl_iterator, return_stl_pair_iterator
	};

	template<size_t N> struct signature_policy<out_value_policy<N>> : signature_policy<void> { static constexpr int out = int(N); };
	template<size_t N> struct signature_policy<pure_out_value_policy<N>> : signature_policy<void> { static constexpr int pure_out = int(N); };
	template<int N> struct signature_policy<raw_policy<N>> : signature_policy<void> { static constexpr int raw = N; };
	template<int N> struct signature_policy<return_reference_to_policy<N>> : signature_policy<void> { static constexpr int returns_arg = N; };
	template<> struct signature_policy<discard_result_policy> : signature_policy<void> { static constexpr bool discard = true; };
	template<> struct signature_policy<iterator_policy> : signature_policy<void> { static constexpr bool iterator = true; };
	template<> struct signature_policy<iterator_pair_policy> : signature_policy<void> { static constexpr bool iterator = true; };

	template<typename... Policies>
	struct signature_policies
	{
		static constexpr bool is_out(int i) { return ((signature_policy<Policies>::out == i) || ...); }
		static constexpr bool is_pure_out(int i) { return ((signature_policy<Policies>::pure_out == i) || ...); }
		static constexpr bool is_raw(int i) { return ((signature_policy<Policies>::raw == i) || ...); }
		static constexpr bool discard = (signature_policy<Policies>::discard || ...);
		static constexpr bool iterator = (signature_policy<Policies>::iterator || ...);

		static constexpr int returns_arg()
		{
			int n = -1;
			((n = signature_policy<Policies>::returns_arg >= 0 ? signature_policy<Policies>::returns_arg : n), ...);
			return n;
		}

		// the first of the indices [first, first + count) that isn't a raw lua_State*, or -1
		static constexpr int first_lua_arg(int first, int count)
		{
			for (int i = first; i < first + count; ++i)
				if (!is_raw(i)) return i;
			return -1;
		}
	};

	template<typename... Ts> struct signature_types {};

	template<size_t I, typename T, typename... Ts> struct signature_type_at : signature_type_at<I - 1, Ts...> {};
	template<typename T, typename... Ts> struct signature_type_at<0, T, Ts...> { using type = T; };

	// a value as Lua gets it: no reference, no const, no pointer (except a C string's)
	template<typename T>
	struct lua_result_type
	{
		using value = std::remove_cv_t<std::remove_reference_t<T>>;
		using pointee = std::remove_cv_t<std::remove_pointer_t<value>>;
		using type = std::conditional_t<std::is_pointer_v<value> && !std::is_same_v<pointee, char>, pointee, value>;
	};

	// A type's name as signatures and property types print it: a type that isn't exported
	// (get_class_name()'s "custom [<C++ name>]") as its C++ name, float as number.
	LUABIND_API string_class signature_type_text(string_class name);

	// a type's name: one function per type, shared by every signature that has it
	using signature_type_name = string_class(*)(lua_State*);

	template<typename T>
	string_class param_type_name(lua_State* L) { return name_of_type(LUABIND_DECORATE_TYPE(T), L, 0L); }

	template<typename T>
	string_class result_type_name(lua_State* L) { return name_of_type(LUABIND_DECORATE_TYPE(typename lua_result_type<T>::type), L, 0L); }

	// Builds "(<params>)<qualifier>[ -> <results>]". Not a template (class.cpp), so that each
	// signature function is only a few calls with its types' name functions.
	struct LUABIND_API signature_builder
	{
		signature_builder(lua_State* L, const char* names);
		~signature_builder();
		signature_builder(const signature_builder&) = delete;
		signature_builder& operator= (const signature_builder&) = delete;

		void param(signature_type_name type);  // a parameter Lua passes
		void result(signature_type_name type); // the result
		void result(const char* text);         // the result, as text ("iterator", "...")
		void out(signature_type_name type);    // an out value (an extra result, after the result)
		void write(string_class& s, const char* qualifier) const;

	private:
		lua_State* m_L;
		const char* m_names;
		int m_visible; // parameters so far
		string_class m_params, m_results, m_outs;
	};

	// SelfIndex: the index of a method's self when it is a C++ parameter (a method bound to a
	// free function), or -1
	template<int Index, int SelfIndex, typename A, typename... Policies>
	void add_signature_param(signature_builder& b)
	{
		using policies = signature_policies<Policies...>;
		if constexpr (Index == SelfIndex)
		{
		}
		else if constexpr (policies::is_pure_out(Index))
			b.out(&result_type_name<A>);
		else if constexpr (!policies::is_raw(Index))
		{
			b.param(&param_type_name<A>);
			if constexpr (policies::is_out(Index))
				b.out(&result_type_name<A>);
		}
	}

	template<int Offset, int SelfIndex, typename Self, typename Result, typename R, typename... Args, typename... Policies, size_t... I>
	void write_function_signature(lua_State* L, string_class& s, const char* names, const char* qualifier,
		signature_types<Args...>, policy_cons<Policies...>, std::index_sequence<I...>)
	{
		using policies = signature_policies<Policies...>;
		signature_builder b(L, names);
		(add_signature_param<int(I) + Offset, SelfIndex, Args, Policies...>(b), ...);

		if constexpr (policies::discard)
		{
		}
		else if constexpr (!std::is_same_v<Result, use_cpp_result>)
		{
			if constexpr (!std::is_void_v<Result>)
				b.result(&result_type_name<Result>);
		}
		else if constexpr (policies::iterator)
			b.result("iterator");
		else if constexpr (policies::returns_arg() >= 0)
		{
			constexpr int n = policies::returns_arg();
			if constexpr (n < Offset)
				b.result(&result_type_name<Self>); // self, of a member function
			else if constexpr (size_t(n - Offset) < sizeof...(Args))
				b.result(&result_type_name<typename signature_type_at<size_t(n - Offset), Args...>::type>);
			else
				b.result("...");
		}
		else if constexpr (!std::is_void_v<R>)
			b.result(&result_type_name<R>);

		b.write(s, qualifier);
	}

	// " const" when a method's self, C++ parameter SelfIndex (counted from 1), is a const
	// pointer or reference
	template<int SelfIndex, typename... Args>
	constexpr const char* self_qualifier()
	{
		if constexpr (SelfIndex < 1)
			return "";
		else
		{
			using A = typename signature_type_at<size_t(SelfIndex - 1), Args...>::type;
			return std::is_const_v<std::remove_pointer_t<std::remove_reference_t<A>>> ? " const" : "";
		}
	}

	template<typename Self, typename Result, typename R, typename C, typename... Args, typename... Policies>
	void function_signature(R(C::*)(Args...), policy_cons<Policies...> p, lua_State* L, string_class& s, const char* names)
	{
		write_function_signature<2, -1, Self, Result, R>(L, s, names, "", signature_types<Args...>(), p, std::index_sequence_for<Args...>());
	}

	template<typename Self, typename Result, typename R, typename C, typename... Args, typename... Policies>
	void function_signature(R(C::*)(Args...) const, policy_cons<Policies...> p, lua_State* L, string_class& s, const char* names)
	{
		write_function_signature<2, -1, Self, Result, R>(L, s, names, " const", signature_types<Args...>(), p, std::index_sequence_for<Args...>());
	}

	template<typename Self, typename Result, typename R, typename... Args, typename... Policies>
	void function_signature(R(*)(Args...), policy_cons<Policies...> p, lua_State* L, string_class& s, const char* names)
	{
		constexpr int self_index = std::is_void_v<Self> ? -1 : signature_policies<Policies...>::first_lua_arg(1, int(sizeof...(Args)));
		write_function_signature<1, self_index, Self, Result, R>(L, s, names, self_qualifier<self_index, Args...>(),
			signature_types<Args...>(), p, std::index_sequence_for<Args...>());
	}

	// F: a member function (Self, the class it's exported in, is index 1), a method bound to a
	// free function (Self: the class; self is a C++ parameter, not printed) or a free function
	// (Self void, also for an operator: every parameter is printed, both operands)
	template<typename F, typename Self, typename Result, typename... Policies>
	struct get_function_signature
	{
		static void apply(lua_State* L, string_class& s, const char* names)
		{
			function_signature<Self, Result>(static_cast<F>(nullptr), policy_cons<Policies...>(), L, s, names);
		}
	};

	// a constructor's parameters (void ones skipped)
	template<typename... Args>
	struct get_signature
	{
		static void apply(lua_State* L, string_class& s, const char* names)
		{
			signature_builder b(L, names);
			const int expander [] = { 0, (add_constructor_param<Args>(b), 0)... };
			(void) expander;
			b.write(s, "");
		}

	private:
		template<typename T>
		static void add_constructor_param(signature_builder& b)
		{
			if constexpr (!std::is_void_v<T>)
				b.param(&param_type_name<T>);
		}
	};

	template<typename T>
	struct get_setter_signature
	{
		static void apply(lua_State* L, string_class& s)
		{
			s += "(";
			s += name_of_type(LUABIND_DECORATE_TYPE(T), L, 0L);
			s += ")";
		}
	};

	// The type a property holds, as Lua sees it (references and top-level const dropped):
	// D for a data member, the getter's return type for a getter function.
	template<typename T>
	struct get_property_type
	{
		static void apply(lua_State* L, string_class& s)
		{
			s += signature_type_text(name_of_type(LUABIND_DECORATE_TYPE(std::remove_cv_t<std::remove_reference_t<T>>), L, 0L));
		}
	};

	// the two getter shapes property.hpp's get() accepts
	template<typename R, typename C>
	constexpr auto getter_type_fun(R(C::*)() const) { return &get_property_type<R>::apply; }

	template<typename R, typename T>
	constexpr auto getter_type_fun(R(*)(T)) { return &get_property_type<R>::apply; }

	template<typename Getter>
	struct get_getter_type
	{
		static void apply(lua_State* L, string_class& s)
		{
			getter_type_fun(static_cast<Getter>(nullptr))(L, s);
		}
	};
}}

#endif // LUABIND_SIGNATURES
