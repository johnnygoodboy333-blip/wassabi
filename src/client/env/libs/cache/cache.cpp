#include "client/env/libs/cache/Cache.hpp"

#include "client/env/env.hpp"
#include "client/env/libs/instance/instance.hpp"
#include "core/diagnostics/log.hpp"
#include "core/globals.hpp"
#include "utils/utils.hpp"

#include <lapi.h>
#include <lgc.h>
#include <lstate.h>
#include <lualib.h>
namespace HelpFunc
{
void ValidateInstance(lua_State* L, int idx)
{
    const char* type_name = luaL_typename(L, idx);
    if (!type_name || strcmp(type_name, "Instance") != 0)
    {
        luaL_typeerrorL(L, idx, "Instance");
    }
}
} // namespace HelpFunc

namespace Cache
{
static inline void luaL_trimstack(lua_State* L, int n)
{
    lua_settop(L, n);
}

int invalidate(lua_State* L)
{
    HelpFunc::ValidateInstance(L, 1);

    const auto rawUserdata = *static_cast<void**>(lua_touserdata(L, 1));

    lua_pushlightuserdata(L, (void*)Roblox::PushInstance);
    lua_gettable(L, LUA_REGISTRYINDEX);
    if (!lua_istable(L, -1))
    {
        lua_pop(L, 1);
        return 0;
    }

    lua_pushlightuserdata(L, reinterpret_cast<void*>(rawUserdata));
    lua_pushnil(L);
    lua_rawset(L, -3);
    lua_pop(L, 1);

    return 0;
}

int replace(lua_State* L)
{
    HelpFunc::ValidateInstance(L, 1);
    HelpFunc::ValidateInstance(L, 2);

    const auto rawUserdata = *static_cast<void**>(lua_touserdata(L, 1));

    lua_pushlightuserdata(L, (void*)Roblox::PushInstance);
    lua_gettable(L, LUA_REGISTRYINDEX);
    if (!lua_istable(L, -1))
    {
        lua_pop(L, 1);
        return 0;
    }

    lua_pushlightuserdata(L, rawUserdata);
    lua_pushvalue(L, 2);
    lua_rawset(L, -3);
    lua_pop(L, 1);

    return 0;
}

int iscached(lua_State* L)
{
    HelpFunc::ValidateInstance(L, 1);

    const auto rawUserdata = *static_cast<void**>(lua_touserdata(L, 1));

    lua_pushlightuserdata(L, (void*)Roblox::PushInstance);
    lua_gettable(L, LUA_REGISTRYINDEX);
    if (!lua_istable(L, -1))
    {
        lua_pop(L, 1);
        lua_pushboolean(L, 0);
        return 1;
    }

    lua_pushlightuserdata(L, rawUserdata);
    lua_rawget(L, -2);

    const bool cached = lua_rawequal(L, -1, 1) != 0;
    lua_pop(L, 2);
    lua_pushboolean(L, cached);

    return 1;
}

int getreg(lua_State* L)
{
    Cache::luaL_trimstack(L, (int)0);

    lua_rawcheckstack(L, 1);
    luaC_threadbarrier(L);

    lua_pushvalue(L, LUA_REGISTRYINDEX);
    return 1;
}

int compareinstances(lua_State* L)
{
    HelpFunc::ValidateInstance(L, 1);
    HelpFunc::ValidateInstance(L, 2);

    if (lua_objlen(L, 1) < sizeof(uintptr_t) || lua_objlen(L, 2) < sizeof(uintptr_t))
    {
        lua_pushboolean(L, 0);
        return 1;
    }
    uintptr_t instance_one = *reinterpret_cast<uintptr_t*>(lua_touserdata(L, 1));
    uintptr_t instance_two = *reinterpret_cast<uintptr_t*>(lua_touserdata(L, 2));

    lua_pushboolean(L, instance_one == instance_two);

    return 1;
}

void register_lib(lua_State* L)
{
    if (!L)
        return;

    lua_newtable(L);

    Environment->make_table_function(L, ("invalidate"), invalidate, funcnameinc++);
    Environment->make_table_function(L, ("iscached"), iscached, funcnameinc++);
    Environment->make_table_function(L, ("replace"), replace, funcnameinc++);

    lua_setglobal(L, ("cache"));

    Environment->make_global(L, ("getreg"), getreg, funcnameinc++);
    lua_getglobal(L, ("getreg"));
    lua_setglobal(L, ("getregistry"));
    Environment->make_global(L, ("compareinstances"), compareinstances, funcnameinc++);
}
} // namespace Cache
