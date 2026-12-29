#include "client/env/libs/instance/Instance.hpp"

#include "client/env/env.hpp"
#include "client/env/libs/closures/closures.hpp"
#include "core/diagnostics/log.hpp"

#include <Windows.h>

#include <lapi.h>
#include <lgc.h>
#include <lobject.h>
#include <ltable.h>
#include <lualib.h>

#include <cstring>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>
static bool can_read(uintptr_t address, size_t size = 1) noexcept
{
    if (address < 0x10000)
        return false;

    MEMORY_BASIC_INFORMATION mbi = {};
    if (VirtualQuery(reinterpret_cast<void*>(address), &mbi, sizeof(mbi)) == 0)
        return false;

    if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
        return false;

    uintptr_t regionEnd = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    return address + size >= address && address + size <= regionEnd;
}

static bool IsRobloxInstance(lua_State* L, int idx)
{

    if (!lua_isuserdata(L, idx))
        return false;
    lua_getglobal(L, ("typeof"));
    lua_pushvalue(L, idx);
    if (lua_pcall(L, 1, 1, 0) != LUA_OK)
    {
        lua_pop(L, 1);
        return false;
    }
    bool ok = lua_isstring(L, -1) && strcmp(lua_tostring(L, -1), ("Instance")) == 0;
    lua_pop(L, 1);
    return ok;
}

namespace
{
constexpr uintptr_t kInstanceScanMinPtr = 0x10000;
constexpr uintptr_t kInstanceScanMaxPtr = 0x7FFFFFFFFFFFULL;
constexpr size_t kChildStride = 16;
constexpr size_t kMaxChildrenPerInstance = 10000;

bool safe_read_u64(uintptr_t address, uintptr_t& out) noexcept
{
    if (address < kInstanceScanMinPtr)
        return false;
    __try
    {
        out = *reinterpret_cast<const uintptr_t*>(address);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

bool plausible_instance_ptr(uintptr_t ptr)
{
    return ptr >= kInstanceScanMinPtr && ptr <= kInstanceScanMaxPtr && (ptr & 7) == 0;
}

bool instance_has_engine_children(uintptr_t instance)
{
    if (!plausible_instance_ptr(instance))
        return false;

    uintptr_t container = 0;
    if (!safe_read_u64(instance + Offsets::DataModel::Children, container) || !plausible_instance_ptr(container))
        return false;

    uintptr_t start = 0;
    uintptr_t end = 0;
    if (!safe_read_u64(container, start) || !safe_read_u64(container + sizeof(uintptr_t), end))
        return false;
    if (!plausible_instance_ptr(start) || end <= start)
        return false;

    const uintptr_t bytes = end - start;
    return bytes <= kMaxChildrenPerInstance * kChildStride && (bytes % kChildStride) == 0;
}
} // namespace

int Instance::getinstances(lua_State* L)
{
    luaL_trimstack(L, 0);

    lua_createtable(L, 4096, 0);
    const int resultIdx = lua_gettop(L);
    int index = 0;
    std::unordered_set<const void*> seen;
    std::unordered_set<uintptr_t> knownInstances;

    lua_pushvalue(L, LUA_REGISTRYINDEX);
    lua_pushlightuserdata(L, reinterpret_cast<void*>(Roblox::InstanceBridge::UintPtr));
    lua_rawget(L, -2);

    if (lua_istable(L, -1))
    {
        // Snapshot the cache values first: reading through the weak bridge table
        // must not let a GC step change the table while lua_next walks it.
        lua_newtable(L);
        const int snapIdx = lua_gettop(L);
        int rawCount = 0;

        lua_pushnil(L);
        while (lua_next(L, -3) != 0)
        {
            if (lua_type(L, -1) == LUA_TUSERDATA)
                lua_rawseti(L, snapIdx, ++rawCount);
            else
                lua_pop(L, 1);
        }

        for (int i = 1; i <= rawCount; ++i)
        {
            lua_rawgeti(L, snapIdx, i);
            const char* tn = luaL_typename(L, -1);
            if (tn && strcmp(tn, ("Instance")) == 0)
            {
                void* ud = lua_touserdata(L, -1);
                uintptr_t raw = 0;
                if (ud && lua_objlen(L, -1) >= sizeof(uintptr_t))
                    std::memcpy(&raw, ud, sizeof(raw));
                if (!raw || knownInstances.insert(raw).second)
                {
                    if (seen.insert(ud).second)
                    {
                        lua_pushvalue(L, -1);
                        lua_rawseti(L, resultIdx, ++index);
                    }
                }
            }
            lua_pop(L, 1);
        }
        lua_pop(L, 1); // snapIdx
    }
    lua_pop(L, 2);

    // Include engine children of cached instances (for example the child of a
    // clone, which has no Lua userdata wrapper until someone touches it).
    // Breadth-first ensures direct children of every known instance are
    // discovered before deeper levels.
    constexpr int kMaxNewInstances = 8192;
    int newCount = 0;
    for (int qi = 1; qi <= index && newCount < kMaxNewInstances; ++qi)
    {
        lua_rawgeti(L, resultIdx, qi);
        if (!lua_isuserdata(L, -1) || strcmp(luaL_typename(L, -1), ("Instance")) != 0)
        {
            lua_pop(L, 1);
            continue;
        }

        void* ud = lua_touserdata(L, -1);
        uintptr_t raw = 0;
        if (!ud || lua_objlen(L, -1) < sizeof(uintptr_t))
        {
            lua_pop(L, 1);
            continue;
        }
        std::memcpy(&raw, ud, sizeof(raw));
        if (!raw || !instance_has_engine_children(raw))
        {
            lua_pop(L, 1);
            continue;
        }

        const int instIdx = lua_gettop(L);
        lua_getfield(L, instIdx, ("GetChildren"));
        if (!lua_isfunction(L, -1))
        {
            lua_pop(L, 2);
            continue;
        }
        lua_pushvalue(L, instIdx);
        if (lua_pcall(L, 1, 1, 0) != LUA_OK)
        {
            lua_pop(L, 2);
            continue;
        }

        if (lua_istable(L, -1))
        {
            const int childListIdx = lua_gettop(L);
            const int n = static_cast<int>(lua_objlen(L, childListIdx));
            for (int ci = 1; ci <= n && newCount < kMaxNewInstances; ++ci)
            {
                lua_rawgeti(L, childListIdx, ci);
                if (lua_isuserdata(L, -1) && strcmp(luaL_typename(L, -1), ("Instance")) == 0 &&
                    seen.insert(lua_touserdata(L, -1)).second)
                {
                    lua_pushvalue(L, -1);
                    lua_rawseti(L, resultIdx, ++index);
                    ++newCount;
                }
                lua_pop(L, 1);
            }
        }

        lua_pop(L, 2);
    }

    lua_settop(L, resultIdx);
    return 1;
}

int Instance::getnilinstances(lua_State* L)
{
    luaL_trimstack(L, 0);

    lua_pushvalue(L, LUA_REGISTRYINDEX);
    lua_pushlightuserdata(L, reinterpret_cast<void*>(Roblox::InstanceBridge::UintPtr));
    lua_rawget(L, -2);
    lua_remove(L, -2);

    if (!lua_istable(L, -1))
    {
        lua_pop(L, 1);
        lua_newtable(L);
        return 1;
    }

    // Snapshot userdata entries before calling typeof/__index so GC on the weak bridge table cannot disrupt lua_next.
    lua_newtable(L);
    const int snapIdx = lua_gettop(L);
    int rawCount = 0;

    lua_pushnil(L);
    while (lua_next(L, -3) != 0)
    {
        if (lua_type(L, -1) == LUA_TUSERDATA)
        {
            lua_rawseti(L, snapIdx, ++rawCount);
        }
        else
        {
            lua_pop(L, 1);
        }
    }

    lua_remove(L, -2); // pop bridge table, leaving snapshot table on top
    const int rawIdx = lua_gettop(L);

    lua_getglobal(L, ("game"));
    const int gameIdx = lua_gettop(L);

    lua_newtable(L);
    const int resultIdx = lua_gettop(L);
    int index = 0;

    for (int i = 1; i <= rawCount; ++i)
    {
        lua_rawgeti(L, rawIdx, i);

        if (lua_rawequal(L, -1, gameIdx))
        {
            lua_pop(L, 1);
            continue;
        }

        const char* tn = luaL_typename(L, -1);
        const bool isInst = tn && strcmp(tn, ("Instance")) == 0;

        if (isInst)
        {
            lua_getfield(L, -1, ("Parent"));
            const int parentType = lua_type(L, -1);
            lua_pop(L, 1);

            if (parentType == LUA_TNIL)
            {
                lua_rawseti(L, resultIdx, ++index);
                continue;
            }
        }

        lua_pop(L, 1);
    }

    lua_remove(L, gameIdx);
    lua_remove(L, rawIdx);
    return 1;
}

int Instance::isnetworkowner(lua_State* L)
{
    if (!L || !lua_isuserdata(L, 1))
    {
        lua_pushboolean(L, 0);
        return 1;
    }

    const char* tn = luaL_typename(L, 1);
    if (!tn || strcmp(tn, ("Instance")) != 0)
    {
        lua_pushboolean(L, 0);
        return 1;
    }

    lua_getfield(L, 1, ("IsA"));
    if (!lua_isfunction(L, -1))
    {
        lua_pop(L, 1);
        lua_pushboolean(L, 0);
        return 1;
    }
    lua_pushvalue(L, 1);
    lua_pushstring(L, ("BasePart"));
    if (lua_pcall(L, 2, 1, 0) != LUA_OK || !lua_toboolean(L, -1))
    {
        lua_pop(L, 1);
        lua_pushboolean(L, 0);
        return 1;
    }
    lua_pop(L, 1);

    lua_getfield(L, 1, ("Anchored"));
    const bool anchored = lua_isboolean(L, -1) && lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);
    if (anchored)
    {
        lua_pushboolean(L, 0);
        return 1;
    }

    lua_getfield(L, 1, ("ReceiveAge"));
    const bool owned = lua_isnumber(L, -1) && lua_tonumber(L, -1) == 0.0;
    lua_pop(L, 1);
    lua_pushboolean(L, owned ? 1 : 0);
    return 1;
}

int Instance::getspecialinfo(lua_State* L)
{

    if (!lua_isuserdata(L, 1))
    {
        lua_pushnil(L);
        return 1;
    }

    lua_newtable(L);
    int T = lua_gettop(L);

    lua_getfield(L, 1, ("Name"));
    lua_setfield(L, T, ("Name"));

    lua_getfield(L, 1, ("ClassName"));
    lua_setfield(L, T, ("ClassName"));

    lua_getfield(L, 1, ("GetFullName"));
    if (lua_isfunction(L, -1))
    {
        lua_pushvalue(L, 1);
        if (lua_pcall(L, 1, 1, 0) == LUA_OK)
            lua_setfield(L, T, ("FullName"));
        else
            lua_pop(L, 1);
    }
    else
    {
        lua_pop(L, 1);
    }

    void* ud = lua_touserdata(L, 1);
    uintptr_t instance = 0;
    if (ud)
    {
        instance = *reinterpret_cast<uintptr_t*>(ud);
        char buf[32];
        snprintf(buf, sizeof(buf), ("0x%llX"), (unsigned long long)instance);
        lua_pushstring(L, buf);
        lua_setfield(L, T, ("Handle"));
    }

    lua_getfield(L, 1, ("Parent"));
    lua_pushboolean(L, lua_isnil(L, -1) ? 1 : 0);
    lua_setfield(L, T, ("IsNil"));
    lua_pop(L, 1);

    lua_getfield(L, 1, ("Parent"));
    if (lua_isuserdata(L, -1))
    {
        lua_getfield(L, -1, ("ClassName"));
        bool isService = lua_isstring(L, -1) && strcmp(lua_tostring(L, -1), ("DataModel")) == 0;
        lua_pop(L, 1);
        lua_pushboolean(L, isService ? 1 : 0);
        lua_setfield(L, T, ("IsService"));
    }
    else
    {
        lua_pushboolean(L, 0);
        lua_setfield(L, T, ("IsService"));
    }
    lua_pop(L, 1);

    if (instance && !IsBadReadPtr(reinterpret_cast<void*>(instance + 0x30), 16))
    {
        uint64_t lo = *reinterpret_cast<uint64_t*>(instance + 0x30);
        uint64_t hi = *reinterpret_cast<uint64_t*>(instance + 0x38);
        char uid[48];
        snprintf(uid, sizeof(uid), ("%016llX%016llX"), (unsigned long long)hi, (unsigned long long)lo);
        lua_pushstring(L, uid);
        lua_setfield(L, T, ("UniqueId"));
    }

    lua_getfield(L, 1, ("Archivable"));
    lua_setfield(L, T, ("Archivable"));

    lua_getfield(L, 1, ("GetChildren"));
    if (lua_isfunction(L, -1))
    {
        lua_pushvalue(L, 1);
        if (lua_pcall(L, 1, 1, 0) == LUA_OK && lua_istable(L, -1))
        {
            lua_pushinteger(L, (int)lua_objlen(L, -1));
            lua_setfield(L, T, ("ChildCount"));
            lua_pop(L, 1);
        }
        else
            lua_pop(L, 1);
    }
    else
        lua_pop(L, 1);

    lua_getfield(L, 1, ("GetTags"));
    if (lua_isfunction(L, -1))
    {
        lua_pushvalue(L, 1);
        if (lua_pcall(L, 1, 1, 0) == LUA_OK)
            lua_setfield(L, T, ("Tags"));
        else
            lua_pop(L, 1);
    }
    else
        lua_pop(L, 1);

    lua_pushvalue(L, T);
    return 1;
}

int Instance::getthreads(lua_State* L)
{

    lua_newtable(L);
    int T = lua_gettop(L);
    int index = 0;

    global_State* g = L->global;
    if (!g)
        return 1;

    lua_State* main_thread = g->mainthread;
    if (!main_thread)
        return 1;

    lua_pushvalue(L, LUA_REGISTRYINDEX);
    int reg = lua_gettop(L);

    lua_pushnil(L);
    while (lua_next(L, reg) != 0)
    {
        if (lua_type(L, -1) == LUA_TTHREAD)
        {
            lua_State* thread = lua_tothread(L, -1);
            if (thread && thread != L)
            {
                lua_pushvalue(L, -1);
                lua_rawseti(L, T, ++index);
            }
        }
        lua_pop(L, 1);
    }
    lua_pop(L, 1);

    if (main_thread != L)
    {
        lua_pushthread(main_thread);
        lua_xmove(main_thread, L, 1);
        lua_rawseti(L, T, ++index);
    }

    lua_pushvalue(L, T);
    return 1;
}

int Instance::getsimulationradius(lua_State* L)
{

    if (!L)
    {
        lua_pushnumber(L, 0);
        lua_pushnumber(L, 0);
        return 2;
    }

    lua_getglobal(L, ("game"));
    if (!lua_isuserdata(L, -1))
    {
        lua_pop(L, 1);
        lua_pushnumber(L, 0);
        lua_pushnumber(L, 0);
        return 2;
    }

    lua_getfield(L, -1, ("GetService"));
    if (!lua_isfunction(L, -1))
    {
        lua_pop(L, 2);
        lua_pushnumber(L, 0);
        lua_pushnumber(L, 0);
        return 2;
    }

    lua_pushvalue(L, -2);
    lua_pushstring(L, ("Players"));

    if (lua_pcall(L, 2, 1, 0) != 0)
    {
        lua_pop(L, 2);
        lua_pushnumber(L, 0);
        lua_pushnumber(L, 0);
        return 2;
    }

    lua_getfield(L, -1, ("LocalPlayer"));
    if (lua_isuserdata(L, -1))
    {
        double simRadius = 1000.0;
        double maxSimRadius = 1000.0;

        lua_getglobal(L, ("gethiddenproperty"));
        if (lua_isfunction(L, -1))
        {
            lua_pushvalue(L, -2);
            lua_pushstring(L, ("SimulationRadius"));
            if (lua_pcall(L, 2, 1, 0) == 0)
            {
                if (lua_isnumber(L, -1))
                    simRadius = lua_tonumber(L, -1);
            }
            lua_pop(L, 1);

            lua_getglobal(L, ("gethiddenproperty"));
            if (lua_isfunction(L, -1))
            {
                lua_pushvalue(L, -2);
                lua_pushstring(L, ("MaximumSimulationRadius"));
                if (lua_pcall(L, 2, 1, 0) == 0)
                {
                    if (lua_isnumber(L, -1))
                        maxSimRadius = lua_tonumber(L, -1);
                }
                lua_pop(L, 1);
            }
            else
            {
                lua_pop(L, 1);
            }
        }
        else
        {
            lua_pop(L, 1);
        }

        lua_pushnumber(L, simRadius);
        lua_pushnumber(L, maxSimRadius);
        lua_remove(L, -3);
        lua_remove(L, -3);
        lua_remove(L, -3);
        return 2;
    }

    lua_pop(L, 2);
    lua_pushnumber(L, 0);
    lua_pushnumber(L, 0);
    return 2;
}

int Instance::setsimulationradius(lua_State* L)
{

    double radius = luaL_checknumber(L, 1);
    double maxRadius = luaL_optnumber(L, 2, radius);

    lua_getglobal(L, ("game"));
    lua_getfield(L, -1, ("GetService"));
    lua_pushvalue(L, -2);
    lua_pushstring(L, ("Players"));

    if (lua_pcall(L, 2, 1, 0) == 0)
    {
        lua_getfield(L, -1, ("LocalPlayer"));
        if (lua_isuserdata(L, -1))
        {
            lua_getglobal(L, ("sethiddenproperty"));
            if (lua_isfunction(L, -1))
            {
                lua_pushvalue(L, -2);
                lua_pushstring(L, ("SimulationRadius"));
                lua_pushnumber(L, radius);
                lua_pcall(L, 3, 0, 0);

                lua_getglobal(L, ("sethiddenproperty"));
                if (lua_isfunction(L, -1))
                {
                    lua_pushvalue(L, -2);
                    lua_pushstring(L, ("MaximumSimulationRadius"));
                    lua_pushnumber(L, maxRadius);
                    lua_pcall(L, 3, 0, 0);
                }
                else
                {
                    lua_pop(L, 1);
                }
            }
            else
            {
                lua_pop(L, 1);
                lua_pushnumber(L, radius);
                lua_setfield(L, -2, ("SimulationRadius"));

                lua_pushnumber(L, maxRadius);
                lua_setfield(L, -2, ("MaximumSimulationRadius"));
            }
        }
    }

    return 0;
}

int Instance::getinstancecache(lua_State* L)
{

    lua_newtable(L);
    int resultIdx = lua_gettop(L);

    lua_pushvalue(L, LUA_REGISTRYINDEX);
    lua_pushlightuserdata(L, reinterpret_cast<void*>(Roblox::InstanceBridge::UintPtr));
    lua_rawget(L, -2);

    if (!lua_istable(L, -1))
    {
        lua_pop(L, 2);
        return 1;
    }

    lua_pushnil(L);
    while (lua_next(L, -2) != 0)
    {
        if (!lua_isnil(L, -1) && lua_isuserdata(L, -2))
        {
            // Key is light userdata, value is instance
            lua_pushvalue(L, -2); // push key (light userdata)
            lua_pushvalue(L, -2); // push value (instance)
            lua_rawset(L, resultIdx);
        }
        lua_pop(L, 1);
    }
    lua_pop(L, 2);

    return 1;
}
inline int Instance::cloneref(lua_State* L)
{
    lua_check(L, 1);
    luaL_checktype(L, 1, LUA_TUSERDATA);
    const char* ud_t = luaL_typename(L, 1);
    if (!ud_t || strcmp(ud_t, "Instance") != 0)
        luaL_typeerrorL(L, 1, ("Instance"));

    const TValue* origTv = luaA_toobject(L, 1);
    Udata* origUd = ttisuserdata(origTv) ? uvalue(origTv) : nullptr;
    auto* srcPtr = static_cast<const std::shared_ptr<void>*>(lua_touserdata(L, 1));

    if (origUd && srcPtr && origUd->tag < LUA_UTAG_LIMIT && origUd->len == sizeof(std::shared_ptr<void>))
    {
        void* newMem = lua_newuserdatatagged(L, origUd->len, origUd->tag);
        new (newMem) std::shared_ptr<void>(*srcPtr);

        bool mtSet = false;
        lua_getuserdatametatable(L, origUd->tag);
        if (lua_istable(L, -1))
        {
            lua_setmetatable(L, -2);
            mtSet = true;
        }
        else
        {
            lua_pop(L, 1);
        }

        if (!mtSet)
        {
            luaL_getmetatable(L, ("Instance"));
            if (lua_istable(L, -1))
            {
                lua_setmetatable(L, -2);
                mtSet = true;
            }
            else
            {
                lua_pop(L, 1);
            }
        }

        if (!mtSet)
        {
            lua_getglobal(L, ("game"));
            if (lua_getmetatable(L, -1))
            {
                lua_setmetatable(L, -3);
                mtSet = true;
            }
            lua_pop(L, 1);
        }

        if (!mtSet && lua_getmetatable(L, 1))
            lua_setmetatable(L, -2);

        return 1;
    }

    const auto instance = *static_cast<void**>(lua_touserdata(L, 1));
    lua_pushlightuserdata(L, Roblox::PushInstance);
    lua_rawget(L, LUA_REGISTRYINDEX);
    LuaTable* bridgeTable = lua_istable(L, -1) ? hvalue(luaA_toobject(L, -1)) : nullptr;
    lua_pushlightuserdata(L, instance);
    lua_rawget(L, -2);
    lua_pushlightuserdata(L, instance);
    lua_pushnil(L);
    lua_rawset(L, -4);
    Roblox::PushInstance(L, lua_touserdata(L, 1));
    if (bridgeTable)
    {
        TValue key;
        setpvalue(&key, instance, 0);
        TValue* slot = luaH_set(L, bridgeTable, &key);
        const TValue* cachedTv = luaA_toobject(L, -2);
        setobj2t(L, slot, cachedTv);
        luaC_barrierfast(L, bridgeTable);
    }
    return 1;
}

int Instance::getmodules(lua_State* L)
{
    luaL_trimstack(L, 0);

    lua_newtable(L);
    int resultIdx = lua_gettop(L);
    int index = 0;

    lua_pushvalue(L, LUA_REGISTRYINDEX);
    lua_pushlightuserdata(L, reinterpret_cast<void*>(Roblox::InstanceBridge::UintPtr));
    lua_rawget(L, -2);

    if (lua_istable(L, -1))
    {
        lua_pushnil(L);
        while (lua_next(L, -2) != 0)
        {
            if (!lua_isnil(L, -1))
            {
                lua_getglobal(L, ("typeof"));
                lua_pushvalue(L, -2);
                if (lua_pcall(L, 1, 1, 0) == LUA_OK)
                {
                    bool isInst = lua_isstring(L, -1) && strcmp(lua_tostring(L, -1), ("Instance")) == 0;
                    lua_pop(L, 1);

                    if (isInst)
                    {
                        lua_getfield(L, -1, ("ClassName"));
                        bool isModule = lua_isstring(L, -1) && strcmp(lua_tostring(L, -1), ("ModuleScript")) == 0;
                        lua_pop(L, 1);

                        if (isModule)
                        {
                            lua_pushvalue(L, -1);
                            lua_rawseti(L, resultIdx, ++index);
                        }
                    }
                }
                else
                {
                    lua_pop(L, 1);
                }
            }
            lua_pop(L, 1);
        }
    }

    lua_pop(L, 2);
    lua_settop(L, resultIdx);
    return 1;
}

int Instance::getinstancesbyclass(lua_State* L)
{
    const char* className = luaL_checkstring(L, 1);

    lua_newtable(L);
    int resultIdx = lua_gettop(L);
    int index = 0;

    lua_getglobal(L, ("game"));
    if (lua_isnil(L, -1))
    {
        lua_pop(L, 1);
        return 1;
    }

    lua_getfield(L, -1, ("GetDescendants"));
    lua_pushvalue(L, -2);
    if (lua_pcall(L, 1, 1, 0) != LUA_OK)
    {
        lua_pop(L, 2);
        return 1;
    }

    if (lua_istable(L, -1))
    {
        int n = lua_objlen(L, -1);
        for (int i = 1; i <= n; ++i)
        {
            lua_rawgeti(L, -1, i);
            if (lua_isuserdata(L, -1))
            {
                lua_getfield(L, -1, ("ClassName"));
                bool match = lua_isstring(L, -1) && strcmp(lua_tostring(L, -1), className) == 0;
                lua_pop(L, 1);

                if (match)
                {
                    lua_pushvalue(L, -1);
                    lua_rawseti(L, resultIdx, ++index);
                }
            }
            lua_pop(L, 1);
        }
    }

    lua_settop(L, resultIdx);
    return 1;
}

int getservice(lua_State* L)
{
    const char* name = luaL_checkstring(L, 1);
    lua_getglobal(L, "game");
    if (!lua_isuserdata(L, -1))
    {
        lua_pop(L, 1);
        lua_pushnil(L);
        return 1;
    }
    lua_getfield(L, -1, "GetService");
    if (!lua_isfunction(L, -1))
    {
        lua_pop(L, 2);
        lua_pushnil(L);
        return 1;
    }
    lua_pushvalue(L, -2);
    lua_pushstring(L, name);
    if (lua_pcall(L, 2, 1, 0) != LUA_OK)
    {
        lua_pop(L, 2);
        lua_pushnil(L);
        return 1;
    }
    lua_remove(L, -2);
    return 1;
}

int getinstancesbytag(lua_State* L)
{
    const char* tag = luaL_checkstring(L, 1);
    lua_getglobal(L, "game");
    if (!lua_isuserdata(L, -1))
    {
        lua_pop(L, 1);
        lua_newtable(L);
        return 1;
    }
    lua_getfield(L, -1, "GetService");
    lua_pushvalue(L, -2);
    lua_pushstring(L, "CollectionService");
    if (lua_pcall(L, 2, 1, 0) != LUA_OK || !lua_isuserdata(L, -1))
    {
        lua_settop(L, 1);
        lua_newtable(L);
        return 1;
    }
    lua_getfield(L, -1, "GetTagged");
    lua_pushvalue(L, -2);
    lua_pushstring(L, tag);
    if (lua_pcall(L, 2, 1, 0) != LUA_OK || !lua_istable(L, -1))
    {
        lua_settop(L, 1);
        lua_newtable(L);
        return 1;
    }
    return 1;
}

void Instance::register_lib(lua_State* L)
{
    if (!L)
        return;

    Environment->make_global(L, ("getnilinstances"), Instance::getnilinstances, Instance::funcnameinc++);
    Environment->make_global(L, ("cloneref"), Instance::cloneref, Instance::funcnameinc++);
    Environment->make_global(L, ("clonereference"), Instance::cloneref, Instance::funcnameinc++);
    Environment->make_global(L, ("getinstances"), Instance::getinstances, Instance::funcnameinc++);
    Environment->make_global(L, ("getallinstances"), Instance::getinstances, Instance::funcnameinc++);
    Environment->make_global(L, ("getmodules"), Instance::getmodules, Instance::funcnameinc++);
    Environment->make_global(L, ("getinstancesbyclass"), Instance::getinstancesbyclass, Instance::funcnameinc++);
    Environment->make_global(L, ("isnetworkowner"), Instance::isnetworkowner, Instance::funcnameinc++);
    Environment->make_global(L, ("getspecialinfo"), Instance::getspecialinfo, Instance::funcnameinc++);
    Environment->make_global(L, ("getthreads"), Instance::getthreads, Instance::funcnameinc++);
    Environment->make_global(L, ("getsimulationradius"), Instance::getsimulationradius, Instance::funcnameinc++);
    Environment->make_global(L, ("setsimulationradius"), Instance::setsimulationradius, Instance::funcnameinc++);
    Environment->make_global(L, ("getinstancecache"), Instance::getinstancecache, Instance::funcnameinc++);
    Environment->make_global(L, ("getservice"), getservice, Instance::funcnameinc++);
    Environment->make_global(L, ("getinstancesbytag"), getinstancesbytag, Instance::funcnameinc++);
    Environment->make_global(L, ("get_instances_by_tag"), getinstancesbytag, Instance::funcnameinc++);
}
