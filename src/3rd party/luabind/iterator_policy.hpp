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
#include <luabind/detail/policy.hpp>
#include <luabind/detail/implicit_cast.hpp>
#include <luabind/detail/convert_to_lua.hpp>

namespace luabind 
{
	namespace detail
	{
		template<typename Iter>
		struct iterator_state
		{
			typedef iterator_state<Iter> self_t;

			static int step(lua_State* L)
			{
				self_t& state = *static_cast<self_t*>(lua_touserdata(L, lua_upvalueindex(1)));

				if (state.start == state.end)
				{
					lua_pushnil(L);
				}
				else
				{
					convert_to_lua(L, *state.start);
					++state.start;
				}

				return 1;
			}

			iterator_state(const Iter& s, const Iter& e)
				: start(s)
				, end(e)
			{}

			Iter start;
			Iter end;
		};

		struct iterator_converter
		{
			template<typename T>
			void apply(lua_State* L, const T& c)
			{
				typedef typename T::const_iterator iter_t;
				typedef iterator_state<iter_t> state_t;

				// note that this should be destructed, for now.. just hope that iterator
				// is a pod
				void* iter = lua_newuserdata(L, sizeof(state_t));
				new (iter) state_t(c.begin(), c.end());
				lua_pushcclosure(L, state_t::step, 1);
			}

			template<typename T>
			void apply(lua_State* L, T& c)
			{
				typedef typename T::iterator iter_t;
				typedef iterator_state<iter_t> state_t;

				// note that this should be destructed, for now.. just hope that iterator
				// is a pod
				void* iter = lua_newuserdata(L, sizeof(state_t));
				new (iter) state_t(c.begin(), c.end());
				lua_pushcclosure(L, state_t::step, 1);
			}
		};

		// Owns a copy of the container, so that the Lua loop may change the original one
		template<typename T>
		struct iterator_snapshot_state
		{
			typedef iterator_snapshot_state<T> self_t;

			static int step(lua_State* L)
			{
				self_t& state = *static_cast<self_t*>(lua_touserdata(L, lua_upvalueindex(1)));

				if (state.current == state.container.end())
				{
					lua_pushnil(L);
				}
				else
				{
					convert_to_lua(L, *state.current);
					++state.current;
				}

				return 1;
			}

			static int gc(lua_State* L)
			{
				static_cast<self_t*>(lua_touserdata(L, 1))->~self_t();
				return 0;
			}

			// the metatable's key in the registry
			static void* key()
			{
				static char unique;
				return &unique;
			}

			explicit iterator_snapshot_state(const T& c)
				: container(c)
				, current(container.begin())
			{}

			iterator_snapshot_state(const self_t&) = delete;
			self_t& operator=(const self_t&) = delete;

			const T container;
			typename T::const_iterator current;
		};

		struct iterator_snapshot_converter
		{
			template<typename T>
			void apply(lua_State* L, const T& c)
			{
				typedef iterator_snapshot_state<T> state_t;

				void* state = lua_newuserdata(L, sizeof(state_t));
				new (state) state_t(c);

				lua_pushlightuserdata(L, state_t::key());
				lua_rawget(L, LUA_REGISTRYINDEX);
				if (lua_isnil(L, -1))
				{
					lua_pop(L, 1);
					lua_newtable(L);
					lua_pushcclosure(L, state_t::gc, 0);
					lua_setfield(L, -2, "__gc");
					lua_pushlightuserdata(L, state_t::key());
					lua_pushvalue(L, -2);
					lua_rawset(L, LUA_REGISTRYINDEX);
				}
				lua_setmetatable(L, -2);

				lua_pushcclosure(L, state_t::step, 1);
			}
		};

		struct iterator_snapshot_policy : conversion_policy<0>
		{
			static void precall(lua_State*, const index_map&) {}
			static void postcall(lua_State*, const index_map&) {}

			template<typename T, Direction>
			struct generate_converter
			{
				typedef iterator_snapshot_converter type;
			};
		};

		struct iterator_policy : conversion_policy<0>
		{
			static void precall(lua_State*, const index_map&) {}
			static void postcall(lua_State*, const index_map&) {}

			template<typename T, Direction>
			struct generate_converter
			{
				typedef iterator_converter type;
			};
		};

	}
}

namespace luabind
{
	namespace
	{
		detail::policy_cons<detail::iterator_policy> return_stl_iterator;

		// for containers that the loop's body may change: iterates over a copy of the container
		detail::policy_cons<detail::iterator_snapshot_policy> return_stl_iterator_snapshot;
	}
}
