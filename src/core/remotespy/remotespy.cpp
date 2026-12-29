#include "core/remotespy/remotespy.hpp"

#include "client/env/libs/reflection/reflection.hpp"
#include "core/diagnostics/log.hpp"
#include "core/embed/embedded_scripts.hpp"
#include "core/execution/execution.hpp"
#include "core/globals.hpp"

#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace RemoteSpy
{
namespace
{
struct State
{
    std::mutex mutex;
    std::vector<RemoteInfo> remotes;
    std::unordered_map<uintptr_t, uint64_t> remote_by_address;
    std::deque<CallInfo> calls;
    uint64_t next_id = 1;
    uint64_t next_call_id = 1;
    std::atomic<bool> paused{false};
    std::atomic<bool> enabled{false}; // default off; only the user can turn hooks on
    bool watcher_installed = false;
    uint64_t watcher_generation = 0;
    lua_State* watcher_lua = nullptr;
    std::unordered_set<uintptr_t> attached_instances;
    std::string pending_execute;
};

State& GetState()
{
    static State state;
    return state;
}

std::string Lower(std::string_view value)
{
    std::string out;
    out.reserve(value.size());
    for (unsigned char c : value)
        out.push_back(static_cast<char>(c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c));
    return out;
}

std::string ReadLuaString(lua_State* L, int idx, size_t limit = 240)
{
    if (!L || !lua_isstring(L, idx))
        return {};
    size_t len = 0;
    const char* s = lua_tolstring(L, idx, &len);
    if (!s)
        return {};
    if (len > limit)
        len = limit;
    std::string out;
    out.reserve(len);
    for (size_t i = 0; i < len; ++i)
    {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c == 92)
            out += "\\\\";
        else if (c == 34)
            out += "\\\"";
        else if (c == 10)
            out += "\n";
        else if (c == 13)
            out += "\r";
        else if (c == 9)
            out += "\t";
        else if (c >= 0x20 && c < 0x7f)
            out.push_back(static_cast<char>(c));
        else
        {
            char buf[16];
            snprintf(buf, sizeof(buf), "x%02x", c);
            out += buf;
        }
    }
    return out;
}

void AppendTruncated(std::string& out, const std::string& value, size_t max_len)
{
    if (out.size() >= max_len)
        return;
    if (out.size() + value.size() <= max_len)
    {
        out += value;
        return;
    }
    out.append(value.data(), max_len - out.size());
    out += "...";
}

void FormatValue(lua_State* L, int idx, int depth, std::unordered_set<const void*>& seen, std::string& out,
                 size_t max_len);

void FormatTable(lua_State* L, int idx, int depth, std::unordered_set<const void*>& seen, std::string& out,
                 size_t max_len)
{
    const void* ptr = lua_topointer(L, idx);
    if (!ptr || seen.count(ptr))
    {
        AppendTruncated(out, "<cycle>", max_len);
        return;
    }
    if (depth <= 0)
    {
        AppendTruncated(out, "{...}", max_len);
        return;
    }
    seen.insert(ptr);
    AppendTruncated(out, "{", max_len);
    idx = lua_absindex(L, idx);
    lua_pushnil(L);
    int count = 0;
    while (lua_next(L, idx) != 0)
    {
        if (count >= 12)
        {
            lua_pop(L, 1);
            AppendTruncated(out, ", ...", max_len);
            break;
        }
        if (count > 0)
            AppendTruncated(out, ", ", max_len);
        FormatValue(L, -2, depth - 1, seen, out, max_len);
        AppendTruncated(out, "=", max_len);
        FormatValue(L, -1, depth - 1, seen, out, max_len);
        lua_pop(L, 1);
        ++count;
    }
    AppendTruncated(out, "}", max_len);
    seen.erase(ptr);
}

void FormatValue(lua_State* L, int idx, int depth, std::unordered_set<const void*>& seen, std::string& out,
                 size_t max_len)
{
    if (out.size() >= max_len)
        return;
    const int type = lua_type(L, idx);
    switch (type)
    {
    case LUA_TNIL:
        AppendTruncated(out, "nil", max_len);
        break;
    case LUA_TBOOLEAN:
        AppendTruncated(out, lua_toboolean(L, idx) ? "true" : "false", max_len);
        break;
    case LUA_TNUMBER:
    {
        char buf[64];
        snprintf(buf, sizeof(buf), "%.15g", static_cast<double>(lua_tonumber(L, idx)));
        AppendTruncated(out, buf, max_len);
        break;
    }
    case LUA_TSTRING:
        AppendTruncated(out, "\"", max_len);
        AppendTruncated(out, ReadLuaString(L, idx), max_len);
        AppendTruncated(out, "\"", max_len);
        break;
    case LUA_TTABLE:
        FormatTable(L, idx, depth, seen, out, max_len);
        break;
    case LUA_TUSERDATA:
    {
        std::string cls;
        if (Reflection::get_object_class_name(L, idx, cls))
        {
            AppendTruncated(out, cls, max_len);
            AppendTruncated(out, "@", max_len);
            char buf[32];
            snprintf(buf, sizeof(buf), "%p", lua_topointer(L, idx));
            AppendTruncated(out, buf, max_len);
        }
        else
            AppendTruncated(out, "userdata", max_len);
        break;
    }
    case LUA_TFUNCTION:
        AppendTruncated(out, "function", max_len);
        break;
    default:
        AppendTruncated(out, lua_typename(L, type), max_len);
        break;
    }
}

std::string FormatArgs(lua_State* L, int start, int end)
{
    std::string out;
    std::unordered_set<const void*> seen;
    constexpr size_t kMaxArgs = 2048;
    if (start > end)
        return out;
    lua_rawcheckstack(L, 4);
    for (int i = start; i <= end; ++i)
    {
        if (i > start)
            AppendTruncated(out, ", ", kMaxArgs);
        FormatValue(L, i, 3, seen, out, kMaxArgs);
        if (out.size() >= kMaxArgs)
            break;
    }
    return out;
}

std::string ReadInstanceName(lua_State* L, int idx)
{
    if (!L || !lua_isuserdata(L, idx))
        return {};
    const int top = lua_gettop(L);
    lua_getfield(L, idx, "Name");
    std::string value;
    if (lua_isstring(L, -1))
        value = ReadLuaString(L, -1, 128);
    lua_settop(L, top);
    return value;
}

std::string CurrentOrigin(lua_State* L)
{
    if (!L)
        return {};
    lua_Debug ar{};
    if (lua_getinfo(L, 1, "s", &ar) && ar.short_src && ar.short_src[0] && strcmp(ar.short_src, "[C]") != 0)
        return ar.short_src;
    return {};
}

std::string ReadInstancePath(lua_State* L, int idx)
{
    if (!L || !lua_isuserdata(L, idx))
        return {};
    const int top = lua_gettop(L);
    lua_getfield(L, idx, "GetFullName");
    std::string path;
    if (lua_isfunction(L, -1))
    {
        lua_pushvalue(L, idx);
        if (lua_pcall(L, 1, 1, 0) == LUA_OK && lua_isstring(L, -1))
            path = ReadLuaString(L, -1, 512);
        else
            lua_pop(L, 1);
    }
    else
        lua_pop(L, 1);
    lua_settop(L, top);
    return path;
}

uint64_t RegisterRemoteLocked(State& st, uintptr_t address, const std::string& class_name, const std::string& name,
                              const std::string& path)
{
    auto it = st.remote_by_address.find(address);
    if (it != st.remote_by_address.end())
    {
        for (auto& r : st.remotes)
            if (r.id == it->second)
            {
                if (!name.empty() && r.name != name)
                    r.name = name;
                if (!path.empty() && r.path != path)
                    r.path = path;
                return r.id;
            }
    }
    RemoteInfo info;
    info.id = st.next_id++;
    info.address = address;
    info.class_name = class_name;
    info.name = name;
    info.path = path;
    const uint64_t id = info.id;
    st.remotes.push_back(std::move(info));
    st.remote_by_address[address] = id;
    if (st.remotes.size() > 1024)
    {
        const uint64_t drop = st.remotes.front().id;
        st.remote_by_address.erase(st.remotes.front().address);
        st.remotes.erase(st.remotes.begin());
        auto& calls = st.calls;
        calls.erase(
            std::remove_if(calls.begin(), calls.end(), [drop](const CallInfo& c) { return c.remote_id == drop; }),
            calls.end());
    }
    return id;
}

void RecordCall(lua_State* L, int targetIdx, const std::string& method, int argStart, int argEnd, bool outgoing,
                bool blocked)
{
    State& st = GetState();
    if (!st.enabled.load(std::memory_order_acquire) || st.paused.load(std::memory_order_acquire))
        return;
    std::string class_name;
    if (!Reflection::get_object_class_name(L, targetIdx, class_name))
        return;
    const std::string lowerClass = Lower(class_name);
    if (lowerClass != "remoteevent" && lowerClass != "unreliableremoteevent" && lowerClass != "remotefunction" &&
        lowerClass != "bindableevent" && lowerClass != "bindablefunction")
        return;
    uintptr_t address = 0;
    if (lua_isuserdata(L, targetIdx))
    {
        void* ud = lua_touserdata(L, targetIdx);
        if (ud && Reflection::can_read(reinterpret_cast<uintptr_t>(ud), sizeof(uintptr_t)))
            address = *reinterpret_cast<uintptr_t*>(ud);
    }
    if (!address)
        return;
    std::string remoteName;
    std::string remotePath;
    bool knownRemote = false;
    {
        std::lock_guard<std::mutex> lock(st.mutex);
        auto it = st.remote_by_address.find(address);
        if (it != st.remote_by_address.end())
        {
            for (const auto& r : st.remotes)
                if (r.id == it->second)
                {
                    remoteName = r.name;
                    remotePath = r.path;
                    knownRemote = true;
                    break;
                }
        }
    }
    if (!knownRemote)
    {
        remoteName = ReadInstanceName(L, targetIdx);
        remotePath = ReadInstancePath(L, targetIdx);
    }
    std::string args = FormatArgs(L, argStart, argEnd);
    std::string origin = CurrentOrigin(L);
    const uint64_t now = GetTickCount64();
    std::lock_guard<std::mutex> lock(st.mutex);
    const uint64_t rid = RegisterRemoteLocked(st, address, class_name, remoteName, remotePath);
    for (auto& r : st.remotes)
        if (r.id == rid)
        {
            r.calls++;
            r.last_tick = now;
            break;
        }
    CallInfo call;
    call.id = st.next_call_id++;
    call.remote_id = rid;
    call.tick = now;
    call.outgoing = outgoing;
    call.blocked = blocked;
    call.method = method;
    call.args = std::move(args);
    call.origin = std::move(origin);
    call.remote_class = class_name;
    call.remote_name = remoteName;
    call.remote_path = remotePath;
    st.calls.push_back(std::move(call));
    if (st.calls.size() > 4000)
        st.calls.pop_front();
}

// ── C++ watcher ─────────────────────────────────────────────────────────────
// Discovery and interception live here instead of in a Lua chunk: the Lua
// script had to be compiled and executed in the game state, scanned the whole
// tree through GetDescendants, and wrapped every fired event in a Lua closure
// plus pcall. Connections are still engine signals, but their callbacks are C
// closures registered from C++, so a remote call costs one C call and no Lua
// allocation.

uintptr_t instance_address_from_userdata(lua_State* L, int idx)
{
    if (!L || !lua_isuserdata(L, idx))
        return 0;
    void* ud = lua_touserdata(L, idx);
    if (!ud || !Reflection::can_read(reinterpret_cast<uintptr_t>(ud), sizeof(uintptr_t)))
        return 0;
    return *reinterpret_cast<uintptr_t*>(ud);
}

void remote_flags_for(uintptr_t addr, bool& blocked, bool& ignored)
{
    blocked = false;
    ignored = false;
    State& st = GetState();
    std::lock_guard<std::mutex> lock(st.mutex);
    auto it = st.remote_by_address.find(addr);
    if (it == st.remote_by_address.end())
        return;
    for (const auto& r : st.remotes)
        if (r.id == it->second)
        {
            blocked = r.blocked;
            ignored = r.ignored;
            break;
        }
}

int spy_event_handler(lua_State* L)
{
    const int nargs = lua_gettop(L);
    State& st = GetState();
    if (!st.enabled.load(std::memory_order_acquire))
        return 0;
    lua_pushvalue(L, lua_upvalueindex(1));
    const uintptr_t addr = instance_address_from_userdata(L, -1);
    const char* method = lua_tostring(L, lua_upvalueindex(2));
    if (!addr || !method)
    {
        lua_pop(L, 1);
        return 0;
    }
    bool blocked = false;
    bool ignored = false;
    remote_flags_for(addr, blocked, ignored);
    if (!ignored)
        RecordCall(L, nargs + 1, std::string(method), 1, nargs, false, blocked);
    lua_pop(L, 1);
    return 0;
}

int spy_callback_handler(lua_State* L)
{
    const int nargs = lua_gettop(L);
    State& st = GetState();
    bool blocked = false;
    if (st.enabled.load(std::memory_order_acquire))
    {
        lua_pushvalue(L, lua_upvalueindex(2));
        const uintptr_t addr = instance_address_from_userdata(L, -1);
        const char* method = lua_tostring(L, lua_upvalueindex(3));
        if (addr && method)
        {
            bool ignored = false;
            remote_flags_for(addr, blocked, ignored);
            if (!ignored)
                RecordCall(L, nargs + 1, std::string(method), 1, nargs, false, blocked);
        }
        lua_pop(L, 1);
        if (blocked)
            return 0;
    }
    lua_pushvalue(L, lua_upvalueindex(1));
    lua_insert(L, 1);
    if (lua_pcall(L, nargs, LUA_MULTRET, 0) != LUA_OK)
    {
        lua_pop(L, 1);
        return 0;
    }
    return lua_gettop(L);
}

// Registry key of the table that roots every RBXScriptConnection the spy holds.
// The connections stay alive only while that table does, so it is only ever
// replaced together with a state swap, never while handlers are active.
char g_spy_conn_table_key = 0;
// Field inside that table holding the next free slot. lua_objlen rescans the
// table on every append, so the length is kept here instead: O(1) per attach.
char g_spy_conn_count_key = 0;

constexpr int kSpyConnInitialSlots = 8;

void spy_conn_rebind(lua_State* L)
{
    if (!L)
        return;
    lua_createtable(L, kSpyConnInitialSlots, 1);
    lua_pushlightuserdata(L, &g_spy_conn_count_key);
    lua_pushinteger(L, 0);
    lua_rawset(L, -3);
    lua_pushlightuserdata(L, &g_spy_conn_table_key);
    lua_pushvalue(L, -2);
    lua_settable(L, LUA_REGISTRYINDEX);
    lua_pop(L, 1);
}

void spy_keep_userdata(lua_State* L, int idx)
{
    if (!L)
        return;
    idx = lua_absindex(L, idx);
    lua_pushlightuserdata(L, &g_spy_conn_table_key);
    lua_gettable(L, LUA_REGISTRYINDEX);
    if (!lua_istable(L, -1))
    {
        lua_pop(L, 1);
        spy_conn_rebind(L);
        lua_pushlightuserdata(L, &g_spy_conn_table_key);
        lua_gettable(L, LUA_REGISTRYINDEX);
        if (!lua_istable(L, -1))
        {
            lua_pop(L, 1);
            return;
        }
    }
    lua_pushlightuserdata(L, &g_spy_conn_count_key);
    lua_rawget(L, -2);
    lua_Integer n = lua_tointeger(L, -1);
    if (n < 0)
        n = 0;
    lua_pop(L, 1);
    lua_pushvalue(L, idx);
    lua_rawseti(L, -2, static_cast<int>(n) + 1);
    lua_pushlightuserdata(L, &g_spy_conn_count_key);
    lua_pushinteger(L, n + 1);
    lua_rawset(L, -3);
    lua_pop(L, 1);
}

void spy_attach_instance(lua_State* L, int instIdx);

int spy_descendant_added(lua_State* L)
{
    State& st = GetState();
    if (!st.enabled.load(std::memory_order_acquire))
        return 0;
    if (lua_isuserdata(L, 1))
        spy_attach_instance(L, 1);
    return 0;
}

void spy_attach_instance(lua_State* L, int instIdx)
{
    if (!L || !lua_isuserdata(L, instIdx))
        return;
    instIdx = lua_absindex(L, instIdx);
    const uintptr_t addr = instance_address_from_userdata(L, instIdx);
    if (!addr)
        return;
    const int top = lua_gettop(L);
    lua_getfield(L, instIdx, "ClassName");
    std::string cls;
    if (lua_isstring(L, -1))
    {
        size_t len = 0;
        const char* s = lua_tolstring(L, -1, &len);
        if (s)
            cls.assign(s, len);
    }
    lua_settop(L, top);
    if (cls.empty())
        return;

    const bool event = cls == "RemoteEvent" || cls == "UnreliableRemoteEvent" || cls == "BindableEvent";
    const bool callback = cls == "RemoteFunction" || cls == "BindableFunction";
    if (!event && !callback)
        return;
    const char* signalField = cls == "BindableEvent" ? "Event" : "OnClientEvent";
    const char* method = cls == "BindableEvent"      ? "Event"
                         : cls == "BindableFunction" ? "OnInvoke"
                         : cls == "RemoteFunction"   ? "OnClientInvoke"
                                                     : "OnClientEvent";
    {
        State& st = GetState();
        std::lock_guard<std::mutex> lock(st.mutex);
        if (!st.attached_instances.insert(addr).second)
            return;
    }

    if (event)
    {
        lua_pushvalue(L, instIdx);
        lua_pushstring(L, method);
        lua_pushcclosure(L, spy_event_handler, "RemoteSpyEvent", 2);
        const int handlerIdx = lua_gettop(L);
        lua_getfield(L, instIdx, signalField);
        const int sigIdx = lua_gettop(L);
        if (lua_isuserdata(L, sigIdx))
        {
            lua_getfield(L, sigIdx, "Connect");
            if (lua_isfunction(L, -1))
            {
                lua_pushvalue(L, sigIdx);
                lua_pushvalue(L, handlerIdx);
                if (lua_pcall(L, 2, 1, 0) == LUA_OK)
                {
                    if (lua_isuserdata(L, -1))
                        spy_keep_userdata(L, -1);
                    lua_pop(L, 1);
                }
                else
                    lua_pop(L, 1);
            }
            else
                lua_pop(L, 1);
        }
        lua_settop(L, top);
        return;
    }

    lua_getglobal(L, "getcallbackvalue");
    if (lua_isfunction(L, -1))
    {
        lua_pushvalue(L, instIdx);
        lua_pushstring(L, method);
        if (lua_pcall(L, 2, 1, 0) == LUA_OK)
        {
            if (lua_isfunction(L, -1))
            {
                const int origIdx = lua_gettop(L);
                lua_getglobal(L, "setcallbackvalue");
                if (lua_isfunction(L, -1))
                {
                    lua_pushvalue(L, instIdx);
                    lua_pushstring(L, method);
                    lua_pushvalue(L, origIdx);
                    lua_pushvalue(L, instIdx);
                    lua_pushstring(L, method);
                    lua_pushcclosure(L, spy_callback_handler, "RemoteSpyCallback", 3);
                    if (lua_pcall(L, 3, 0, 0) != LUA_OK)
                        lua_pop(L, 1);
                }
                else
                    lua_pop(L, 1);
            }
        }
        else
            lua_pop(L, 1);
    }
    lua_settop(L, top);
}

void spy_install_watcher(lua_State* L)
{
    if (!L)
        return;
    const int top = lua_gettop(L);
    lua_getglobal(L, "game");
    if (!lua_isuserdata(L, -1))
    {
        lua_settop(L, top);
        return;
    }
    const int gameIdx = lua_gettop(L);

    lua_getfield(L, gameIdx, "QueryDescendants");
    if (lua_isfunction(L, -1))
    {
        lua_pushvalue(L, gameIdx);
        lua_pushstring(L, "RemoteEvent, RemoteFunction, UnreliableRemoteEvent, BindableEvent, BindableFunction");
        if (lua_pcall(L, 2, 1, 0) == LUA_OK)
        {
            if (lua_istable(L, -1))
            {
                const int tblIdx = lua_gettop(L);
                const int n = static_cast<int>(lua_objlen(L, tblIdx));
                for (int i = 1; i <= n && i <= 8192; ++i)
                {
                    lua_rawgeti(L, tblIdx, i);
                    spy_attach_instance(L, -1);
                    lua_pop(L, 1);
                }
            }
            lua_pop(L, 1);
        }
        else
            lua_pop(L, 1);
    }
    else
        lua_pop(L, 1);

    lua_getfield(L, gameIdx, "DescendantAdded");
    if (lua_isuserdata(L, -1))
    {
        const int sigIdx = lua_gettop(L);
        lua_getfield(L, sigIdx, "Connect");
        if (lua_isfunction(L, -1))
        {
            lua_pushvalue(L, sigIdx);
            lua_pushcclosure(L, spy_descendant_added, "RemoteSpyAdded", 0);
            if (lua_pcall(L, 2, 1, 0) == LUA_OK)
            {
                if (lua_isuserdata(L, -1))
                    spy_keep_userdata(L, -1);
                lua_pop(L, 1);
            }
            else
                lua_pop(L, 1);
        }
        else
            lua_pop(L, 1);
    }
    lua_settop(L, top);
}
} // namespace

void RegisterLua(lua_State* L)
{
    if (!L)
        return;
    auto incoming = [](lua_State* LS) -> int
    {
        if (!GetState().enabled)
        {
            lua_pushboolean(LS, 0);
            return 1;
        }
        if (!lua_isuserdata(LS, 1) || !lua_isstring(LS, 2))
            return 0;
        size_t len = 0;
        const char* method = lua_tolstring(LS, 2, &len);
        bool blocked = false;
        bool ignored = false;
        if (lua_isuserdata(LS, 1))
        {
            void* ud = lua_touserdata(LS, 1);
            if (ud && Reflection::can_read(reinterpret_cast<uintptr_t>(ud), sizeof(uintptr_t)))
            {
                const uintptr_t addr = *reinterpret_cast<uintptr_t*>(ud);
                State& st = GetState();
                std::lock_guard<std::mutex> lock(st.mutex);
                auto it = st.remote_by_address.find(addr);
                if (it != st.remote_by_address.end())
                    for (const auto& r : st.remotes)
                        if (r.id == it->second)
                        {
                            blocked = r.blocked;
                            ignored = r.ignored;
                            break;
                        }
            }
        }
        if (ignored)
        {
            lua_pushboolean(LS, 0);
            return 1;
        }
        if (method)
            RecordCall(LS, 1, std::string(method, len), 3, lua_gettop(LS), false, blocked);
        lua_pushboolean(LS, blocked ? 1 : 0);
        return 1;
    };
    lua_pushcclosure(L, incoming, "__orion_remote_spy_incoming", 0);
    lua_setglobal(L, "__orion_remote_spy_incoming");
    auto snapshot = [](lua_State* LS) -> int
    {
        std::vector<RemoteInfo> remotes;
        std::vector<CallInfo> calls;
        Snapshot(remotes, calls);
        lua_newtable(LS);
        lua_newtable(LS);
        for (size_t i = 0; i < remotes.size(); ++i)
        {
            const auto& r = remotes[i];
            lua_newtable(LS);
            lua_pushinteger(LS, static_cast<lua_Integer>(r.id));
            lua_setfield(LS, -2, "Id");
            lua_pushinteger(LS, static_cast<lua_Integer>(r.address));
            lua_setfield(LS, -2, "Address");
            lua_pushstring(LS, r.class_name.c_str());
            lua_setfield(LS, -2, "Class");
            lua_pushstring(LS, r.name.c_str());
            lua_setfield(LS, -2, "Name");
            lua_pushboolean(LS, r.blocked ? 1 : 0);
            lua_setfield(LS, -2, "Blocked");
            lua_pushboolean(LS, r.ignored ? 1 : 0);
            lua_setfield(LS, -2, "Ignored");
            lua_pushinteger(LS, static_cast<lua_Integer>(r.calls));
            lua_setfield(LS, -2, "Calls");
            lua_rawseti(LS, -2, static_cast<lua_Integer>(i + 1));
        }
        lua_setfield(LS, -2, "Remotes");
        lua_newtable(LS);
        for (size_t i = 0; i < calls.size(); ++i)
        {
            const auto& c = calls[i];
            lua_newtable(LS);
            lua_pushinteger(LS, static_cast<lua_Integer>(c.id));
            lua_setfield(LS, -2, "Id");
            lua_pushinteger(LS, static_cast<lua_Integer>(c.remote_id));
            lua_setfield(LS, -2, "RemoteId");
            lua_pushboolean(LS, c.outgoing ? 1 : 0);
            lua_setfield(LS, -2, "Outgoing");
            lua_pushboolean(LS, c.blocked ? 1 : 0);
            lua_setfield(LS, -2, "Blocked");
            lua_pushstring(LS, c.method.c_str());
            lua_setfield(LS, -2, "Method");
            lua_pushstring(LS, c.args.c_str());
            lua_setfield(LS, -2, "Args");
            lua_pushstring(LS, c.origin.c_str());
            lua_setfield(LS, -2, "Origin");
            lua_pushstring(LS, c.remote_class.c_str());
            lua_setfield(LS, -2, "RemoteClass");
            lua_pushstring(LS, c.remote_name.c_str());
            lua_setfield(LS, -2, "RemoteName");
            lua_rawseti(LS, -2, static_cast<lua_Integer>(i + 1));
        }
        lua_setfield(LS, -2, "Calls");
        return 1;
    };
    lua_pushcclosure(L, snapshot, "__orion_remote_spy_snapshot", 0);
    lua_setglobal(L, "__orion_remote_spy_snapshot");
}

static bool EqualsAsciiIgnoreCase(std::string_view a, std::string_view b)
{
    if (a.size() != b.size())
        return false;
    for (size_t i = 0; i < a.size(); ++i)
    {
        unsigned char ca = static_cast<unsigned char>(a[i]);
        unsigned char cb = static_cast<unsigned char>(b[i]);
        if (ca >= 'A' && ca <= 'Z')
            ca = static_cast<unsigned char>(ca + ('a' - 'A'));
        if (cb >= 'A' && cb <= 'Z')
            cb = static_cast<unsigned char>(cb + ('a' - 'A'));
        if (ca != cb)
            return false;
    }
    return true;
}

bool HandleOutgoingCall(lua_State* L, int targetIdx, std::string_view method, int argStart, int argEnd)
{
    if (!L || !lua_isuserdata(L, targetIdx) || !GetState().enabled)
        return false;
    if (!EqualsAsciiIgnoreCase(method, "fireserver") && !EqualsAsciiIgnoreCase(method, "invokeserver") &&
        !EqualsAsciiIgnoreCase(method, "fire") && !EqualsAsciiIgnoreCase(method, "invoke"))
        return false;
    std::string class_name;
    if (!Reflection::get_object_class_name(L, targetIdx, class_name))
        return false;
    if (!EqualsAsciiIgnoreCase(class_name, "remoteevent") &&
        !EqualsAsciiIgnoreCase(class_name, "unreliableremoteevent") &&
        !EqualsAsciiIgnoreCase(class_name, "remotefunction") && !EqualsAsciiIgnoreCase(class_name, "bindableevent") &&
        !EqualsAsciiIgnoreCase(class_name, "bindablefunction"))
        return false;
    uintptr_t address = 0;
    if (lua_isuserdata(L, targetIdx))
    {
        void* ud = lua_touserdata(L, targetIdx);
        if (ud && Reflection::can_read(reinterpret_cast<uintptr_t>(ud), sizeof(uintptr_t)))
            address = *reinterpret_cast<uintptr_t*>(ud);
    }
    if (!address)
        return false;
    bool ignored = false;
    bool blocked = false;
    {
        State& st = GetState();
        std::lock_guard<std::mutex> lock(st.mutex);
        auto it = st.remote_by_address.find(address);
        if (it != st.remote_by_address.end())
        {
            for (auto& r : st.remotes)
                if (r.id == it->second)
                {
                    ignored = r.ignored;
                    blocked = r.blocked;
                    break;
                }
        }
    }
    if (ignored)
        return false;
    if (blocked)
    {
        RecordCall(L, targetIdx, std::string(method), argStart, argEnd, true, true);
        return true;
    }
    RecordCall(L, targetIdx, std::string(method), argStart, argEnd, true, false);
    return false;
}

void Tick(lua_State* L)
{
    if (!L)
        return;
    State& st = GetState();
    if (!st.enabled)
        return;
    if (!st.watcher_installed || st.watcher_lua != L)
    {
        if (st.watcher_lua != nullptr && st.watcher_lua != L)
        {
            std::lock_guard<std::mutex> lock(st.mutex);
            // The handlers belonged to the previous state, which is gone; the
            // fresh state gets its own empty table and its own attach set, so
            // no live handler on this state ever loses its anchor.
            st.attached_instances.clear();
            spy_conn_rebind(L);
        }
        st.watcher_installed = true;
        st.watcher_lua = L;
        spy_install_watcher(L);
    }
    std::string pending;
    {
        std::lock_guard<std::mutex> lock(st.mutex);
        pending.swap(st.pending_execute);
    }
    if (!pending.empty())
    {
        const std::string pending_bytecode = Execution::CompileScript(pending);
        if (!pending_bytecode.empty())
        {
            if (luau_load(L, "=RemoteSpyExecute", pending_bytecode.data(), pending_bytecode.size(), 0) == LUA_OK)
            {
                if (lua_pcall(L, 0, 0, 0) != LUA_OK)
                    lua_pop(L, 1);
            }
            else
                lua_pop(L, 1);
        }
    }
}

void Snapshot(std::vector<RemoteInfo>& remotes, std::vector<CallInfo>& calls)
{
    State& st = GetState();
    std::lock_guard<std::mutex> lock(st.mutex);
    remotes = st.remotes;
    calls.assign(st.calls.begin(), st.calls.end());
}

void Clear()
{
    State& st = GetState();
    std::lock_guard<std::mutex> lock(st.mutex);
    st.remotes.clear();
    st.remote_by_address.clear();
    st.calls.clear();
}

void SetRemoteBlocked(uint64_t id, bool blocked)
{
    State& st = GetState();
    std::lock_guard<std::mutex> lock(st.mutex);
    for (auto& r : st.remotes)
        if (r.id == id)
            r.blocked = blocked;
}

void SetRemoteIgnored(uint64_t id, bool ignored)
{
    State& st = GetState();
    std::lock_guard<std::mutex> lock(st.mutex);
    for (auto& r : st.remotes)
        if (r.id == id)
            r.ignored = ignored;
}

void SetPaused(bool paused)
{
    State& st = GetState();
    std::lock_guard<std::mutex> lock(st.mutex);
    st.paused.store(paused, std::memory_order_release);
}

bool IsPaused()
{
    State& st = GetState();
    std::lock_guard<std::mutex> lock(st.mutex);
    return st.paused.load(std::memory_order_acquire);
}

void SetEnabled(bool enabled)
{
    State& st = GetState();
    std::lock_guard<std::mutex> lock(st.mutex);
    st.enabled = enabled;
    if (!enabled)
    {
        // Clear any captured data so a later enable starts clean.
        st.remotes.clear();
        st.remote_by_address.clear();
        st.calls.clear();
    }
}

bool IsEnabled()
{
    State& st = GetState();
    std::lock_guard<std::mutex> lock(st.mutex);
    return st.enabled;
}

std::string FormatCallForCopy(const CallInfo& call)
{
    std::string out = call.method;
    out += "(";
    out += call.args;
    out += ")";
    if (!call.origin.empty())
    {
        out += " -- ";
        out += call.origin;
    }
    return out;
}
static std::string PathPartEscape(const std::string& part)
{
    std::string out;
    for (char c : part)
    {
        if (c == 34 || c == 92)
            out.push_back(static_cast<char>(92));
        out.push_back(c);
    }
    return out;
}

static std::string LuaPathExpr(const std::string& path)
{
    if (path.empty())
        return "game";
    std::string out;
    size_t start = 0;
    while (start <= path.size())
    {
        const size_t dot = path.find('.', start);
        const std::string part = path.substr(start, dot == std::string::npos ? std::string::npos : dot - start);
        if (!part.empty())
        {
            bool ident = std::isalpha(static_cast<unsigned char>(part[0])) || part[0] == '_';
            for (char c : part)
                if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_'))
                    ident = false;
            if (ident)
                out += (out.empty() ? "" : ".") + part;
            else
                out += (out.empty() ? "" : ".") + ("[\"" + PathPartEscape(part) + "\"]");
        }
        if (dot == std::string::npos)
            break;
        start = dot + 1;
    }
    return out.empty() ? "game" : out;
}

std::string GenerateCode(const CallInfo& call)
{
    std::string remote = LuaPathExpr(call.remote_path);
    if (remote == "game" && !call.remote_name.empty())
        remote = "game:FindFirstChild(\"" + PathPartEscape(call.remote_name) + "\", true)";
    std::string out;
    if (!call.outgoing)
    {
        out = "-- Incoming " + call.remote_class + " " + call.method + "\n";
        out += "local remote = " + remote + "\n";
        if (call.method == "OnClientInvoke")
            out += "remote.OnClientInvoke = function(" + call.args + ")\n    -- return ...\nend";
        else if (call.method == "OnInvoke")
            out += "remote.OnInvoke = function(" + call.args + ")\n    -- return ...\nend";
        else
            out += "remote." + call.method + ":Connect(function(" + call.args + ")\n    -- incoming\nend)";
        return out;
    }
    out = "local remote = " + remote + "\n";
    if (call.method == "InvokeServer")
        out += "local result = remote:InvokeServer(" + call.args + ")";
    else if (call.method == "Invoke")
        out += "local result = remote:Invoke(" + call.args + ")";
    else if (call.method == "Fire" || call.method == "fire")
        out += "remote:Fire(" + call.args + ")";
    else
        out += "remote:FireServer(" + call.args + ")";
    return out;
}

static std::string HtmlEscape(const std::string& s)
{
    std::string out;
    for (char c : s)
    {
        if (c == '&')
            out += "&amp;";
        else if (c == '<')
            out += "&lt;";
        else if (c == '>')
            out += "&gt;";
        else if (c == '"')
            out += "&quot;";
        else
            out.push_back(c);
    }
    return out;
}

std::string BuildHtml()
{
    std::vector<RemoteInfo> remotes;
    std::vector<CallInfo> calls;
    Snapshot(remotes, calls);
    std::string out =
        "<!doctype html><html><head><meta charset=\"utf-8\"><title>Orion Remote Spy</title>"
        "<style>body{background:#0b0b0d;color:#e6e6e6;font:13px Consolas,monospace;padding:16px}"
        "table{border-collapse:collapse;width:100%}td,th{border:1px solid #333;padding:4px 8px;text-align:left}"
        "th{background:#17171b}tr:nth-child(even){background:#111115}</style></head><body>"
        "<h2>Orion Remote Spy</h2><table><tr><th>Dir</th><th>Remote</th><th>Class</th><th>Method</th>"
        "<th>Arguments</th><th>Origin</th><th>Blocked</th></tr>";
    for (const auto& c : calls)
    {
        out += "<tr><td>" + std::string(c.outgoing ? "OUT" : "IN") + "</td><td>" + HtmlEscape(c.remote_name) +
               "</td><td>" + HtmlEscape(c.remote_class) + "</td><td>" + HtmlEscape(c.method) + "</td><td>" +
               HtmlEscape(c.args) + "</td><td>" + HtmlEscape(c.origin) + "</td><td>" +
               std::string(c.blocked ? "yes" : "") + "</td></tr>";
    }
    out += "</table></body></html>";
    return out;
}

void RequestExecute(const std::string& code)
{
    State& st = GetState();
    std::lock_guard<std::mutex> lock(st.mutex);
    st.pending_execute = code;
}

} // namespace RemoteSpy
