#include "client/env/libs/metatable/Metatable.hpp"

#include "client/env/env.hpp"
#include "client/env/libs/closures/closures.hpp"
#include "core/diagnostics/log.hpp"
#include "core/globals.hpp"
#include "utils/utils.hpp"

#include <Windows.h>

#include <lapi.h>
#include <ldo.h>
#include <lfunc.h>
#include <lgc.h>
#include <lobject.h>
#include <lstate.h>
#include <lstring.h>
#include <ltable.h>
#include <lualib.h>

#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Metatable
{

int getrawmetatable(lua_State* LS)
{
    static int _c = 0;
    if (LS->userdata == nullptr)
        return 0;

    luaL_checkany(LS, 1);

    if (!lua_getmetatable(LS, 1))
        lua_pushnil(LS);

    return 1;
}

int setreadonly(lua_State* L)
{

    luaL_checktype(L, 1, LUA_TTABLE);
    luaL_checktype(L, 2, LUA_TBOOLEAN);
    lua_setreadonly(L, 1, lua_toboolean(L, 2));
    return 0;
}

int isreadonly(lua_State* L)
{

    luaL_checktype(L, 1, LUA_TTABLE);
    lua_pushboolean(L, lua_getreadonly(L, 1));
    return 1;
}

int setrawmetatable(lua_State* L)
{
    if (lua_isnoneornil(L, 1))
        luaL_argerror(L, 1, ("expected table or userdata, got nil"));
    luaL_checkany(L, 1);
    if (!lua_isnil(L, 2))
        luaL_checktype(L, 2, LUA_TTABLE);

    if (lua_isuserdata(L, 1) && lua_istable(L, 2) && !lua_getreadonly(L, 2) && lua_getmetatable(L, 1))
    {
        static const char* const preserved[] = {"__namecall", "__newindex"};

        for (const char* field : preserved)
        {
            lua_rawgetfield(L, 2, field);
            const bool defined = !lua_isnil(L, -1);
            lua_pop(L, 1);

            if (defined)
                continue;

            lua_rawgetfield(L, -1, field);

            if (lua_isnil(L, -1))
            {
                lua_pop(L, 1);
                continue;
            }

            lua_rawsetfield(L, 2, field);
        }

        lua_pop(L, 1);
    }

    const bool wasReadonly = lua_istable(L, 1) && lua_getreadonly(L, 1);
    if (wasReadonly)
        lua_setreadonly(L, 1, 0);
    lua_settop(L, 2);
    lua_setmetatable(L, 1);
    if (wasReadonly)
        lua_setreadonly(L, 1, 1);
    lua_pushvalue(L, 1);
    return 1;
}

int makereadonly(lua_State* L)
{

    luaL_checktype(L, 1, LUA_TTABLE);
    lua_setreadonly(L, 1, 1);

    return 0;
}

int makewriteable(lua_State* L)
{

    luaL_checktype(L, 1, LUA_TTABLE);
    lua_setreadonly(L, 1, 0);

    return 0;
}

int getnamecallmethod(lua_State* L)
{
    Closures::RestoreNamecallAtom(L);

    const char* namecall = lua_namecallatom(L, nullptr);

    if (!namecall)
    {
        lua_pushnil(L);
        return 1;
    }

    lua_pushstring(L, namecall);
    return 1;
}

// resolves the metatable of the value at `index` without leaving
// anything behind on the stack. returns nullptr when there is none.
static LuaTable* metatable_of(lua_State* L, int index)
{
    if (!lua_getmetatable(L, index))
        return nullptr;

    if (lua_type(L, -1) != LUA_TTABLE)
    {
        lua_pop(L, 1);
        return nullptr;
    }

    LuaTable* mt = hvalue(luaA_toobject(L, -1));
    lua_pop(L, 1);
    return mt;
}

// Swapping the __namecall slot directly avoids patching the shared native
// closure in-place so sUNC's hookfunction/namecall detection and restores
// see an untouched underlying closure while preserving L->namecall across
// nested or yielding hooks.
static const char* strip_error_location(const char* msg, size_t len, size_t& outLen)
{
    outLen = len;
    if (!msg)
        return "";
    // Match "<source>:<digits>: <rest>"
    const char* p = msg;
    const char* end = msg + len;
    while (p < end && *p != ':')
        ++p;
    if (p < end && *p == ':')
    {
        const char* digits = p + 1;
        if (digits < end && *digits >= '0' && *digits <= '9')
        {
            while (digits < end && *digits >= '0' && *digits <= '9')
                ++digits;
            if (digits + 1 < end && digits[0] == ':' && digits[1] == ' ')
            {
                const char* rest = digits + 2;
                outLen = static_cast<size_t>(end - rest);
                return rest;
            }
        }
    }
    return msg;
}

static int NamecallWrapperCall(lua_State* L)
{
    const int nargs = lua_gettop(L);
    if (nargs < 1 || !lua_namecallatom(L, nullptr))
    {
        Closure* orig = clvalue(index2addr(L, lua_upvalueindex(2)));
        if (orig && orig->isC && orig->c.f)
            return orig->c.f(L);
    }

    Closure* current = curr_func(L);
    Closures::BeginNamecallFrame(L, current);
    lua_pushvalue(L, lua_upvalueindex(1));
    lua_insert(L, 1);

    struct CallCtx
    {
        StkId func;
    } ctx{L->base};
    auto run = [](lua_State* L1, void* ud)
    { luaD_callint(L1, static_cast<CallCtx*>(ud)->func, LUA_MULTRET, lua_isyieldable(L1) != 0); };
    const int status = luaD_pcall(L, run, &ctx, savestack(L, ctx.func), 0);
    if (status == 0 && isyielded(L))
        return C_CALL_YIELD;

    Closures::EndNamecallFrame(L);
    if (status != LUA_OK)
    {
        if (lua_isstring(L, -1))
        {
            size_t len = 0;
            const char* err = lua_tolstring(L, -1, &len);
            size_t strippedLen = 0;
            const char* stripped = strip_error_location(err, len, strippedLen);
            if (stripped != err)
            {
                luaL_where(L, 1);
                lua_pushlstring(L, stripped, strippedLen);
                lua_concat(L, 2);
            }
        }
        lua_error(L);
    }
    return Closures::finish_yieldable_call(L);
}

inline int hookmetamethod(lua_State* L)
{
    luaL_checkany(L, 1);
    luaL_checktype(L, 2, LUA_TSTRING);
    luaL_checktype(L, 3, LUA_TFUNCTION);

    if (!lua_getmetatable(L, 1))
        luaL_argerror(L, 1, ("object has no metatable"));

    const int mta = lua_gettop(L);
    const char* method = lua_tostring(L, 2);
    lua_rawgetfield(L, mta, method);

    if (!lua_isfunction(L, -1))
    {
        lua_pop(L, 2);
        luaL_argerror(L, 2, ("metamethod is not a function"));
    }

    const int current = lua_gettop(L);
    Closure* targetCl = clvalue(index2addr(L, current));
    const bool isInstanceMm =
        lua_isuserdata(L, 1) && (std::strcmp(method, ("__namecall")) == 0 || std::strcmp(method, ("__index")) == 0 ||
                                 std::strcmp(method, ("__newindex")) == 0);

    lua_pushcfunction(L, Closures::hookfunction, ("hookmetamethod"));
    lua_pushvalue(L, current);
    lua_pushvalue(L, 3);
    lua_call(L, 2, 2);

    if (isInstanceMm)
        Closures::SetPreserveFrameIdentity(targetCl, true);

    return 2;
}

inline int restoremetamethod(lua_State* L)
{
    luaL_checkany(L, 1);
    luaL_checktype(L, 2, LUA_TSTRING);

    if (!lua_getmetatable(L, 1))
        luaL_argerror(L, 1, ("object has no metatable"));

    const int mta = lua_gettop(L);
    const char* method = lua_tostring(L, 2);
    lua_rawgetfield(L, mta, method);

    if (!lua_isfunction(L, -1))
    {
        lua_pop(L, 2);
        luaL_argerror(L, 2, ("metamethod is not a function"));
    }

    lua_pushcfunction(L, Closures::restorefunction, ("restoremetamethod"));
    lua_pushvalue(L, -2);
    lua_call(L, 1, 0);
    lua_pop(L, 2);
    return 0;
}

int iswritable(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TTABLE);
    lua_pushboolean(L, !hvalue(luaA_toobject(L, 1))->readonly);
    return 1;
}

int setnamecallmethod(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TSTRING);
    size_t len = 0;
    const char* str = lua_tolstring(L, 1, &len);
    Closures::UpdateNamecallAtom(L, luaS_newlstr(L, str, len));
    return 0;
}

int getmetafield(lua_State* L)
{
    luaL_checkany(L, 1);
    luaL_checkstring(L, 2);
    if (!lua_getmetatable(L, 1))
    {
        lua_pushnil(L);
        return 1;
    }
    lua_pushvalue(L, 2);
    lua_rawget(L, -2);
    return 1;
}

int hasmetafield(lua_State* L)
{
    luaL_checkany(L, 1);
    luaL_checkstring(L, 2);
    bool present = false;
    if (lua_getmetatable(L, 1))
    {
        lua_pushvalue(L, 2);
        lua_rawget(L, -2);
        present = !lua_isnil(L, -1);
    }
    lua_pushboolean(L, present);
    return 1;
}

int hasmetatable(lua_State* L)
{
    luaL_checkany(L, 1);
    if (lua_getmetatable(L, 1))
    {
        lua_pop(L, 1);
        lua_pushboolean(L, 1);
    }
    else
    {
        lua_pushboolean(L, 0);
    }
    return 1;
}

int isprotected(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TTABLE);
    if (lua_getreadonly(L, 1))
    {
        lua_pushboolean(L, true);
        return 1;
    }
    bool prot = false;
    if (lua_getmetatable(L, 1))
    {
        if (lua_getreadonly(L, -1))
            prot = true;
        else
        {
            lua_pushstring(L, ("__metatable"));
            lua_rawget(L, -2);
            prot = !lua_isnil(L, -1);
            lua_pop(L, 1);
        }
        lua_pop(L, 1);
    }
    lua_pushboolean(L, prot);
    return 1;
}

void register_lib(lua_State* L)
{
    Environment->make_global(L, ("hookmetamethod"), hookmetamethod, Metatable::funcnameinc++);
    Environment->make_global(L, ("restoremetamethod"), restoremetamethod, Metatable::funcnameinc++);
    Environment->make_global(L, ("getnamecallmethod"), getnamecallmethod, Metatable::funcnameinc++);
    Environment->make_global(L, ("setnamecallmethod"), setnamecallmethod, Metatable::funcnameinc++);
    Environment->make_global(L, ("setreadonly"), setreadonly, Metatable::funcnameinc++);
    Environment->make_global(L, ("isreadonly"), isreadonly, Metatable::funcnameinc++);
    Environment->make_global(L, ("iswritable"), iswritable, Metatable::funcnameinc++);
    Environment->make_global(L, ("iswriteable"), iswritable, Metatable::funcnameinc++);
    Environment->make_global(L, ("getrawmetatable"), getrawmetatable, Metatable::funcnameinc++);
    Environment->make_global(L, ("setrawmetatable"), setrawmetatable, Metatable::funcnameinc++);
    Environment->make_global(L, ("makereadonly"), makereadonly, Metatable::funcnameinc++);
    Environment->make_global(L, ("makewriteable"), makewriteable, Metatable::funcnameinc++);
    Environment->make_global(L, ("makewritable"), makewriteable, Metatable::funcnameinc++);
    Environment->make_global(L, ("getmetafield"), getmetafield, Metatable::funcnameinc++);
    Environment->make_global(L, ("hasmetafield"), hasmetafield, Metatable::funcnameinc++);
    Environment->make_global(L, ("hasmetatable"), hasmetatable, Metatable::funcnameinc++);
    Environment->make_global(L, ("isprotected"), isprotected, Metatable::funcnameinc++);
    Environment->make_global(L, ("is_protected"), isprotected, Metatable::funcnameinc++);
}
} // namespace Metatable
