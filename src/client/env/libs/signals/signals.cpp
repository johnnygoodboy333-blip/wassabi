#include "client/env/libs/signals/signals.hpp"

#include "client/env/env.hpp"
#include "client/env/libs/closures/closures.hpp"
#include "core/diagnostics/log.hpp"
#include "core/globals.hpp"
#include "core/roblox/offsets/update.hpp"
#include "utils/utils.hpp"

#include <lapi.h>
#include <ldo.h>
#include <lgc.h>
#include <lobject.h>

#include <mutex>
#include <unordered_set>

namespace
{
struct RegionCacheEntry
{
    uintptr_t start = 0;
    uintptr_t end = 0;
    bool valid = false;
};

static bool IsReadableRangeCached(uintptr_t start, size_t size)
{
    if (start < 0x10000 || start >= 0x00007FFFFFFFFFFFULL || start + size < start)
        return false;

    static thread_local RegionCacheEntry cache[256]{};
    static thread_local uint64_t cacheTick = 0;
    static thread_local uint32_t checkCounter = 0;

    if ((++checkCounter & 1023u) == 0)
    {
        const uint64_t now = GetTickCount64();
        if (now - cacheTick > 1000)
        {
            memset(cache, 0, sizeof(cache));
            cacheTick = now;
        }
    }

    const uintptr_t reqEnd = start + size;
    RegionCacheEntry& entry = cache[(start >> 16) & 255u];
    if (start >= entry.start && reqEnd <= entry.end)
        return entry.valid;

    MEMORY_BASIC_INFORMATION info{};
    if (VirtualQuery(reinterpret_cast<const void*>(start), &info, sizeof(info)) != sizeof(info))
        return false;
    const uintptr_t regStart = reinterpret_cast<uintptr_t>(info.BaseAddress);
    const uintptr_t regEnd = regStart + info.RegionSize;
    const bool ok = info.State == MEM_COMMIT && !(info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) && reqEnd <= regEnd;
    entry = {regStart, regEnd, ok};
    return ok;
}
} // namespace

template <typename T> __forceinline static bool IsPtrValid(T value)
{
    return IsReadableRangeCached(reinterpret_cast<uintptr_t>(reinterpret_cast<const void*>(value)), sizeof(T));
}

inline bool signal_safe_read(const void* address, void* output, size_t size)
{
    if (!address || !output || !size)
        return false;
    if (!IsReadableRangeCached(reinterpret_cast<uintptr_t>(address), size))
        return false;
    __try
    {
        memcpy(output, address, size);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

inline bool signal_safe_write(void* address, const void* value, size_t size)
{
    MEMORY_BASIC_INFORMATION info{};
    if (!address || !value || !VirtualQuery(address, &info, sizeof(info)) || info.State != MEM_COMMIT ||
        (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
        return false;
    __try
    {
        memcpy(address, value, size);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

namespace ConnOffsets
{
namespace Connection = Offsets::signal_offsets::connection;
namespace SlotWrapper = Offsets::signal_offsets::slot_wrapper;

constexpr uintptr_t weak_object_ref_legacy = 0x48;
} // namespace ConnOffsets

static lua_State* get_connection_thread(std::uintptr_t weak_obj);

static std::uintptr_t read_weak_object_field(std::uintptr_t slot_wrapper)
{
    if (!slot_wrapper || !IsPtrValid(slot_wrapper))
        return 0;

    std::uintptr_t fallback = 0;
    std::uintptr_t refFallback = 0;
    for (const uintptr_t candidate :
         {ConnOffsets::SlotWrapper::weak_object_ref, ConnOffsets::SlotWrapper::weak_object_ref_fallback,
          ConnOffsets::SlotWrapper::weak_object_ref_legacy, ConnOffsets::weak_object_ref_legacy, uintptr_t{0x60},
          uintptr_t{0x28}, uintptr_t{0x38}, uintptr_t{0x80}, uintptr_t{0x88}})
    {
        std::uintptr_t ptr = 0;
        if (signal_safe_read(reinterpret_cast<void*>(slot_wrapper + candidate), &ptr, sizeof(ptr)))
        {
            if (ptr && IsPtrValid(ptr))
            {
                if (get_connection_thread(ptr) != nullptr)
                    return ptr;
                if (!refFallback)
                {
                    std::int32_t fnCand = 0;
                    std::int32_t thCand = 0;
                    if (signal_safe_read(reinterpret_cast<void*>(ptr + ConnOffsets::SlotWrapper::function_id_fallback),
                                         &fnCand, sizeof(fnCand)) &&
                        signal_safe_read(reinterpret_cast<void*>(ptr + ConnOffsets::SlotWrapper::function_id), &thCand,
                                         sizeof(thCand)) &&
                        ((fnCand > 0 && fnCand < 0x1000000) || (thCand > 0 && thCand < 0x1000000)))
                    {
                        refFallback = ptr;
                    }
                }
                if (!fallback)
                    fallback = ptr;
            }
        }
    }

    return refFallback ? refFallback : fallback;
}

struct connection_struct
{
    std::uintptr_t connection;
    std::uintptr_t oldEnabled;
    bool IsValid;
    bool ForeignState;
    std::uintptr_t weakIdentity;
    std::uintptr_t waitIdentity;
    uint64_t generation;
    std::uintptr_t owningInstance; // BindableEvent owner, for native foreign-state dispatch
    std::uintptr_t headSlotAddr;
};

static bool connection_proxy_live(connection_struct* con);
static bool connection_has_disconnect_marker(std::uintptr_t connection);
static bool lua_thread_looks_alive(lua_State* thread);
static std::uintptr_t get_weak_object_ptr(std::uintptr_t signalPtr);
static lua_State* get_wait_thread(std::uintptr_t signalPtr);

struct CachedConnectionTable
{
    int ref;
    uint64_t generation;
};

struct ConnectionCacheKey
{
    global_State* global;
    std::uintptr_t node;
    bool operator==(const ConnectionCacheKey& o) const
    {
        return global == o.global && node == o.node;
    }
};

struct ConnectionCacheKeyHasher
{
    size_t operator()(const ConnectionCacheKey& k) const noexcept
    {
        return std::hash<const void*>{}(k.global) ^ (std::hash<std::uintptr_t>{}(k.node) * 0x9E3779B97F4A7C15ULL);
    }
};

namespace Signals
{
std::unordered_map<uintptr_t, std::vector<TrackedConnection>> TrackedConnectionsBySignal;
std::unordered_map<uintptr_t, TrackedConnection> TrackedConnectionsByConn;
std::mutex RenderStepMutex;
std::vector<RenderStepBinding> RenderStepBindings;
std::vector<RenderStepBinding2> RenderStepBindings2;
} // namespace Signals

inline std::unordered_map<ConnectionCacheKey, CachedConnectionTable, ConnectionCacheKeyHasher> g_connection_cache;
inline std::mutex g_connection_cache_mutex;
inline std::recursive_mutex g_signalMutex;
inline std::unordered_set<std::uintptr_t> g_fired_connections;

// :Disconnect() disabled the connection but left it in the engine's slot list,
// so getconnections kept returning it. Remember the pointer (scoped to the
// current state generation) and skip it everywhere connections are listed.
struct DisabledSlotState
{
    std::uintptr_t weakObj;
    lua_State* thread;
    std::int32_t origFuncId;
    std::int32_t noopFuncId;
    std::uintptr_t funcOff;
    bool hadNativeThread;
};

inline std::unordered_map<std::uintptr_t, DisabledSlotState> g_disabled_slot_funcs;
inline uint64_t g_disconnected_generation = 0;

// Fallback disconnect tracking for connections without a writable Lua function
// slot (notably Signal:Wait connections). Entry is validated against the
// connection's weak object / wait thread so a recycled node is not hidden.
struct ExtraDisconnectedState
{
    std::uintptr_t weakObj;
    lua_State* waitThread;
};
inline std::unordered_map<std::uintptr_t, ExtraDisconnectedState> g_extra_disconnected;

static lua_State* get_wait_thread(std::uintptr_t signalPtr);

static std::uintptr_t get_weak_object_via_chain(std::uintptr_t signalPtr)
{
    std::uintptr_t val0 = 0;
    if (!signal_safe_read(reinterpret_cast<void*>(signalPtr + 0x68), &val0, sizeof(val0)))
        return 0;
    if (!val0 || !IsPtrValid(val0))
        return 0;

    std::uintptr_t val1 = 0;
    if (!signal_safe_read(reinterpret_cast<void*>(val0 + 8), &val1, sizeof(val1)))
        return 0;
    if (!val1 || !IsPtrValid(val1))
        return 0;

    return read_weak_object_field(val1);
}

static std::uintptr_t get_weak_object_ptr(std::uintptr_t signalPtr)
{
    std::uintptr_t fallback = 0;
    std::uintptr_t slot_wrapper = 0;
    if (signal_safe_read(reinterpret_cast<void*>(signalPtr + ConnOffsets::Connection::slot_wrapper), &slot_wrapper,
                         sizeof(slot_wrapper)) &&
        slot_wrapper && IsPtrValid(slot_wrapper))
    {
        if (const auto direct = read_weak_object_field(slot_wrapper))
        {
            if (get_connection_thread(direct) != nullptr)
                return direct;
            fallback = direct;
        }
    }

    if (const auto chained = get_weak_object_via_chain(signalPtr))
    {
        if (get_connection_thread(chained) != nullptr)
            return chained;
        if (!fallback)
            fallback = chained;
    }

    for (uintptr_t off = 0x08; off <= 0x80; off += 0x08)
    {
        std::uintptr_t ptr = 0;
        if (!signal_safe_read(reinterpret_cast<void*>(signalPtr + off), &ptr, sizeof(ptr)) || !ptr || !IsPtrValid(ptr))
            continue;
        if (get_connection_thread(ptr) != nullptr)
            return ptr;
        if (const auto w = read_weak_object_field(ptr))
        {
            if (get_connection_thread(w) != nullptr)
                return w;
            if (!fallback)
                fallback = w;
        }
        std::uintptr_t inner = 0;
        if (signal_safe_read(reinterpret_cast<void*>(ptr + 0x08), &inner, sizeof(inner)) && inner && IsPtrValid(inner))
        {
            if (const auto w2 = read_weak_object_field(inner))
            {
                if (get_connection_thread(w2) != nullptr)
                    return w2;
                if (!fallback)
                    fallback = w2;
            }
        }
    }

    return fallback;
}

static lua_State* get_connection_thread(std::uintptr_t weak_obj)
{
    for (const uintptr_t off : {ConnOffsets::SlotWrapper::thread, uintptr_t{0x20}, uintptr_t{0x30}, uintptr_t{0x38}})
    {
        lua_State* thread = nullptr;
        if (!signal_safe_read(reinterpret_cast<void*>(weak_obj + off), &thread, sizeof(thread)))
            continue;
        if (!thread || !IsPtrValid(reinterpret_cast<uintptr_t>(thread)))
            continue;

        uint8_t tt = 0;
        global_State* g = nullptr;
        if (signal_safe_read(&thread->tt, &tt, sizeof(tt)) && tt == LUA_TTHREAD &&
            signal_safe_read(&thread->global, &g, sizeof(g)) && g && IsPtrValid(reinterpret_cast<uintptr_t>(g)))
            return thread;
    }

    return nullptr;
}

static int conn_marked_disconnected_stub(lua_State* L)
{
    // Only used as an identity marker in slots we disconnected; the distinct
    // body stops the linker from folding it with conn_noop.
    if (L)
        luaL_error(L, ("connection is disconnected"));
    return 0;
}

static bool lua_thread_looks_alive(lua_State* thread)
{
    if (!thread || !IsPtrValid(thread))
        return false;
    uint8_t tt = 0;
    if (!signal_safe_read(&thread->tt, &tt, sizeof(tt)) || tt != LUA_TTHREAD)
        return false;
    global_State* g = nullptr;
    if (!signal_safe_read(&thread->global, &g, sizeof(g)) || !g || !IsPtrValid(g))
        return false;
    return true;
}

static bool connection_has_disconnect_marker(std::uintptr_t connection)
{
    if (!connection || !IsPtrValid(connection))
        return false;
    const std::uintptr_t weakObj = get_weak_object_ptr(connection);
    if (!weakObj)
        return false;
    lua_State* thread = get_connection_thread(weakObj);
    if (!thread || !lua_thread_looks_alive(thread))
        return false;
    for (const uintptr_t funcOff :
         {ConnOffsets::SlotWrapper::function_id, ConnOffsets::SlotWrapper::function_id_fallback, uintptr_t{0x28},
          uintptr_t{0x38}, uintptr_t{0x3C}, uintptr_t{0x40}})
    {
        std::int32_t function_id = 0;
        if (!signal_safe_read(reinterpret_cast<void*>(weakObj + funcOff), &function_id, sizeof(function_id)) ||
            function_id <= 0)
            continue;
        bool marked = false;
        lua_getref(thread, function_id);
        if (lua_isfunction(thread, -1))
        {
            Closure* cl = clvalue(luaA_toobject(thread, -1));
            marked = cl && cl->isC && cl->c.f == conn_marked_disconnected_stub;
        }
        lua_pop(thread, 1);
        if (marked)
            return true;
    }
    return false;
}

static void mark_connection_disconnected(std::uintptr_t connection, std::uintptr_t targetOff = 0)
{
    if (!connection || !IsPtrValid(connection))
        return;
    const std::uintptr_t weakObj = get_weak_object_ptr(connection);
    if (!weakObj)
        return;
    lua_State* thread = get_connection_thread(weakObj);
    if (!thread || !lua_thread_looks_alive(thread))
        return;
    if (!targetOff)
    {
        for (const uintptr_t funcOff :
             {ConnOffsets::SlotWrapper::function_id, ConnOffsets::SlotWrapper::function_id_fallback, uintptr_t{0x28},
              uintptr_t{0x38}, uintptr_t{0x3C}, uintptr_t{0x40}})
        {
            std::int32_t cand = 0;
            if (signal_safe_read(reinterpret_cast<void*>(weakObj + funcOff), &cand, sizeof(cand)) && cand > 0)
            {
                lua_getref(thread, cand);
                const bool isFn = lua_isfunction(thread, -1);
                lua_pop(thread, 1);
                if (isFn)
                {
                    targetOff = funcOff;
                    break;
                }
            }
        }
        if (!targetOff)
            targetOff = ConnOffsets::SlotWrapper::function_id;
    }
    lua_pushcfunction(thread, conn_marked_disconnected_stub, ("Connection.Disconnected"));
    const int marker_ref = lua_ref(thread, -1);
    lua_pop(thread, 1);
    if (marker_ref > 0)
    {
        signal_safe_write(reinterpret_cast<void*>(weakObj + targetOff), &marker_ref, sizeof(marker_ref));
    }
}

static void refresh_connection_generation()
{
    std::lock_guard<std::recursive_mutex> lk(g_signalMutex);
    const uint64_t generation = Shared::StateGeneration.load();
    if (generation != g_disconnected_generation)
    {
        g_disconnected_generation = generation;
        g_disabled_slot_funcs.clear();
        g_extra_disconnected.clear();
    }
}

static bool connection_is_disconnected(std::uintptr_t connection)
{
    std::lock_guard<std::recursive_mutex> lk(g_signalMutex);
    refresh_connection_generation();
    if (connection_has_disconnect_marker(connection))
        return true;
    if (!connection)
        return false;
    auto it = g_extra_disconnected.find(connection);
    if (it == g_extra_disconnected.end())
        return false;
    const ExtraDisconnectedState state = it->second;
    const bool live = (state.weakObj && get_weak_object_ptr(connection) == state.weakObj) ||
                      (state.waitThread && get_wait_thread(connection) == state.waitThread);
    if (!live)
        g_extra_disconnected.erase(it);
    return live;
}

static bool disabled_state_is_live(std::uintptr_t connection, const DisabledSlotState& state)
{
    if (!connection || !IsPtrValid(connection) || !state.weakObj || !IsPtrValid(state.weakObj))
        return false;
    if (get_weak_object_ptr(connection) != state.weakObj)
        return false;
    lua_State* curThread = get_connection_thread(state.weakObj);
    if (state.hadNativeThread ? (curThread != state.thread) : (curThread != nullptr))
        return false;
    std::int32_t function_id = 0;
    const std::uintptr_t off = state.funcOff ? state.funcOff : ConnOffsets::SlotWrapper::function_id;
    signal_safe_read(reinterpret_cast<void*>(state.weakObj + off), &function_id, sizeof(function_id));
    return function_id == state.noopFuncId;
}

static bool find_live_disabled_state(std::uintptr_t connection, DisabledSlotState* out)
{
    std::lock_guard<std::recursive_mutex> lk(g_signalMutex);
    auto it = g_disabled_slot_funcs.find(connection);
    if (it == g_disabled_slot_funcs.end())
        return false;
    if (disabled_state_is_live(connection, it->second))
    {
        if (out)
            *out = it->second;
        return true;
    }
    const DisabledSlotState stale = it->second;
    g_disabled_slot_funcs.erase(it);
    if (stale.noopFuncId > 0 && lua_thread_looks_alive(stale.thread))
        lua_unref(stale.thread, stale.noopFuncId);
    return false;
}

inline std::unordered_map<std::uintptr_t, std::pair<uint64_t, int>> g_node_fn_cache;
inline std::unordered_map<std::uintptr_t, int> g_slot_function_ref_cache;
inline std::unordered_set<std::uintptr_t> g_slot_sweep_failed;

static bool is_known_function_slot(std::uintptr_t connection)
{
    if (!connection || !IsPtrValid(connection))
        return false;
    uintptr_t vftConn = 0;
    if (signal_safe_read(reinterpret_cast<void*>(connection), &vftConn, sizeof(vftConn)) &&
        (vftConn == ClientOffsets::Signal::FunctionSlotVftable ||
         vftConn == ClientOffsets::Signal::FunctionSlotAlternateVftable))
        return true;

    uintptr_t slotWrapper = 0;
    if (signal_safe_read(reinterpret_cast<void*>(connection + ConnOffsets::Connection::slot_wrapper), &slotWrapper,
                         sizeof(slotWrapper)) &&
        slotWrapper && IsPtrValid(slotWrapper))
    {
        uintptr_t vftWrap = 0;
        if (signal_safe_read(reinterpret_cast<void*>(slotWrapper), &vftWrap, sizeof(vftWrap)) &&
            (vftWrap == ClientOffsets::Signal::FunctionSlotVftable ||
             vftWrap == ClientOffsets::Signal::FunctionSlotAlternateVftable))
            return true;
    }
    return false;
}

static bool is_known_wait_slot(std::uintptr_t connection)
{
    if (!connection || !IsPtrValid(connection))
        return false;
    uintptr_t vftConn = 0;
    if (signal_safe_read(reinterpret_cast<void*>(connection), &vftConn, sizeof(vftConn)) &&
        vftConn == ClientOffsets::Signal::WaitSlotVftable)
        return true;

    uintptr_t slotWrapper = 0;
    if (signal_safe_read(reinterpret_cast<void*>(connection + ConnOffsets::Connection::slot_wrapper), &slotWrapper,
                         sizeof(slotWrapper)) &&
        slotWrapper && IsPtrValid(slotWrapper))
    {
        uintptr_t vftWrap = 0;
        if (signal_safe_read(reinterpret_cast<void*>(slotWrapper), &vftWrap, sizeof(vftWrap)) &&
            vftWrap == ClientOffsets::Signal::WaitSlotVftable)
            return true;
    }
    return false;
}

static bool looks_like_dead_thread_lua_slot(std::uintptr_t connection, std::uintptr_t weak_obj,
                                            lua_State* fallbackState)
{
    if (!weak_obj || !IsPtrValid(weak_obj) || !fallbackState || !lua_thread_looks_alive(fallbackState))
        return false;
    if (connection && is_known_wait_slot(connection))
        return false;
    if (connection && is_known_function_slot(connection))
        return true;

    std::uintptr_t threadField = 0;
    if (!signal_safe_read(reinterpret_cast<void*>(weak_obj + ConnOffsets::SlotWrapper::thread), &threadField,
                          sizeof(threadField)))
        return false;
    if (threadField != 0 && threadField < 0x10000)
        return false;

    std::int32_t thRef = 0;
    std::int32_t fnRef = 0;
    if (!signal_safe_read(reinterpret_cast<void*>(weak_obj + ConnOffsets::SlotWrapper::function_id), &thRef,
                          sizeof(thRef)) ||
        !signal_safe_read(reinterpret_cast<void*>(weak_obj + ConnOffsets::SlotWrapper::function_id_fallback), &fnRef,
                          sizeof(fnRef)))
        return false;
    if (thRef < 0 || thRef >= 0x1000000 || fnRef < 0 || fnRef >= 0x1000000 || (thRef == 0 && fnRef == 0))
        return false;

    if (fnRef > 0)
    {
        lua_getref(fallbackState, fnRef);
        const int fnType = lua_type(fallbackState, -1);
        lua_pop(fallbackState, 1);
        if (fnType == LUA_TFUNCTION)
        {
            if (thRef == 0)
                return true;
            lua_getref(fallbackState, thRef);
            const int thType = lua_type(fallbackState, -1);
            lua_pop(fallbackState, 1);
            return thType == LUA_TNIL || thType == LUA_TTHREAD;
        }
    }
    return false;
}

static Closure* get_connection_function(std::uintptr_t weak_obj, lua_State* fallbackState = nullptr,
                                        std::uintptr_t connectionPtr = 0)
{
    std::lock_guard<std::recursive_mutex> lk(g_signalMutex);
    lua_State* nativeThread = get_connection_thread(weak_obj);
    const bool nativeAlive = nativeThread && lua_thread_looks_alive(nativeThread);
    lua_State* refState = nativeAlive ? nativeThread : nullptr;
    if (!refState)
    {
        if (!fallbackState || !lua_thread_looks_alive(fallbackState))
            return nullptr;
        if (!looks_like_dead_thread_lua_slot(connectionPtr, weak_obj, fallbackState))
            return nullptr;
        refState = fallbackState;
    }

    auto try_get_closure = [&](int ref) -> Closure*
    {
        if (ref <= 0 || ref >= 0x1000000)
            return nullptr;
        lua_getref(refState, ref);
        if (lua_isfunction(refState, -1))
        {
            auto cl = clvalue(luaA_toobject(refState, -1));
            lua_pop(refState, 1);
            return cl;
        }
        lua_pop(refState, 1);
        return nullptr;
    };

    std::int32_t function_id = 0;
    for (const auto& kv : g_disabled_slot_funcs)
    {
        if (kv.second.weakObj == weak_obj && kv.second.origFuncId > 0)
        {
            if (disabled_state_is_live(kv.first, kv.second))
            {
                function_id = kv.second.origFuncId;
                break;
            }
        }
    }
    if (function_id > 0)
    {
        if (auto cl = try_get_closure(function_id))
            return cl;
    }
    if (function_id <= 0)
    {
        for (const uintptr_t off :
             {ConnOffsets::SlotWrapper::function_id_fallback, ConnOffsets::SlotWrapper::function_id, uintptr_t{0x28},
              uintptr_t{0x38}, uintptr_t{0x3C}, uintptr_t{0x40}})
        {
            std::int32_t cand = 0;
            if (signal_safe_read(reinterpret_cast<void*>(weak_obj + off), &cand, sizeof(cand)) && cand > 0 &&
                cand < 0x1000000)
            {
                if (auto cl = try_get_closure(cand))
                    return cl;
            }
        }
    }

    return nullptr;
}

static connection_struct* get_con_from_table(lua_State* L, int idx)
{
    lua_rawgetfield(L, idx, ("Object"));
    if (!lua_islightuserdata(L, -1))
    {
        lua_pop(L, 1);
        return nullptr;
    }
    auto* con = reinterpret_cast<connection_struct*>(lua_tolightuserdata(L, -1));
    lua_pop(L, 1);
    return con;
}

static bool connection_once_state(uintptr_t connection, bool retire);

static bool con_enabled(connection_struct* con)
{
    if (!connection_proxy_live(con))
    {
        LOGF("Signals", "con_enabled false: proxy_live conn=0x%llx",
             con ? static_cast<unsigned long long>(con->connection) : 0ULL);
        return false;
    }
    if (connection_is_disconnected(con->connection))
    {
        LOGF("Signals", "con_enabled false: disconnected conn=0x%llx",
             static_cast<unsigned long long>(con->connection));
        return false;
    }
    if (connection_once_state(con->connection, false))
    {
        LOGF("Signals", "con_enabled false: once conn=0x%llx", static_cast<unsigned long long>(con->connection));
        return false;
    }
    if (find_live_disabled_state(con->connection, nullptr))
    {
        LOGF("Signals", "con_enabled false: disabled_slot conn=0x%llx",
             static_cast<unsigned long long>(con->connection));
        return false;
    }
    std::uintptr_t val = 0;
    signal_safe_read(reinterpret_cast<void*>(con->connection + ConnOffsets::Connection::enabled), &val, sizeof(val));
    if (val == 0)
    {
        LOGF("Signals", "con_enabled false: enabled=0 conn=0x%llx", static_cast<unsigned long long>(con->connection));
    }
    return val > 0;
}

static void set_enabled(connection_struct* con, uintptr_t value)
{
    if (!connection_proxy_live(con))
        return;
    signal_safe_write(reinterpret_cast<void*>(con->connection + ConnOffsets::Connection::enabled), &value,
                      sizeof(value));
}

static int conn_noop(lua_State* L)
{
    return 0;
}

static bool connection_once_state(uintptr_t connection, bool retire = false)
{
    uintptr_t slot = 0;
    uint8_t once = 0, fired = 0;
    if (!signal_safe_read(reinterpret_cast<void*>(connection + ConnOffsets::Connection::slot_wrapper), &slot,
                          sizeof(slot)) ||
        !slot ||
        !signal_safe_read(reinterpret_cast<void*>(slot + ClientOffsets::Signal::SignalSlot::isOnce), &once,
                          sizeof(once)) ||
        once != 1)
        return false;
    if (retire)
    {
        fired = 1;
        signal_safe_write(reinterpret_cast<void*>(slot + ClientOffsets::Signal::SignalSlot::onceFired), &fired,
                          sizeof(fired));
    }
    else
    {
        signal_safe_read(reinterpret_cast<void*>(slot + ClientOffsets::Signal::SignalSlot::onceFired), &fired,
                         sizeof(fired));
    }
    return fired == 1;
}

static void spawn_signal_callback(lua_State* L, int callbackIndex, int argumentStart, int argumentCount)
{
    callbackIndex = lua_absindex(L, callbackIndex);
    lua_getglobal(L, "task");
    lua_getfield(L, -1, "spawn");
    lua_remove(L, -2);
    lua_pushvalue(L, callbackIndex);
    for (int i = 0; i < argumentCount; ++i)
        lua_pushvalue(L, argumentStart + i);
    // Roblox resumes its encoded bytecode and owns the callback's yields.
    lua_call(L, argumentCount + 1, 0);
}

static lua_State* get_wait_thread(std::uintptr_t signalPtr);

namespace Signals
{
static bool is_foreign_state(lua_State* source, lua_State* target);
static bool read_instance_class_name(uintptr_t instance, char* out, size_t outSize);
} // namespace Signals

static uintptr_t owning_bindable_from_signal_object(uintptr_t signalObject)
{
    if (!signalObject || !IsPtrValid(signalObject))
        return 0;
    uintptr_t owner = 0;
    if (!signal_safe_read(reinterpret_cast<void*>(signalObject + ClientOffsets::RemoteEvent::OwningInstance), &owner,
                          sizeof(owner)) ||
        !owner || !IsPtrValid(owner))
        return 0;
    char className[128]{};
    if (!Signals::read_instance_class_name(owner, className, sizeof(className)) ||
        strcmp(className, "BindableEvent") != 0)
        return 0;
    return owner;
}

static uintptr_t get_owning_bindable_instance(lua_State* L, int signalIndex)
{
    if (!L || !lua_isuserdata(L, signalIndex))
        return 0;
    void* ud = lua_touserdata(L, signalIndex);
    const size_t len = lua_objlen(L, signalIndex);
    if (!ud || len < sizeof(uintptr_t))
        return 0;

    uintptr_t signalObject = 0;
    if (signal_safe_read(ud, &signalObject, sizeof(signalObject)))
    {
        if (const uintptr_t owner = owning_bindable_from_signal_object(signalObject))
            return owner;
    }
    if (len >= 24 && signal_safe_read(reinterpret_cast<char*>(ud) + 16, &signalObject, sizeof(signalObject)))
        return owning_bindable_from_signal_object(signalObject);
    return 0;
}

struct InstanceSharedPtrSlot
{
    void* raw;
    void* control;
};

static bool try_native_fire_owning_instance(lua_State* L, uintptr_t owningInstance, int firstArg, int argCount,
                                            bool deferred)
{
    if (!L || !owningInstance || argCount < 0)
        return false;

    char className[128]{};
    if (!Signals::read_instance_class_name(owningInstance, className, sizeof(className)) ||
        strcmp(className, "BindableEvent") != 0)
        return false;

    const int top = lua_gettop(L);
    // InstanceBridge::Push takes a shared_ptr slot: raw pointer plus control block.
    // A null control block is supported and creates a non-owning wrapper; the
    // owning instance stays alive through the signal/connection for this call.
    InstanceSharedPtrSlot owningSlot{reinterpret_cast<void*>(owningInstance), nullptr};

    if (deferred)
    {
        lua_getglobal(L, ("task"));
        lua_getfield(L, -1, ("defer"));
        lua_remove(L, -2); // task.defer

        Roblox::PushInstance(L, &owningSlot);
        if (!lua_isuserdata(L, -1))
        {
            lua_settop(L, top);
            return false;
        }
        lua_getfield(L, -1, ("Fire")); // ud, Fire
        if (!lua_isfunction(L, -1))
        {
            lua_settop(L, top);
            return false;
        }
        lua_pushvalue(L, -2); // ud, Fire, self
        for (int i = 0; i < argCount; ++i)
            lua_pushvalue(L, firstArg + i);
        // Drop the extra instance userdata below Fire: defer, Fire, self, args...
        lua_remove(L, top + 2);
        lua_call(L, argCount + 2, 0);
    }
    else
    {
        Roblox::PushInstance(L, &owningSlot);
        if (!lua_isuserdata(L, -1))
        {
            lua_settop(L, top);
            return false;
        }
        lua_getfield(L, -1, ("Fire"));
        if (!lua_isfunction(L, -1))
        {
            lua_settop(L, top);
            return false;
        }
        lua_pushvalue(L, -2); // self
        for (int i = 0; i < argCount; ++i)
            lua_pushvalue(L, firstArg + i);

        const int status = lua_pcall(L, argCount + 1, 0, 0);
        if (status != LUA_OK)
        {
            const char* error = lua_tostring(L, -1);
            LOGF("Signals", "BindableEvent:Fire failed: %s", error ? error : "unknown error");
        }
    }

    lua_settop(L, top);
    return true;
}

static bool proxy_native_fire_foreign(lua_State* L, connection_struct* con, int firstArg, int argCount, bool deferred)
{
    if (!con || !con->owningInstance)
        return false;
    if (!try_native_fire_owning_instance(L, con->owningInstance, firstArg, argCount, deferred))
        return false;
    g_fired_connections.insert(con->connection);
    return true;
}

static void copy_signal_value_cross_vm(lua_State* src, lua_State* dst, int idx, int depth,
                                       std::unordered_map<const void*, int>& copiedTables,
                                       std::vector<int>& copiedTableRefs)
{
    if (depth > 16 || !lua_checkstack(dst, 6))
    {
        lua_pushnil(dst);
        return;
    }

    const int absIdx = lua_absindex(src, idx);
    switch (lua_type(src, absIdx))
    {
    case LUA_TTABLE:
    {
        const void* tblPtr = lua_topointer(src, absIdx);
        auto existing = copiedTables.find(tblPtr);
        if (existing != copiedTables.end())
        {
            lua_getref(dst, existing->second);
            break;
        }
        lua_newtable(dst);
        lua_pushvalue(dst, -1);
        const int dstRef = lua_ref(dst, -1);
        lua_pop(dst, 1);
        copiedTables.emplace(tblPtr, dstRef);
        copiedTableRefs.push_back(dstRef);
        lua_pushnil(src);
        while (lua_next(src, absIdx))
        {
            copy_signal_value_cross_vm(src, dst, -2, depth + 1, copiedTables, copiedTableRefs);
            copy_signal_value_cross_vm(src, dst, -1, depth + 1, copiedTables, copiedTableRefs);
            if (lua_isnil(dst, -2))
                lua_pop(dst, 2);
            else
                lua_settable(dst, -3);
            lua_pop(src, 1);
        }
        break;
    }
    case LUA_TUSERDATA:
    {
        const char* tn = luaL_typename(src, absIdx);
        if (tn && strcmp(tn, "Instance") == 0 && lua_objlen(src, absIdx) >= sizeof(uintptr_t))
            Roblox::Void2(dst, lua_touserdata(src, absIdx));
        else if (src->global == dst->global)
        {
            lua_pushvalue(src, absIdx);
            lua_xmove(src, dst, 1);
        }
        else
        {
            lua_pushnil(dst);
        }
        break;
    }
    case LUA_TSTRING:
    {
        size_t len = 0;
        const char* str = lua_tolstring(src, absIdx, &len);
        lua_pushlstring(dst, str ? str : "", len);
        break;
    }
    case LUA_TNUMBER:
        lua_pushnumber(dst, lua_tonumber(src, absIdx));
        break;
    case LUA_TVECTOR:
    {
        const float* v = lua_tovector(src, absIdx);
        if (v)
            lua_pushvector(dst, v[0], v[1], v[2]);
        else
            lua_pushnil(dst);
        break;
    }
    case LUA_TBOOLEAN:
        lua_pushboolean(dst, lua_toboolean(src, absIdx));
        break;
    case LUA_TNIL:
        lua_pushnil(dst);
        break;
    default:
        if (src->global == dst->global)
        {
            lua_pushvalue(src, absIdx);
            lua_xmove(src, dst, 1);
        }
        else
        {
            lua_pushnil(dst);
        }
        break;
    }
}

static bool dispatch_foreign_connection(lua_State* sourceL, connection_struct* con, lua_State* targetThread,
                                        int firstArg, int argCount, bool deferred)
{
    if (!sourceL || !con || !con->connection || !targetThread || argCount < 0)
        return false;

    global_State* foreignGlobal = nullptr;
    lua_State* foreignMain = nullptr;
    if (!lua_thread_looks_alive(targetThread) ||
        !signal_safe_read(&targetThread->global, &foreignGlobal, sizeof(foreignGlobal)) || !foreignGlobal ||
        !IsPtrValid(foreignGlobal) ||
        !signal_safe_read(&foreignGlobal->mainthread, &foreignMain, sizeof(foreignMain)) || !foreignMain ||
        !lua_thread_looks_alive(foreignMain))
        return proxy_native_fire_foreign(sourceL, con, firstArg, argCount, deferred);

    global_State* foreignMainGlobal = nullptr;
    if (!signal_safe_read(&foreignMain->global, &foreignMainGlobal, sizeof(foreignMainGlobal)) ||
        foreignMainGlobal != foreignGlobal)
        return proxy_native_fire_foreign(sourceL, con, firstArg, argCount, deferred);

    const std::uintptr_t weak_ref = get_weak_object_ptr(con->connection);
    std::int32_t targetFuncId = 0;
    lua_State* waitThread = nullptr;

    if (weak_ref)
    {
        DisabledSlotState disabledState{};
        if (find_live_disabled_state(con->connection, &disabledState) && disabledState.origFuncId > 0 &&
            disabledState.origFuncId < 0x1000000)
        {
            lua_getref(foreignMain, disabledState.origFuncId);
            const bool isFn = lua_isfunction(foreignMain, -1);
            lua_pop(foreignMain, 1);
            if (isFn)
                targetFuncId = disabledState.origFuncId;
        }
        if (targetFuncId <= 0)
        {
            for (const uintptr_t off :
                 {ConnOffsets::SlotWrapper::function_id_fallback, ConnOffsets::SlotWrapper::function_id,
                  uintptr_t{0x28}, uintptr_t{0x38}, uintptr_t{0x3C}, uintptr_t{0x40}})
            {
                std::int32_t cand = 0;
                if (signal_safe_read(reinterpret_cast<void*>(weak_ref + off), &cand, sizeof(cand)) && cand > 0 &&
                    cand < 0x1000000)
                {
                    lua_getref(foreignMain, cand);
                    const bool isFn = lua_isfunction(foreignMain, -1);
                    lua_pop(foreignMain, 1);
                    if (isFn)
                    {
                        targetFuncId = cand;
                        break;
                    }
                }
            }
        }
    }

    if (targetFuncId <= 0)
    {
        lua_State* candidateWait = get_wait_thread(con->connection);
        global_State* waitGlobal = nullptr;
        if (candidateWait && lua_thread_looks_alive(candidateWait) &&
            signal_safe_read(&candidateWait->global, &waitGlobal, sizeof(waitGlobal)) && waitGlobal == foreignGlobal &&
            lua_status(candidateWait) == LUA_YIELD)
        {
            waitThread = candidateWait;
        }
    }

    if (targetFuncId <= 0 && !waitThread)
        return proxy_native_fire_foreign(sourceL, con, firstArg, argCount, deferred);

    if (waitThread)
    {
        refresh_connection_generation();
        std::uintptr_t zeroEnabled = 0;
        signal_safe_write(reinterpret_cast<void*>(con->connection + ConnOffsets::Connection::enabled), &zeroEnabled,
                          sizeof(zeroEnabled));
        con->IsValid = false;
    }
    else if (!deferred && connection_once_state(con->connection, true))
    {
        set_enabled(con, 0);
        con->IsValid = false;
    }

    const int savedTop = lua_gettop(foreignMain);
    lua_State* co = lua_newthread(foreignMain);
    if (!co)
    {
        lua_settop(foreignMain, savedTop);
        return proxy_native_fire_foreign(sourceL, con, firstArg, argCount, deferred);
    }

    if (!lua_checkstack(co, argCount + 8))
    {
        lua_settop(foreignMain, savedTop);
        return proxy_native_fire_foreign(sourceL, con, firstArg, argCount, deferred);
    }

    lua_getglobal(co, ("task"));
    if (!lua_istable(co, -1))
    {
        lua_settop(foreignMain, savedTop);
        return proxy_native_fire_foreign(sourceL, con, firstArg, argCount, deferred);
    }
    lua_getfield(co, -1, deferred ? ("defer") : ("spawn"));
    lua_remove(co, -2);
    if (!lua_isfunction(co, -1))
    {
        lua_settop(foreignMain, savedTop);
        return proxy_native_fire_foreign(sourceL, con, firstArg, argCount, deferred);
    }

    if (targetFuncId > 0)
    {
        lua_getref(co, targetFuncId);
        if (!lua_isfunction(co, -1))
        {
            lua_settop(foreignMain, savedTop);
            return proxy_native_fire_foreign(sourceL, con, firstArg, argCount, deferred);
        }
    }
    else
    {
        luaC_threadbarrier(co);
        setthvalue(co, co->top, waitThread);
        incr_top(co);
    }

    std::unordered_map<const void*, int> copiedTables;
    std::vector<int> copiedTableRefs;
    for (int i = 0; i < argCount; ++i)
        copy_signal_value_cross_vm(sourceL, co, firstArg + i, 0, copiedTables, copiedTableRefs);
    for (int ref : copiedTableRefs)
        lua_unref(co, ref);

    const int status = lua_pcall(co, argCount + 1, 0, 0);
    if (status != LUA_OK)
    {
        const char* err = lua_tostring(co, -1);
        LOGF("Signals", "dispatch_foreign_connection failed deferred=%d err=%s", deferred ? 1 : 0,
             err ? err : "unknown");
    }
    lua_settop(foreignMain, savedTop);
    if (status == LUA_OK)
        g_fired_connections.insert(con->connection);
    return status == LUA_OK;
}

static bool try_resume_waiting_connection(lua_State* L, connection_struct* con, bool deferred)
{
    if (!connection_proxy_live(con))
        return false;
    lua_State* waiting = get_wait_thread(con->connection);
    if (!waiting || waiting == L || lua_status(waiting) != LUA_YIELD || waiting->global != L->global)
        return false;

    const int argc = lua_gettop(L) - 1; // arguments after the connection table
    refresh_connection_generation();
    std::uintptr_t zeroEnabled = 0;
    signal_safe_write(reinterpret_cast<void*>(con->connection + ConnOffsets::Connection::enabled), &zeroEnabled,
                      sizeof(zeroEnabled));
    con->IsValid = false;

    if (deferred)
    {
        // task.defer(thread, args...) resumes the parked Wait thread on the
        // next resumption cycle, after the caller yields.
        lua_getglobal(L, ("task"));
        lua_getfield(L, -1, ("defer"));
        lua_remove(L, -2);
        setthvalue(L, L->top, waiting);
        incr_top(L);
        for (int i = 0; i < argc; ++i)
            lua_pushvalue(L, 2 + i);
        lua_call(L, argc + 1, 0);
    }
    else
    {
        // Fire resumes the waiting thread before returning.
        setthvalue(L, L->top, waiting);
        incr_top(L);
        spawn_signal_callback(L, -1, 2, argc);
        lua_pop(L, 1);
        g_fired_connections.insert(con->connection);
    }
    return true;
}

static int conn_fire(lua_State* L)
{
    std::lock_guard<std::recursive_mutex> sigLock(g_signalMutex);
    luaL_checktype(L, 1, LUA_TTABLE);
    auto* con = get_con_from_table(L, 1);
    if (!connection_proxy_live(con))
        return 0;

    const auto weak_ref = get_weak_object_ptr(con->connection);
    Closure* function = nullptr;
    if (weak_ref)
    {
        lua_State* thread = get_connection_thread(weak_ref);
        if (thread && Signals::is_foreign_state(L, thread))
        {
            dispatch_foreign_connection(L, con, thread, 2, lua_gettop(L) - 1, false);
            return 0;
        }
        function = get_connection_function(weak_ref, L, con->connection);
    }

    if (!(function && function->tt == LUA_TFUNCTION))
    {
        if (lua_State* waiting = get_wait_thread(con->connection); waiting && Signals::is_foreign_state(L, waiting))
        {
            dispatch_foreign_connection(L, con, waiting, 2, lua_gettop(L) - 1, false);
            return 0;
        }
        if (try_resume_waiting_connection(L, con, false))
            return 0;
    }

    if (function && function->tt == LUA_TFUNCTION)
    {
        const int argc = lua_gettop(L) - 1;
        if (connection_once_state(con->connection, true))
        {
            set_enabled(con, 0);
            con->IsValid = false;
        }
        setclvalue(L, L->top, function);
        incr_top(L);
        spawn_signal_callback(L, -1, 2, argc);
        g_fired_connections.insert(con->connection);
        return 0;
    }

    int ref = LUA_NOREF;
    lua_rawgetfield(L, 1, ("_TFR"));
    if (lua_isnumber(L, -1))
    {
        ref = (int)lua_tonumber(L, -1);
    }
    lua_pop(L, 1);

    if (ref == LUA_NOREF && con && con->connection)
    {
        auto found = Signals::TrackedConnectionsByConn.find(con->connection);
        if (found != Signals::TrackedConnectionsByConn.end() && found->second.OwnerGlobal == L->global)
        {
            ref = found->second.FunctionRef;
        }
    }

    if (ref != LUA_NOREF)
    {
        lua_remove(L, 1);
        const int argc = lua_gettop(L);
        lua_getref(L, ref);
        if (lua_isfunction(L, -1))
        {
            lua_State* co = lua_newthread(L);
            lua_pushvalue(L, -2);
            lua_xmove(L, co, 1);
            lua_pop(L, 1);
            for (int i = 1; i <= argc; ++i)
            {
                lua_pushvalue(L, i);
                lua_xmove(L, co, 1);
            }
            lua_resume(co, L, argc);
            lua_settop(L, 0);
            g_fired_connections.insert(con->connection);
            return 0;
        }
        lua_pop(L, 1);
    }
    return 0;
}

static int conn_defer(lua_State* L)
{
    std::lock_guard<std::recursive_mutex> sigLock(g_signalMutex);
    luaL_checktype(L, 1, LUA_TTABLE);
    auto* con = get_con_from_table(L, 1);
    if (!connection_proxy_live(con))
        return 0;

    const auto weak_ref = get_weak_object_ptr(con->connection);
    Closure* function = nullptr;
    if (weak_ref)
    {
        if (lua_State* thread = get_connection_thread(weak_ref); thread && Signals::is_foreign_state(L, thread))
        {
            dispatch_foreign_connection(L, con, thread, 2, lua_gettop(L) - 1, true);
            return 0;
        }
        function = get_connection_function(weak_ref, L, con->connection);
    }

    if (function && function->tt == LUA_TFUNCTION)
    {
        lua_remove(L, 1);
        const int argc = lua_gettop(L);
        lua_rawcheckstack(L, argc + 6);

        lua_getglobal(L, ("task"));
        lua_getfield(L, -1, ("defer"));
        lua_remove(L, -2);

        luaC_threadbarrier(L);
        setclvalue(L, L->top, function);
        incr_top(L);

        for (int i = 1; i <= argc; ++i)
            lua_pushvalue(L, i);

        lua_call(L, argc + 1, 1);
        return 1;
    }

    if (lua_State* waiting = get_wait_thread(con->connection); waiting && Signals::is_foreign_state(L, waiting))
    {
        dispatch_foreign_connection(L, con, waiting, 2, lua_gettop(L) - 1, true);
        return 0;
    }
    if (try_resume_waiting_connection(L, con, true))
        return 0;

    auto defer_fn_at = [&](int fnIdx)
    {
        fnIdx = lua_absindex(L, fnIdx);
        const int argc = lua_gettop(L) - 2; // exclude self (1) and fn (top)
        lua_rawcheckstack(L, argc + 6);
        lua_getglobal(L, ("task"));
        lua_getfield(L, -1, ("defer"));
        lua_remove(L, -2);
        lua_pushvalue(L, fnIdx);
        for (int i = 2; i <= argc + 1; ++i)
            lua_pushvalue(L, i);
        lua_call(L, argc + 1, 1);
    };

    lua_rawgetfield(L, 1, ("_FN"));
    if (lua_isfunction(L, -1))
    {
        defer_fn_at(-1);
        lua_remove(L, -2);
        return 1;
    }
    lua_pop(L, 1);

    int ref = LUA_NOREF;
    lua_rawgetfield(L, 1, ("_TFR"));
    if (lua_isnumber(L, -1))
        ref = (int)lua_tonumber(L, -1);
    lua_pop(L, 1);

    if (ref == LUA_NOREF && con && con->connection)
    {
        auto found = Signals::TrackedConnectionsByConn.find(con->connection);
        if (found != Signals::TrackedConnectionsByConn.end() && found->second.OwnerGlobal == L->global)
            ref = found->second.FunctionRef;
    }

    if (ref != LUA_NOREF)
    {
        lua_getref(L, ref);
        if (lua_isfunction(L, -1))
        {
            defer_fn_at(-1);
            lua_remove(L, -2);
            return 1;
        }
        lua_pop(L, 1);
    }
    return 0;
}

static std::int32_t get_or_create_noop_ref(lua_State* thread)
{
    static std::unordered_map<global_State*, std::pair<uint64_t, std::int32_t>> s_noopRefs;
    const uint64_t gen = Shared::StateGeneration.load();
    global_State* g = thread ? thread->global : nullptr;
    if (!g)
        return 0;
    auto it = s_noopRefs.find(g);
    if (it != s_noopRefs.end() && it->second.first == gen && it->second.second > 0)
    {
        lua_getref(thread, it->second.second);
        const bool ok = lua_isfunction(thread, -1);
        lua_pop(thread, 1);
        if (ok)
            return it->second.second;
    }
    lua_pushcfunction(thread, conn_noop, ("Connection.DisabledNoop"));
    const std::int32_t ref = lua_ref(thread, -1);
    lua_pop(thread, 1);
    if (ref > 0)
        s_noopRefs[g] = {gen, ref};
    return ref;
}

static int conn_disable(lua_State* L)
{
    std::lock_guard<std::recursive_mutex> sigLock(g_signalMutex);
    luaL_checktype(L, 1, LUA_TTABLE);
    auto* con = get_con_from_table(L, 1);
    if (!connection_proxy_live(con))
        return 0;

    connection_is_disconnected(0);
    if (find_live_disabled_state(con->connection, nullptr))
        return 0;

    const auto weak_obj = get_weak_object_ptr(con->connection);
    lua_State* thread = weak_obj ? get_connection_thread(weak_obj) : nullptr;
    const bool hadNativeThread = thread && lua_thread_looks_alive(thread);
    lua_State* refState = hadNativeThread ? thread : L;

    if (weak_obj && refState && lua_thread_looks_alive(refState) &&
        (hadNativeThread || looks_like_dead_thread_lua_slot(con->connection, weak_obj, L)))
    {
        const std::int32_t noopFuncId = get_or_create_noop_ref(refState);
        if (noopFuncId > 0)
        {
            for (const uintptr_t funcOff :
                 {ConnOffsets::SlotWrapper::function_id_fallback, ConnOffsets::SlotWrapper::function_id,
                  uintptr_t{0x28}, uintptr_t{0x38}, uintptr_t{0x3C}, uintptr_t{0x40}})
            {
                std::int32_t origFuncId = 0;
                if (signal_safe_read(reinterpret_cast<void*>(weak_obj + funcOff), &origFuncId, sizeof(origFuncId)) &&
                    origFuncId > 0 && origFuncId < 0x1000000)
                {
                    lua_getref(refState, origFuncId);
                    const bool isFn = lua_isfunction(refState, -1);
                    lua_pop(refState, 1);
                    if (isFn &&
                        signal_safe_write(reinterpret_cast<void*>(weak_obj + funcOff), &noopFuncId, sizeof(noopFuncId)))
                    {
                        g_disabled_slot_funcs[con->connection] =
                            DisabledSlotState{weak_obj, refState, origFuncId, noopFuncId, funcOff, hadNativeThread};
                        return 0;
                    }
                }
            }
        }
    }

    // Fallback for :Wait() or C/engine connections without a Lua callback ref.
    set_enabled(con, 0);
    return 0;
}

static void restore_disabled_slot(std::uintptr_t connection)
{
    std::lock_guard<std::recursive_mutex> lk(g_signalMutex);
    auto it = g_disabled_slot_funcs.find(connection);
    if (it == g_disabled_slot_funcs.end())
        return;

    const DisabledSlotState state = it->second;
    g_disabled_slot_funcs.erase(it);

    if (!connection || !IsPtrValid(connection) || !state.weakObj || !IsPtrValid(state.weakObj) || state.origFuncId <= 0)
        return;
    if (get_weak_object_ptr(connection) != state.weakObj)
        return;

    const std::uintptr_t off = state.funcOff ? state.funcOff : ConnOffsets::SlotWrapper::function_id;
    std::int32_t curId = 0;
    if (signal_safe_read(reinterpret_cast<void*>(state.weakObj + off), &curId, sizeof(curId)) &&
        curId == state.noopFuncId)
    {
        signal_safe_write(reinterpret_cast<void*>(state.weakObj + off), &state.origFuncId, sizeof(state.origFuncId));
    }
}

static int conn_disconnect(lua_State* L)
{
    std::lock_guard<std::recursive_mutex> sigLock(g_signalMutex);
    luaL_checktype(L, 1, LUA_TTABLE);
    auto* con = get_con_from_table(L, 1);
    if (!con || !con->connection || !IsReadableRangeCached(con->connection, sizeof(std::uintptr_t)))
    {
        LOGF("Signals", "conn_disconnect early-exit con=%p conn=0x%llx", con,
             con ? static_cast<unsigned long long>(con->connection) : 0ULL);
        return 0;
    }
    connection_is_disconnected(0); // refresh the generation scoped set
    restore_disabled_slot(con->connection);
    const auto weak_obj = get_weak_object_ptr(con->connection);
    lua_State* thread = weak_obj ? get_connection_thread(weak_obj) : nullptr;
    lua_State* refState = thread ? thread : L;
    bool wroteNoop = false;
    std::uintptr_t wroteOff = 0;
    std::int32_t foundOrigId = 0;
    if (weak_obj && refState)
    {
        const std::int32_t noopFuncId = get_or_create_noop_ref(refState);
        if (noopFuncId > 0)
        {
            for (const uintptr_t funcOff :
                 {ConnOffsets::SlotWrapper::function_id, ConnOffsets::SlotWrapper::function_id_fallback,
                  uintptr_t{0x28}, uintptr_t{0x38}, uintptr_t{0x3C}, uintptr_t{0x40}})
            {
                std::int32_t origFuncId = 0;
                if (signal_safe_read(reinterpret_cast<void*>(weak_obj + funcOff), &origFuncId, sizeof(origFuncId)) &&
                    origFuncId > 0)
                {
                    lua_getref(refState, origFuncId);
                    const bool isFn = lua_isfunction(refState, -1);
                    lua_pop(refState, 1);
                    if (isFn)
                    {
                        wroteNoop = signal_safe_write(reinterpret_cast<void*>(weak_obj + funcOff), &noopFuncId,
                                                      sizeof(noopFuncId));
                        wroteOff = funcOff;
                        foundOrigId = origFuncId;
                        break;
                    }
                }
            }
        }
    }
    std::uintptr_t zeroEnabled = 0;
    signal_safe_write(reinterpret_cast<void*>(con->connection + ConnOffsets::Connection::enabled), &zeroEnabled,
                      sizeof(zeroEnabled));
    con->IsValid = false;

    bool unlinked = false;
    if (con->headSlotAddr && IsReadableRangeCached(con->headSlotAddr, sizeof(std::uintptr_t)))
    {
        std::uintptr_t cur = 0;
        std::uintptr_t prevNextAddr = con->headSlotAddr;
        int steps = 0;
        while (steps++ < 256 && signal_safe_read(reinterpret_cast<void*>(prevNextAddr), &cur, sizeof(cur)) && cur &&
               IsPtrValid(cur))
        {
            if (cur == con->connection)
            {
                std::uintptr_t nextNode = 0;
                if (signal_safe_read(reinterpret_cast<void*>(cur + ConnOffsets::Connection::next), &nextNode,
                                     sizeof(nextNode)))
                {
                    unlinked = signal_safe_write(reinterpret_cast<void*>(prevNextAddr), &nextNode, sizeof(nextNode));
                }
                break;
            }
            prevNextAddr = cur + ConnOffsets::Connection::next;
        }
    }

    LOGF("Signals", "conn_disconnect conn=0x%llx weak=0x%llx head=0x%llx unlinked=%d wroteNoop=%d off=0x%llx origId=%d",
         static_cast<unsigned long long>(con->connection), static_cast<unsigned long long>(weak_obj),
         static_cast<unsigned long long>(con->headSlotAddr), unlinked ? 1 : 0, wroteNoop ? 1 : 0,
         static_cast<unsigned long long>(wroteOff), foundOrigId);

    mark_connection_disconnected(con->connection, wroteOff);
    refresh_connection_generation();
    g_extra_disconnected[con->connection] = {get_weak_object_ptr(con->connection), get_wait_thread(con->connection)};
    Signals::TrackedConnectionsByConn.erase(con->connection);
    {
        auto fnIt = g_node_fn_cache.find(con->connection);
        if (fnIt != g_node_fn_cache.end())
        {
            const int fnRef = fnIt->second.second;
            g_node_fn_cache.erase(fnIt);
            if (fnRef > LUA_REFNIL)
                lua_unref(L, fnRef);
        }
    }
    for (auto& entry : Signals::TrackedConnectionsBySignal)
    {
        auto& list = entry.second;
        for (auto it = list.begin(); it != list.end();)
        {
            if (it->Internal == con->connection)
                it = list.erase(it);
            else
                ++it;
        }
    }
    int unrefId = LUA_NOREF;
    {
        std::lock_guard<std::mutex> lk(g_connection_cache_mutex);
        const auto cached = g_connection_cache.find({L->global, con->connection});
        if (cached != g_connection_cache.end())
        {
            if (cached->second.generation == Shared::StateGeneration.load() && cached->second.ref > 0)
                unrefId = cached->second.ref;
            g_connection_cache.erase(cached);
        }
    }
    if (unrefId > 0)
        lua_unref(L, unrefId);
    return 0;
}

static int conn_enable(lua_State* L)
{
    std::lock_guard<std::recursive_mutex> sigLock(g_signalMutex);
    luaL_checktype(L, 1, LUA_TTABLE);
    auto* con = get_con_from_table(L, 1);
    if (!connection_proxy_live(con))
        return 0;

    connection_is_disconnected(0);
    if (find_live_disabled_state(con->connection, nullptr))
        restore_disabled_slot(con->connection);

    set_enabled(con, con->oldEnabled ? con->oldEnabled : 1);
    return 0;
}

static lua_State* get_wait_thread(std::uintptr_t signalPtr)
{
    if (is_known_function_slot(signalPtr))
        return nullptr;

    uintptr_t slot_wrapper_self = 0;
    signal_safe_read(reinterpret_cast<void*>(signalPtr + ConnOffsets::Connection::slot_wrapper_self),
                     &slot_wrapper_self, sizeof(slot_wrapper_self));
    if (!slot_wrapper_self || !IsPtrValid(slot_wrapper_self))
        return nullptr;

    uintptr_t container = 0;
    if (!signal_safe_read(reinterpret_cast<void*>(slot_wrapper_self + 0x50), &container, sizeof(container)))
        return nullptr;
    if (!container || !IsPtrValid(container))
        return nullptr;

    lua_State* thread = nullptr;
    if (!signal_safe_read(reinterpret_cast<void*>(container + 0x28), &thread, sizeof(thread)))
        return nullptr;
    if (!thread || !IsPtrValid(reinterpret_cast<uintptr_t>(thread)))
        return nullptr;

    uint8_t tt = 0;
    if (!signal_safe_read(&thread->tt, &tt, sizeof(tt)) || tt != LUA_TTHREAD)
        return nullptr;

    global_State* g = nullptr;
    if (!signal_safe_read(&thread->global, &g, sizeof(g)) || !g)
        return nullptr;

    return thread;
}

static bool connection_proxy_live(connection_struct* con)
{
    if (!con || !con->connection || !con->IsValid)
        return false;
    if (con->generation != Shared::StateGeneration.load() ||
        !IsReadableRangeCached(con->connection, sizeof(std::uintptr_t)))
    {
        con->IsValid = false;
        return false;
    }
    if (con->weakIdentity)
    {
        if (get_weak_object_ptr(con->connection) != con->weakIdentity)
        {
            LOGF("Signals", "connection_proxy_live weakIdentity mismatch conn=0x%llx",
                 static_cast<unsigned long long>(con->connection));
            con->IsValid = false;
            return false;
        }
    }
    else if (con->waitIdentity)
    {
        if (reinterpret_cast<std::uintptr_t>(get_wait_thread(con->connection)) != con->waitIdentity)
        {
            con->IsValid = false;
            return false;
        }
    }
    else
    {
        con->IsValid = false;
        return false;
    }
    if (connection_has_disconnect_marker(con->connection))
    {
        con->IsValid = false;
        return false;
    }
    return true;
}

static void initialize_connection_proxy(connection_struct* con, std::uintptr_t connection)
{
    if (!con)
        return;
    con->connection = connection;
    con->owningInstance = 0;
    con->headSlotAddr = 0;
    con->oldEnabled = 0;
    con->IsValid = connection != 0 && IsReadableRangeCached(connection, sizeof(std::uintptr_t));
    con->ForeignState = false;
    con->weakIdentity = con->IsValid ? get_weak_object_ptr(connection) : 0;
    con->waitIdentity = con->IsValid ? reinterpret_cast<std::uintptr_t>(get_wait_thread(connection)) : 0;
    con->generation = Shared::StateGeneration.load();
    if (con->IsValid)
    {
        std::uintptr_t enabled_val = 0;
        if (!signal_safe_read(reinterpret_cast<void*>(connection + ConnOffsets::Connection::enabled), &enabled_val,
                              sizeof(enabled_val)))
        {
            con->IsValid = false;
            return;
        }
        con->oldEnabled = enabled_val;
    }
}

static int connection_index(lua_State* L)
{
    std::lock_guard<std::recursive_mutex> sigLock(g_signalMutex);
    luaL_checktype(L, 1, LUA_TTABLE);
    luaL_checktype(L, 2, LUA_TSTRING);

    const char* key = lua_tostring(L, 2);
    auto* con = get_con_from_table(L, 1);

    if (con && con->connection && con->IsValid && !connection_proxy_live(con))
    {
        // Validator cleared IsValid; fall through to the invalid proxy path.
    }

    if (con && con->connection && !con->IsValid)
    {
        if (strcmp(key, ("Enabled")) == 0 || strcmp(key, ("LuaConnection")) == 0)
        {
            lua_pushboolean(L, false);
            return 1;
        }
        if (strcmp(key, ("ForeignState")) == 0)
        {
            lua_pushboolean(L, con->ForeignState);
            return 1;
        }
        if (strcmp(key, ("Function")) == 0)
        {
            // Snapshot survives event/connection destruction.
            lua_rawgetfield(L, 1, ("_FN"));
            if (!lua_isnil(L, -1))
                return 1;
            lua_pop(L, 1);
            lua_pushnil(L);
            return 1;
        }
        if (strcmp(key, ("Thread")) == 0)
        {
            lua_rawgetfield(L, 1, ("_TH"));
            if (!lua_isnil(L, -1))
                return 1;
            lua_pop(L, 1);
            lua_pushnil(L);
            return 1;
        }
        if (strcmp(key, ("Disconnect")) == 0)
        {
            if (!connection_is_disconnected(con->connection) &&
                IsReadableRangeCached(con->connection, sizeof(std::uintptr_t)))
            {
                LOGF("Signals", "connection_index Disconnect allowing conn_disconnect for con=%p conn=0x%llx", con,
                     static_cast<unsigned long long>(con->connection));
                lua_pushcfunction(L, conn_disconnect, ("Connection.Disconnect"));
                return 1;
            }
            LOGF("Signals", "connection_index Disconnect returning conn_noop for invalid con=%p conn=0x%llx", con,
                 static_cast<unsigned long long>(con->connection));
        }
        lua_pushcfunction(L, conn_noop, ("conn_noop"));
        return 1;
    }

    if (!con || !con->connection)
    {
        if (strcmp(key, ("Enabled")) == 0 || strcmp(key, ("ForeignState")) == 0 || strcmp(key, ("LuaConnection")) == 0)
        {
            lua_pushboolean(L, false);
            return 1;
        }
        if (strcmp(key, ("Function")) == 0 || strcmp(key, ("Thread")) == 0)
        {
            lua_pushnil(L);
            return 1;
        }
        if (strcmp(key, ("Disconnect")) == 0)
        {
            LOGF("Signals", "connection_index Disconnect returning conn_noop for null/empty con=%p conn=0x%llx", con,
                 con ? static_cast<unsigned long long>(con->connection) : 0ULL);
        }
        lua_pushcfunction(L, conn_noop, ("conn_noop"));
        return 1;
    }

    if (strcmp(key, ("Enabled")) == 0)
    {
        lua_pushboolean(L, con_enabled(con));
        return 1;
    }
    if (strcmp(key, ("Disable")) == 0)
    {
        lua_pushcfunction(L, conn_disable, ("Connection.Disable"));
        return 1;
    }
    if (strcmp(key, ("Disconnect")) == 0)
    {
        lua_pushcfunction(L, conn_disconnect, ("Connection.Disconnect"));
        return 1;
    }
    if (strcmp(key, ("Enable")) == 0)
    {
        lua_pushcfunction(L, conn_enable, ("Connection.Enable"));
        return 1;
    }
    if (strcmp(key, ("Fire")) == 0)
    {
        lua_pushcfunction(L, conn_fire, ("Connection.Fire"));
        return 1;
    }
    if (strcmp(key, ("Defer")) == 0)
    {
        lua_pushcfunction(L, conn_defer, ("Connection.Defer"));
        return 1;
    }

    const auto weak_ref = get_weak_object_ptr(con->connection);
    lua_State* nativeThread = weak_ref ? get_connection_thread(weak_ref) : nullptr;

    Closure* nativeFunction = nullptr;
    bool nativeFunctionResolved = false;
    auto native_function = [&]() -> Closure*
    {
        if (!nativeFunctionResolved)
        {
            nativeFunctionResolved = true;
            if (weak_ref && !con->ForeignState)
                nativeFunction = get_connection_function(weak_ref, L, con->connection);
        }
        return nativeFunction;
    };

    int trackedFuncRef = LUA_NOREF;
    int trackedThreadRef = LUA_NOREF;
    lua_rawgetfield(L, 1, ("_TFR"));
    if (lua_isnumber(L, -1))
        trackedFuncRef = (int)lua_tonumber(L, -1);
    lua_pop(L, 1);
    lua_rawgetfield(L, 1, ("_TTR"));
    if (lua_isnumber(L, -1))
        trackedThreadRef = (int)lua_tonumber(L, -1);
    lua_pop(L, 1);

    if (trackedFuncRef == LUA_NOREF && con && con->connection)
    {
        auto found = Signals::TrackedConnectionsByConn.find(con->connection);
        if (found != Signals::TrackedConnectionsByConn.end() && found->second.OwnerGlobal == L->global)
        {
            trackedFuncRef = found->second.FunctionRef;
            trackedThreadRef = found->second.ThreadRef;
        }
    }

    if (nativeThread)
    {
        global_State* nativeGlobal = nullptr;
        global_State* currentGlobal = nullptr;
        signal_safe_read(&nativeThread->global, &nativeGlobal, sizeof(nativeGlobal));
        signal_safe_read(&L->global, &currentGlobal, sizeof(currentGlobal));
        con->ForeignState = (nativeGlobal && currentGlobal && nativeGlobal != currentGlobal);
    }
    else
    {
        con->ForeignState = false;
    }

    auto is_lua_connection = [&]() -> bool
    {
        Closure* fn = native_function();
        if (fn && fn->tt == LUA_TFUNCTION)
            return !fn->isC && !con->ForeignState;

        // Signal:Wait owns a suspended Lua thread rather than a handler.
        if (get_wait_thread(con->connection))
            return true;

        if (trackedFuncRef != LUA_NOREF)
        {
            lua_getref(L, trackedFuncRef);
            const bool tracked = lua_type(L, -1) == LUA_TFUNCTION;
            lua_pop(L, 1);
            if (tracked)
                return true;
        }

        return false;
    };

    if (strcmp(key, ("ForeignState")) == 0)
    {
        lua_pushboolean(L, con->ForeignState);
    }
    else if (strcmp(key, ("LuaConnection")) == 0)
    {
        lua_pushboolean(L, is_lua_connection());
    }
    else if (strcmp(key, ("Function")) == 0)
    {
        if (con->ForeignState)
        {
            lua_pushnil(L);
            return 1;
        }
        lua_rawgetfield(L, 1, ("_FN"));
        if (!lua_isnil(L, -1))
            return 1;
        lua_pop(L, 1);
        Closure* fn = native_function();
        if (fn && fn->tt == LUA_TFUNCTION)
        {
            setclvalue(L, L->top, fn);
            incr_top(L);
        }
        else if (trackedFuncRef != LUA_NOREF)
        {
            lua_getref(L, trackedFuncRef);
        }
        else
        {
            lua_pushnil(L);
        }
    }
    else if (strcmp(key, ("Thread")) == 0)
    {
        lua_rawgetfield(L, 1, ("_TH"));
        if (!lua_isnil(L, -1))
            return 1;
        lua_pop(L, 1);
        lua_State* thread = nativeThread;

        if (!thread || thread->tt != LUA_TTHREAD)
            thread = get_wait_thread(con->connection);

        if (thread && thread->tt == LUA_TTHREAD)
        {
            global_State* nativeGlobal = nullptr;
            global_State* currentGlobal = nullptr;
            signal_safe_read(&thread->global, &nativeGlobal, sizeof(nativeGlobal));
            signal_safe_read(&L->global, &currentGlobal, sizeof(currentGlobal));
            if (nativeGlobal == currentGlobal)
            {
                setthvalue(L, L->top, thread);
                incr_top(L);
            }
            else
            {
                lua_pushnil(L);
            }
        }
        else if (trackedThreadRef != LUA_NOREF)
        {
            lua_getref(L, trackedThreadRef);
            if (!lua_isthread(L, -1))
            {
                lua_pop(L, 1);
                lua_pushnil(L);
            }
        }
        else if (is_lua_connection() && !con->ForeignState)
        {
            setthvalue(L, L->top, L);
            incr_top(L);
        }
        else
        {
            lua_pushnil(L);
        }
    }
    else
    {
        lua_pushnil(L);
    }

    return 1;
}

static int connection_newindex(lua_State* L)
{
    return 0;
}

static int connection_eq(lua_State* L)
{
    auto* a = lua_istable(L, 1) ? get_con_from_table(L, 1) : nullptr;
    auto* b = lua_istable(L, 2) ? get_con_from_table(L, 2) : nullptr;
    const bool eq = a && b && a->connection && a->connection == b->connection;
    LOGF("Signals", "connection_eq a=0x%llx b=0x%llx eq=%d", a ? static_cast<unsigned long long>(a->connection) : 0ULL,
         b ? static_cast<unsigned long long>(b->connection) : 0ULL, eq ? 1 : 0);
    lua_pushboolean(L, eq);
    return 1;
}

static int push_connection_mt(lua_State* L, uintptr_t signalPtr)
{
    auto* conn = static_cast<connection_struct*>(lua_newuserdata(L, sizeof(connection_struct)));
    initialize_connection_proxy(conn, signalPtr);
    if (conn->IsValid)
        conn->owningInstance = get_owning_bindable_instance(L, 1);
    if (!conn->IsValid)
    {
        lua_pop(L, 1);
        return 0;
    }

    lua_newtable(L); // stack: userdata, proxy table
    lua_pushlightuserdata(L, conn);
    lua_setfield(L, -2, ("Object"));
    // Anchor the userdata inside the proxy table so its lifetime matches the
    // table; fresh proxies per getconnections() call avoid stale entries when
    // the engine recycles connection nodes.
    lua_pushvalue(L, -2);
    lua_setfield(L, -2, ("_UD"));

    // Snapshot the callback and thread so the proxy still exposes them after
    // the source event/connection has been destroyed.
    const auto weak_ref = get_weak_object_ptr(signalPtr);
    if (weak_ref)
    {
        lua_State* thread = get_connection_thread(weak_ref);
        global_State* threadGlobal = nullptr;
        if (thread)
            signal_safe_read(&thread->global, &threadGlobal, sizeof(threadGlobal));
        const bool foreignThread = thread && threadGlobal && L->global && threadGlobal != L->global;
        if (!foreignThread)
        {
            const uint64_t gen = Shared::StateGeneration.load();
            if (Closure* fn = get_connection_function(weak_ref, L, signalPtr))
            {
                if (fn->tt == LUA_TFUNCTION)
                {
                    setclvalue(L, L->top, fn);
                    incr_top(L);
                    lua_pushvalue(L, -1);
                    const int cachedRef = lua_ref(L, -1);
                    lua_pop(L, 1);
                    if (cachedRef > LUA_REFNIL)
                    {
                        auto oldIt = g_node_fn_cache.find(signalPtr);
                        if (oldIt != g_node_fn_cache.end() && oldIt->second.first == gen &&
                            oldIt->second.second > LUA_REFNIL)
                        {
                            lua_unref(L, oldIt->second.second);
                        }
                        g_node_fn_cache[signalPtr] = {gen, cachedRef};
                    }
                    lua_setfield(L, -2, ("_FN"));
                }
            }
            else
            {
                auto fnIt = g_node_fn_cache.find(signalPtr);
                if (fnIt != g_node_fn_cache.end() && fnIt->second.first == gen && fnIt->second.second > LUA_REFNIL)
                {
                    lua_getref(L, fnIt->second.second);
                    if (lua_isfunction(L, -1))
                        lua_setfield(L, -2, ("_FN"));
                    else
                        lua_pop(L, 1);
                }
                if (!thread)
                {
                    thread = get_wait_thread(signalPtr);
                    if (thread)
                    {
                        signal_safe_read(&thread->global, &threadGlobal, sizeof(threadGlobal));
                        if (threadGlobal && L->global && threadGlobal != L->global)
                            thread = nullptr;
                    }
                }
            }
        }
        if (thread && !foreignThread && lua_thread_looks_alive(thread))
        {
            setthvalue(L, L->top, thread);
            incr_top(L);
            lua_setfield(L, -2, ("_TH"));
        }
    }

    lua_getfield(L, LUA_REGISTRYINDEX, ("connection_signal_object"));
    lua_setmetatable(L, -2);
    lua_remove(L, -2); // drop userdata, keep the proxy table

    return 1;
}

static int push_connection_mt_safe(lua_State* L, uintptr_t signalPtr)
{
    int (*const body)(lua_State*, uintptr_t) = push_connection_mt;
    __try
    {
        return body(L, signalPtr);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return 0;
    }
}

namespace Signals
{

uintptr_t GetSignalIdentity(lua_State* L, int index)
{
    if (!L || !lua_isuserdata(L, index) || lua_objlen(L, index) < 24)
        return 0;
    uintptr_t userdata = reinterpret_cast<uintptr_t>(lua_touserdata(L, index));
    uintptr_t dummy = 0;
    if (!userdata || !signal_safe_read(reinterpret_cast<void*>(userdata), &dummy, sizeof(dummy)))
        return 0;

    uintptr_t signal = 0;
    signal_safe_read(reinterpret_cast<void*>(userdata + 16), &signal, sizeof(signal));

    if (!signal)
        signal_safe_read(reinterpret_cast<void*>(userdata), &signal, sizeof(signal));

    return signal;
}

void TrackConnection(lua_State* L, int signalIndex, uintptr_t conn_ptr, int funcRef)
{
    if (!L || !conn_ptr || funcRef == -2)
        return;
    const uintptr_t identity = GetSignalIdentity(L, signalIndex);

    lua_pushthread(L);
    const int threadRef = lua_ref(L, -1);
    lua_pop(L, 1);

    uintptr_t internal_conn = 0;
    if (!signal_safe_read(reinterpret_cast<void*>(conn_ptr), &internal_conn, sizeof(internal_conn)) || !internal_conn)
    {
        lua_unref(L, threadRef);
        return;
    }

    TrackedConnection tc;
    tc.FunctionRef = funcRef;
    tc.ThreadRef = threadRef;
    tc.Generation = Shared::StateGeneration.load();
    tc.Internal = internal_conn;
    tc.WeakObject = get_weak_object_ptr(internal_conn);
    tc.OwnerGlobal = L->global;

    std::lock_guard<std::recursive_mutex> lk(g_signalMutex);
    TrackedConnectionsByConn[internal_conn] = tc;

    if (identity)
    {
        TrackedConnectionsBySignal[identity].push_back(tc);
    }
}

static int tracked_fire_connection(lua_State* ls)
{
    if (lua_gettop(ls) >= 1 && lua_istable(ls, 1))
        lua_remove(ls, 1);

    const auto nargs = ls->top - ls->base;

    lua_pushvalue(ls, lua_upvalueindex(1));
    if (lua_isfunction(ls, -1))
    {
        lua_State* co = lua_newthread(ls);
        lua_pushvalue(ls, -2);
        lua_xmove(ls, co, 1);
        lua_pop(ls, 1);

        for (int i = 1; i <= nargs; ++i)
            lua_pushvalue(ls, i);
        if (nargs > 0)
            lua_xmove(ls, co, static_cast<int>(nargs));

        lua_resume(co, ls, static_cast<int>(nargs));
    }
    lua_pop(ls, 1);

    return 0;
}

static int tracked_defer_connection(lua_State* ls)
{
    if (lua_gettop(ls) >= 1 && lua_istable(ls, 1))
        lua_remove(ls, 1);

    const auto nargs = lua_gettop(ls);

    lua_getglobal(ls, ("task"));
    lua_getfield(ls, -1, ("defer"));
    lua_remove(ls, -2);

    lua_pushvalue(ls, lua_upvalueindex(1));
    if (!lua_isfunction(ls, -1))
        return 0;

    lua_insert(ls, 1);
    lua_insert(ls, 1);

    if (lua_pcall(ls, nargs + 1, 1, 0) != LUA_OK)
        luaL_error(ls, ("Error in defer_connection: %s"), lua_tostring(ls, -1));

    return 1;
}

static int tracked_conn_disable(lua_State* L)
{
    auto* con = get_con_from_table(L, 1);
    if (!connection_proxy_live(con))
        return 0;
    conn_disable(L);
    lua_pushboolean(L, false);
    lua_setfield(L, 1, ("Enabled"));
    return 0;
}

static int tracked_conn_enable(lua_State* L)
{
    auto* con = get_con_from_table(L, 1);
    if (!connection_proxy_live(con))
        return 0;
    conn_enable(L);
    lua_pushboolean(L, con_enabled(con));
    lua_setfield(L, 1, ("Enabled"));
    return 0;
}

static int tracked_conn_disconnect(lua_State* L)
{
    auto* con = get_con_from_table(L, 1);
    if (!connection_proxy_live(con))
        return 0;
    conn_disconnect(L);
    lua_pushboolean(L, false);
    lua_setfield(L, 1, ("Enabled"));
    lua_pushboolean(L, false);
    lua_setfield(L, 1, ("LuaConnection"));
    return 0;
}

void PushTrackedConnections(lua_State* L, int signalIndex)
{
    std::lock_guard<std::recursive_mutex> sigLock(g_signalMutex);
    const uintptr_t identity = GetSignalIdentity(L, signalIndex);
    const uint64_t generation = Shared::StateGeneration.load();
    lua_newtable(L);
    int outputIndex = 1;

    const auto found = TrackedConnectionsBySignal.find(identity);
    if (found == TrackedConnectionsBySignal.end())
        return;
    for (const TrackedConnection& connection : found->second)
    {
        if (connection.Generation != generation)
            continue;
        if (connection.OwnerGlobal != L->global)
            continue;
        if (connection.WeakObject && get_weak_object_ptr(connection.Internal) != connection.WeakObject)
            continue;
        if (connection_is_disconnected(connection.Internal))
            continue;

        lua_newtable(L);
        auto* con = static_cast<connection_struct*>(lua_newuserdata(L, sizeof(connection_struct)));
        initialize_connection_proxy(con, connection.Internal);
        if (!con->IsValid)
        {
            lua_pop(L, 2);
            continue;
        }
        lua_pushlightuserdata(L, con);
        lua_setfield(L, -3, ("Object"));
        lua_pushvalue(L, -1);
        lua_setfield(L, -3, ("_UD"));
        lua_pop(L, 1);

        lua_pushboolean(L, con_enabled(con));
        lua_setfield(L, -2, ("Enabled"));
        lua_pushboolean(L, false);
        lua_setfield(L, -2, ("ForeignState"));
        lua_pushboolean(L, true);
        lua_setfield(L, -2, ("LuaConnection"));

        lua_getref(L, connection.FunctionRef);
        lua_setfield(L, -2, ("Function"));
        lua_getref(L, connection.ThreadRef);
        lua_setfield(L, -2, ("Thread"));

        lua_getref(L, connection.FunctionRef);
        lua_pushcclosure(L, tracked_fire_connection, ("Connection.Fire"), 1);
        lua_setfield(L, -2, ("Fire"));
        lua_getref(L, connection.FunctionRef);
        lua_pushcclosure(L, tracked_defer_connection, ("Connection.Defer"), 1);
        lua_setfield(L, -2, ("Defer"));

        lua_pushcfunction(L, tracked_conn_disable, ("Connection.Disable"));
        lua_setfield(L, -2, ("Disable"));
        lua_pushcfunction(L, tracked_conn_enable, ("Connection.Enable"));
        lua_setfield(L, -2, ("Enable"));
        lua_pushcfunction(L, tracked_conn_disconnect, ("Connection.Disconnect"));
        lua_setfield(L, -2, ("Disconnect"));

        lua_rawseti(L, -2, outputIndex++);
    }
}

void checkIsA(lua_State* L, const char* idk)
{
    lua_getfield(L, 1, ("IsA"));
    lua_pushvalue(L, 1);
    lua_pushstring(L, idk);
    lua_call(L, 2, 1);
}

int fireproximityprompt(lua_State* L)
{

    luaL_checktype(L, 1, LUA_TUSERDATA);

    lua_getglobal(L, ("typeof"));
    lua_pushvalue(L, 1);
    lua_call(L, 1, 1);
    const bool inst = (strcmp(lua_tolstring(L, -1, 0), ("Instance")) == 0);
    lua_pop(L, 1);

    if (!inst)
        luaL_argerror(L, 1, ("Expected an Instance"));

    lua_getfield(L, 1, ("IsA"));
    lua_pushvalue(L, 1);
    lua_pushstring(L, ("ProximityPrompt"));
    lua_call(L, 2, 1);
    const bool expected = lua_toboolean(L, -1);
    lua_pop(L, 1);

    if (!expected)
        luaL_argerror(L, 1, ("Expected a ProximityPrompt"));

    Roblox::FireProximityPrompt(*reinterpret_cast<std::uintptr_t*>(lua_touserdata(L, 1)));
    return 0;
}

int fireclickdetector(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TUSERDATA);
    const char* tn = luaL_typename(L, 1);
    if (!tn || strcmp(tn, "Instance") != 0)
        luaL_argerror(L, 1, ("Expected an Instance"));

    lua_getfield(L, 1, ("IsA"));
    lua_pushvalue(L, 1);
    lua_pushstring(L, ("ClickDetector"));
    lua_call(L, 2, 1);
    const bool isDetector = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);
    if (!isDetector)
        luaL_argerror(L, 1, ("Expected a ClickDetector"));

    auto FireDistance = luaL_optnumber(L, 2, 0);
    auto EventName = luaL_optstring(L, 3, ("MouseClick"));

    lua_getglobal(L, ("game"));
    lua_getfield(L, -1, ("GetService"));
    lua_insert(L, -2);
    lua_pushstring(L, ("Players"));
    if (lua_pcall(L, 2, 1, 0) != LUA_OK || !lua_isuserdata(L, -1))
        luaL_error(L, ("Failed to get Players service"));
    lua_getfield(L, -1, ("LocalPlayer"));
    if (!lua_isuserdata(L, -1))
        luaL_error(L, ("LocalPlayer is unavailable"));

    void* detector = *static_cast<void**>(lua_touserdata(L, 1));
    void* player = *static_cast<void**>(lua_touserdata(L, -1));
    if (!detector || !player)
        return 0;

    if (strcmp(EventName, ("MouseClick")) == 0)
    {
        Roblox::FireMouseClick(detector, static_cast<float>(FireDistance), player);
    }
    else if (strcmp(EventName, ("RightMouseClick")) == 0)
    {
        Roblox::FireRightMouseClick(detector, static_cast<float>(FireDistance), player);
    }
    else if (strcmp(EventName, ("MouseHoverEnter")) == 0)
    {
        Roblox::FireMouseHover(detector, player);
    }
    else if (strcmp(EventName, ("MouseHoverLeave")) == 0)
    {
        Roblox::FireMouseHoverLeave(detector, player);
    }
    else
    {
        luaL_argerror(L, 3, ("Invalid ClickDetector event name"));
    }

    return 0;
}

struct WalkResult
{
    uintptr_t connections[256];
    int count;
};

static WalkResult walk_connections_safe(uintptr_t sentinelBase)
{
    WalkResult result = {};
    result.count = 0;
    uintptr_t regionBase = 0;
    uintptr_t regionEnd = 0;
    __try
    {
        uintptr_t cur = *reinterpret_cast<uintptr_t*>(sentinelBase + ConnOffsets::Connection::next);
        while (cur && cur != sentinelBase && result.count < 256)
        {
            if (cur < regionBase || cur + ConnOffsets::Connection::next + sizeof(uintptr_t) > regionEnd)
            {
                MEMORY_BASIC_INFORMATION info{};
                if (!VirtualQuery(reinterpret_cast<void*>(cur), &info, sizeof(info)) || info.State != MEM_COMMIT ||
                    (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
                    break;
                regionBase = reinterpret_cast<uintptr_t>(info.BaseAddress);
                regionEnd = regionBase + info.RegionSize;
                if (cur + ConnOffsets::Connection::next + sizeof(uintptr_t) > regionEnd)
                    break;
            }

            result.connections[result.count++] = cur;
            cur = *reinterpret_cast<uintptr_t*>(cur + ConnOffsets::Connection::next);
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
    return result;
}

static uintptr_t resolve_signal_base(uintptr_t ud, int kind)
{
    uintptr_t a = 0, b = 0;
    switch (kind)
    {
    case 0:
        signal_safe_read(reinterpret_cast<void*>(ud), &a, sizeof(a));
        return a;
    case 1:
        signal_safe_read(reinterpret_cast<void*>(ud + 0x10), &a, sizeof(a));
        return a;
    case 2:
        signal_safe_read(reinterpret_cast<void*>(ud + 0x18), &a, sizeof(a));
        return a;
    case 3:
        signal_safe_read(reinterpret_cast<void*>(ud + 0x08), &a, sizeof(a));
        return a;
    case 4:
        signal_safe_read(reinterpret_cast<void*>(ud + 0x10), &a, sizeof(a));
        if (a)
            signal_safe_read(reinterpret_cast<void*>(a), &b, sizeof(b));
        return b;
    case 5:
        signal_safe_read(reinterpret_cast<void*>(ud), &a, sizeof(a));
        if (a)
            signal_safe_read(reinterpret_cast<void*>(a + 0x08), &b, sizeof(b));
        return b;
    case 6:
        signal_safe_read(reinterpret_cast<void*>(ud), &a, sizeof(a));
        if (a)
            signal_safe_read(reinterpret_cast<void*>(a + 0x10), &b, sizeof(b));
        return b;
    case 7:
        signal_safe_read(reinterpret_cast<void*>(ud + 0x10), &a, sizeof(a));
        if (a)
            signal_safe_read(reinterpret_cast<void*>(a + 0x08), &b, sizeof(b));
        return b;
    case 8:
        signal_safe_read(reinterpret_cast<void*>(ud + 0x10), &a, sizeof(a));
        if (a)
            signal_safe_read(reinterpret_cast<void*>(a + 0x10), &b, sizeof(b));
        return b;
    }
    return 0;
}

static WalkResult walk_connections_fast(uintptr_t head)
{
    WalkResult result = {};
    result.count = 0;
    uintptr_t regionBase = 0;
    uintptr_t regionEnd = 0;
    __try
    {
        uintptr_t cur = head;
        while (cur && result.count < 256)
        {
            if (cur < regionBase || cur + ConnOffsets::Connection::next + sizeof(uintptr_t) > regionEnd)
            {
                MEMORY_BASIC_INFORMATION mbi{};
                if (!VirtualQuery(reinterpret_cast<void*>(cur), &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT ||
                    (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
                    break;
                regionBase = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
                regionEnd = regionBase + mbi.RegionSize;
                if (cur + ConnOffsets::Connection::next + sizeof(uintptr_t) > regionEnd)
                    break;
            }
            result.connections[result.count++] = cur;
            cur = *reinterpret_cast<uintptr_t*>(cur + ConnOffsets::Connection::next);
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
    return result;
}

struct SignalHeadLocation
{
    int baseKind = -1;
    uintptr_t offset = 0;
    int attempts = 0;
    bool valid = false;
};
static const int kSignalBaseKinds = 9;
static const int kMaxCalibrationAttempts = 4;
inline SignalHeadLocation g_signalHead;

struct HeadCandidate
{
    int kind;
    uintptr_t offset;
};

static int collect_head_candidates(uintptr_t ud, uintptr_t sentinelBase, HeadCandidate* out, int maxOut)
{
    int count = 0;
    for (int kind = 0; kind < kSignalBaseKinds && count < maxOut; kind++)
    {
        const uintptr_t base = resolve_signal_base(ud, kind);
        if (!base)
            continue;
        for (uintptr_t off = 0; off < 0x200 && count < maxOut; off += sizeof(uintptr_t))
        {
            uintptr_t value = 0;
            if (!signal_safe_read(reinterpret_cast<void*>(base + off), &value, sizeof(value)))
                break;
            if (value == sentinelBase)
                out[count++] = {kind, off};
        }
    }
    return count;
}

static void finalize_head_calibration(uintptr_t ud, const HeadCandidate* candidates, int candidateCount,
                                      uintptr_t prevHead, int walkedCount)
{
    int verified = 0;
    int verifiedKind = -1;
    uintptr_t verifiedOffset = 0;
    for (int i = 0; i < candidateCount; i++)
    {
        const uintptr_t base = resolve_signal_base(ud, candidates[i].kind);
        if (!base)
            continue;
        uintptr_t slot = 0;
        if (!signal_safe_read(reinterpret_cast<void*>(base + candidates[i].offset), &slot, sizeof(slot)))
            continue;
        if (slot != prevHead)
            continue;
        if (walk_connections_fast(slot).count != walkedCount)
            continue;
        if (verified == 0)
        {
            verifiedKind = candidates[i].kind;
            verifiedOffset = candidates[i].offset;
        }
        verified++;
    }
    if (verified >= 1)
    {
        g_signalHead.baseKind = verifiedKind;
        g_signalHead.offset = verifiedOffset;
        g_signalHead.valid = true;
    }
}

// SEH-safe walker: only POD types inside __try
struct SehWalkOutput
{
    WalkResult walked;
    bool ok;
};

static __declspec(noinline) SehWalkOutput seh_walk_fast(lua_State* L)
{
    SehWalkOutput out{};
    out.ok = false;
    __try
    {
        if (g_signalHead.valid)
        {
            const uintptr_t ud = reinterpret_cast<uintptr_t>(lua_touserdata(L, 1));
            const uintptr_t base = resolve_signal_base(ud, g_signalHead.baseKind);
            uintptr_t head = 0;
            if (base && signal_safe_read(reinterpret_cast<void*>(base + g_signalHead.offset), &head, sizeof(head)) &&
                (!head || IsPtrValid(head)))
            {
                out.walked = walk_connections_fast(head);
                out.ok = true;
            }
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        out.ok = false;
    }
    return out;
}

static __declspec(noinline) SehWalkOutput seh_walk_safe(lua_State* L, uintptr_t sentinelUD)
{
    SehWalkOutput out{};
    out.ok = false;
    __try
    {
        std::uintptr_t sentinelBase = 0;
        signal_safe_read(reinterpret_cast<const void*>(sentinelUD), &sentinelBase, sizeof(sentinelBase));
        if (sentinelBase && IsPtrValid(sentinelBase))
        {
            out.walked = walk_connections_safe(sentinelBase);
            out.ok = true;
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        out.ok = false;
    }
    return out;
}

int getconnectionsV2(lua_State* L)
{
    std::lock_guard<std::recursive_mutex> sigLock(g_signalMutex);
    luaL_checktype(L, 1, LUA_TUSERDATA);

    const char* typeName = luaL_typename(L, 1);
    if (strcmp(typeName, ("RBXScriptSignal")) != 0)
        luaL_typeerror(L, 1, ("RBXScriptSignal"));

    g_slot_sweep_failed.clear();

    const uint64_t generation = Shared::StateGeneration.load();

    SehWalkOutput walkResult = seh_walk_fast(L);

    if (!walkResult.ok)
    {
        lua_getfield(L, 1, ("Connect"));
        lua_pushvalue(L, 1);
        lua_pushcfunction(L, conn_noop, ("getconn_stub"));

        if (lua_pcall(L, 2, 1, 0) != 0)
        {
            lua_pop(L, 1);
            lua_newtable(L);
            return 1;
        }

        const auto sentinelUD = lua_touserdata(L, -1);
        if (!sentinelUD)
        {
            lua_pop(L, 1);
            PushTrackedConnections(L, 1);
            return 1;
        }

        SehWalkOutput safeResult = seh_walk_safe(L, reinterpret_cast<uintptr_t>(sentinelUD));
        if (!safeResult.ok)
        {
            lua_getfield(L, -1, ("Disconnect"));
            lua_insert(L, -2);
            lua_pcall(L, 1, 0, 0);
            PushTrackedConnections(L, 1);
            return 1;
        }
        walkResult = safeResult;

        const bool canCalibrate = !g_signalHead.valid && g_signalHead.attempts < kMaxCalibrationAttempts;
        uintptr_t prevHead = 0;
        HeadCandidate candidates[16];
        int candidateCount = 0;

        std::uintptr_t sentinelBase = 0;
        signal_safe_read(sentinelUD, &sentinelBase, sizeof(sentinelBase));

        if (canCalibrate && sentinelBase)
        {
            g_signalHead.attempts++;
            signal_safe_read(reinterpret_cast<void*>(sentinelBase + ConnOffsets::Connection::next), &prevHead,
                             sizeof(prevHead));
            candidateCount = collect_head_candidates(reinterpret_cast<uintptr_t>(lua_touserdata(L, 1)), sentinelBase,
                                                     candidates, 16);
        }

        lua_getfield(L, -1, ("Disconnect"));
        lua_insert(L, -2);
        lua_pcall(L, 1, 0, 0);

        if (canCalibrate && candidateCount > 0)
        {
            finalize_head_calibration(reinterpret_cast<uintptr_t>(lua_touserdata(L, 1)), candidates, candidateCount,
                                      prevHead, walkResult.walked.count);
        }
    }

    std::uintptr_t headSlotAddr = 0;
    if (g_signalHead.valid)
    {
        const uintptr_t headBase =
            resolve_signal_base(reinterpret_cast<uintptr_t>(lua_touserdata(L, 1)), g_signalHead.baseKind);
        if (headBase)
            headSlotAddr = headBase + g_signalHead.offset;
    }

    lua_createtable(L, walkResult.walked.count, 0);
    int count = 1;

    for (int i = 0; i < walkResult.walked.count; i++)
    {
        const uintptr_t signal = walkResult.walked.connections[i];
        const bool isOnce = connection_once_state(signal);
        const bool isDisc = !isOnce && connection_is_disconnected(signal);
        if (isOnce || isDisc)
        {
            if (walkResult.walked.count <= 4)
            {
                LOGF("Signals", "getconnectionsV2 skip node=0x%llx once=%d disc=%d",
                     static_cast<unsigned long long>(signal), isOnce ? 1 : 0, isDisc ? 1 : 0);
            }
            continue;
        }

        if (!push_connection_mt_safe(L, signal))
            continue;

        if (walkResult.walked.count <= 4)
        {
            auto* pushedCon = get_con_from_table(L, -1);
            lua_rawgetfield(L, -1, ("_FN"));
            const int fnType = lua_type(L, -1);
            lua_pop(L, 1);
            LOGF("Signals", "getconnectionsV2 push node=0x%llx idx=%d valid=%d foreign=%d fnType=%d",
                 static_cast<unsigned long long>(signal), count, pushedCon && pushedCon->IsValid ? 1 : 0,
                 pushedCon && pushedCon->ForeignState ? 1 : 0, fnType);
        }

        if (headSlotAddr)
        {
            if (auto* con = get_con_from_table(L, -1))
                con->headSlotAddr = headSlotAddr;
        }

        const auto tracked = TrackedConnectionsByConn.find(signal);
        if (tracked != TrackedConnectionsByConn.end() && tracked->second.Generation == generation &&
            tracked->second.OwnerGlobal == L->global)
        {
            lua_pushnumber(L, tracked->second.FunctionRef);
            lua_rawsetfield(L, -2, ("_TFR"));
            lua_pushnumber(L, tracked->second.ThreadRef);
            lua_rawsetfield(L, -2, ("_TTR"));
        }

        lua_rawseti(L, -2, count++);
    }

    if (count == 1)
    {
        lua_pop(L, 1);
        PushTrackedConnections(L, 1);
    }

    return 1;
}

static WalkResult find_list_reaching_sentinel(uintptr_t signalUd, uintptr_t sentinel)
{
    WalkResult out = {};
    out.count = 0;
    if (!signalUd || !sentinel)
        return out;

    for (int kind = 0; kind < kSignalBaseKinds; ++kind)
    {
        const uintptr_t base = resolve_signal_base(signalUd, kind);
        if (!base)
            continue;
        for (uintptr_t off = 0; off < 0x200; off += sizeof(uintptr_t))
        {
            uintptr_t head = 0;
            if (!signal_safe_read(reinterpret_cast<void*>(base + off), &head, sizeof(head)))
                break;
            if (!head || !IsPtrValid(head) || head == sentinel)
                continue;

            WalkResult candidate = walk_connections_fast(head);
            bool sawSentinel = false;
            for (int i = 0; i < candidate.count; ++i)
            {
                if (candidate.connections[i] == sentinel)
                {
                    sawSentinel = true;
                    break;
                }
            }
            if (sawSentinel)
            {
                for (int i = 0; i < candidate.count && out.count < 256; ++i)
                {
                    if (candidate.connections[i] != sentinel)
                        out.connections[out.count++] = candidate.connections[i];
                }
                if (out.count > 0)
                    return out;
            }
        }
    }
    return out;
}

int getconnections(lua_State* L)
{
    std::lock_guard<std::recursive_mutex> sigLock(g_signalMutex);
    luaL_checktype(L, 1, LUA_TUSERDATA);
    if (strcmp(luaL_typename(L, 1), ("RBXScriptSignal")) != 0)
        luaL_typeerror(L, 1, ("RBXScriptSignal"));

    g_slot_sweep_failed.clear();

    const uint64_t generation = Shared::StateGeneration.load();

    lua_getfield(L, 1, ("Connect"));
    if (!lua_isfunction(L, -1))
    {
        lua_pop(L, 1);
        luaL_error(L, ("Signal does not have 'Connect' method"));
    }

    lua_pushvalue(L, 1);
    lua_pushcfunction(L, conn_noop, ("getconnections_sentinel"));
    if (lua_pcall(L, 2, 1, 0) != LUA_OK)
    {
        const char* err = lua_tostring(L, -1);
        luaL_error(L, ("%s"), err ? err : ("Connect failed"));
    }

    void* ud = lua_touserdata(L, -1);
    if (!ud)
    {
        lua_pop(L, 1);
        luaL_error(L, ("Connect did not return a valid connection object"));
    }

    uintptr_t sentinel = 0;
    if (lua_type(L, -1) == LUA_TLIGHTUSERDATA)
        sentinel = reinterpret_cast<uintptr_t>(ud);
    else
        signal_safe_read(ud, &sentinel, sizeof(sentinel));

    if (!sentinel)
    {
        lua_getfield(L, -1, ("Disconnect"));
        if (lua_isfunction(L, -1))
        {
            lua_pushvalue(L, -2);
            lua_pcall(L, 1, 0, 0);
        }
        else
        {
            lua_pop(L, 2);
        }
        lua_newtable(L);
        return 1;
    }

    WalkResult walked = walk_connections_safe(sentinel);
    if (walked.count == 0)
    {
        walked = find_list_reaching_sentinel(reinterpret_cast<uintptr_t>(lua_touserdata(L, 1)), sentinel);
        if (walked.count == 0 && lua_type(L, -1) != LUA_TLIGHTUSERDATA && lua_objlen(L, -1) >= 24)
        {
            for (const uintptr_t udOff : {uintptr_t{0x08}, uintptr_t{0x10}})
            {
                uintptr_t altSentinel = 0;
                if (signal_safe_read(reinterpret_cast<uint8_t*>(ud) + udOff, &altSentinel, sizeof(altSentinel)) &&
                    altSentinel && IsPtrValid(altSentinel))
                {
                    walked = walk_connections_safe(altSentinel);
                    if (walked.count == 0)
                        walked =
                            find_list_reaching_sentinel(reinterpret_cast<uintptr_t>(lua_touserdata(L, 1)), altSentinel);
                    if (walked.count > 0)
                        break;
                }
            }
        }
    }

    lua_getfield(L, -1, ("Disconnect"));
    if (lua_isfunction(L, -1))
    {
        lua_insert(L, -2);
        if (lua_pcall(L, 1, 0, 0) != LUA_OK)
            lua_pop(L, 1);
    }
    else
    {
        lua_pop(L, 2);
    }

    lua_createtable(L, walked.count, 0);
    int index = 1;
    for (int i = 0; i < walked.count; ++i)
    {
        const uintptr_t node = walked.connections[i];
        if (!node)
            continue;

        if (!push_connection_mt_safe(L, node))
            continue;

        lua_rawseti(L, -2, index++);
    }

    return 1;
}

static bool is_foreign_state(lua_State* source, lua_State* target)
{
    if (!source || !target)
        return false;

    global_State* sourceGlobal = nullptr;
    global_State* targetGlobal = nullptr;
    return signal_safe_read(&source->global, &sourceGlobal, sizeof(sourceGlobal)) &&
           signal_safe_read(&target->global, &targetGlobal, sizeof(targetGlobal)) && sourceGlobal && targetGlobal &&
           sourceGlobal != targetGlobal;
}

// BindableEvent signals are backed by an owning Instance whose native Fire
// method dispatches to every engine connection, including connections owned by
// Actor/secondary Luau states. Executing a foreign Actor closure/thread through
// the module's linked Luau VM is unsafe (different VM/bytecode state) and
// crashes the client, so use the engine path whenever it is available.
static bool try_fire_bindable_event_native(lua_State* L, int signalIndex, int argCount)
{
    if (!L || !lua_isuserdata(L, signalIndex) || argCount < 1)
        return false;
    if (strcmp(luaL_typename(L, signalIndex), ("RBXScriptSignal")) != 0)
        return false;

    void* ud = lua_touserdata(L, signalIndex);
    if (!ud || lua_objlen(L, signalIndex) < sizeof(uintptr_t))
        return false;

    uintptr_t signalObject = 0;
    if (!signal_safe_read(ud, &signalObject, sizeof(signalObject)) || !signalObject || !IsPtrValid(signalObject))
        return false;

    uintptr_t owningInstance = 0;
    if (!signal_safe_read(reinterpret_cast<void*>(signalObject + ClientOffsets::RemoteEvent::OwningInstance),
                          &owningInstance, sizeof(owningInstance)) ||
        !owningInstance || !IsPtrValid(owningInstance))
        return false;

    char className[128]{};
    if (!read_instance_class_name(owningInstance, className, sizeof(className)) ||
        strcmp(className, "BindableEvent") != 0)
        return false;

    const int top = lua_gettop(L);
    // InstanceBridge::Push takes a shared_ptr slot (raw pointer + control block);
    // a null control block yields a non-owning wrapper safe for this call.
    InstanceSharedPtrSlot owningSlot{reinterpret_cast<void*>(owningInstance), nullptr};
    Roblox::PushInstance(L, &owningSlot);
    if (!lua_isuserdata(L, -1))
    {
        lua_settop(L, top);
        return false;
    }

    lua_getfield(L, -1, ("Fire"));
    if (!lua_isfunction(L, -1))
    {
        lua_settop(L, top);
        return false;
    }

    lua_pushvalue(L, -2); // self
    for (int i = 2; i <= argCount; ++i)
        lua_pushvalue(L, i);

    const int status = lua_pcall(L, argCount, 0, 0);
    if (status != LUA_OK)
    {
        const char* error = lua_tostring(L, -1);
        LOGF("Signals", "BindableEvent:Fire failed: %s", error ? error : "unknown error");
    }
    lua_settop(L, top);
    return true;
}

static int firesignal_impl(lua_State* L, bool respectEnabled)
{
    std::lock_guard<std::recursive_mutex> sigLock(g_signalMutex);
    luaL_checktype(L, 1, LUA_TUSERDATA);
    if (strcmp(luaL_typename(L, 1), ("RBXScriptSignal")) != 0)
        luaL_typeerror(L, 1, ("RBXScriptSignal"));

    const int argCount = lua_gettop(L);

    getconnections(L);
    const int conns_idx = lua_gettop(L);

    if (!lua_istable(L, conns_idx))
    {
        lua_pop(L, 1);
        try_fire_bindable_event_native(L, 1, argCount);
        return 0;
    }

    int fired = 0;
    bool sawForeignState = false;
    lua_pushnil(L);
    while (lua_next(L, conns_idx))
    {
        auto* con = lua_istable(L, -1) ? get_con_from_table(L, -1) : nullptr;
        if (con && con->connection && !connection_proxy_live(con))
        {
            lua_pop(L, 1);
            continue;
        }
        if (respectEnabled && con && con->connection && !con_enabled(con))
        {
            lua_pop(L, 1);
            continue;
        }
        if (con && con->connection)
        {
            const uintptr_t weakRef = get_weak_object_ptr(con->connection);
            lua_State* owner = weakRef ? get_connection_thread(weakRef) : nullptr;
            if (owner && is_foreign_state(L, owner))
            {
                if (dispatch_foreign_connection(L, con, owner, 2, argCount - 1, false))
                    fired++;
                else
                    sawForeignState = true;
                lua_pop(L, 1);
                continue;
            }

            Closure* function = weakRef ? get_connection_function(weakRef, L, con->connection) : nullptr;
            if (!function)
            {
                lua_State* waiting = get_wait_thread(con->connection);
                if (waiting && waiting != L && lua_status(waiting) == LUA_YIELD)
                {
                    if (is_foreign_state(L, waiting))
                    {
                        if (dispatch_foreign_connection(L, con, waiting, 2, argCount - 1, false))
                            fired++;
                        else
                            sawForeignState = true;
                        lua_pop(L, 1);
                        continue;
                    }

                    set_enabled(con, 0);
                    con->IsValid = false;
                    setthvalue(L, L->top, waiting);
                    incr_top(L);
                    spawn_signal_callback(L, -1, 2, argCount - 1);
                    lua_pop(L, 1);
                    g_fired_connections.insert(con->connection);
                    fired++;
                    lua_pop(L, 1);
                    continue;
                }
            }
        }

        lua_getfield(L, -1, ("Function"));
        bool hasFunction = !lua_isnil(L, -1) && lua_isfunction(L, -1);
        lua_pop(L, 1);

        if (hasFunction)
        {
            lua_getfield(L, -1, ("Fire"));
            if (lua_isfunction(L, -1))
            {
                lua_pushvalue(L, -2);
                for (int i = 2; i <= argCount; i++)
                    lua_pushvalue(L, i);
                if (lua_pcall(L, argCount, 0, 0) != LUA_OK)
                    lua_pop(L, 1);
                else
                    fired++;
            }
            else
            {
                lua_pop(L, 1);
            }
        }
        else
        {
            lua_getfield(L, -1, ("Thread"));
            if (lua_isthread(L, -1))
            {
                lua_State* co = lua_tothread(L, -1);
                if (co && co != L && lua_status(co) == LUA_YIELD)
                {
                    lua_rawcheckstack(co, argCount);
                    for (int i = 2; i <= argCount; i++)
                    {
                        lua_pushvalue(L, i);
                        lua_xmove(L, co, 1);
                    }
                    lua_resume(co, L, argCount - 1);
                    if (con && con->connection)
                    {
                        set_enabled(con, 0);
                        con->IsValid = false;
                        g_fired_connections.insert(con->connection);
                    }
                    fired++;
                }
            }
            lua_pop(L, 1);
        }
        lua_pop(L, 1);
    }

    lua_pop(L, 1);
    if (fired == 0 || sawForeignState)
        try_fire_bindable_event_native(L, 1, argCount);
    return 0;
}

int firesignal(lua_State* L)
{
    return firesignal_impl(L, false);
}

int getconnection(lua_State* L)
{

    luaL_checktype(L, 1, LUA_TUSERDATA);
    const int index = luaL_checkinteger(L, 2);
    if (index < 1)
    {
        lua_pushnil(L);
        return 1;
    }

    getconnections(L);
    lua_rawgeti(L, -1, index);
    lua_remove(L, -2);
    return 1;
}

int setproximitypromptduration(lua_State* L)
{

    if (!lua_isuserdata(L, 1) || !lua_isnumber(L, 2))
        return 0;

    lua_getfield(L, 1, ("ClassName"));
    const char* cn = lua_isstring(L, -1) ? lua_tostring(L, -1) : nullptr;
    lua_pop(L, 1);

    if (!cn || strcmp(cn, ("ProximityPrompt")) != 0)
        return 0;

    double duration = lua_tonumber(L, 2);
    lua_pushnumber(L, duration);
    lua_setfield(L, 1, ("HoldDuration"));

    return 0;
}

int getproximitypromptduration(lua_State* L)
{

    if (!lua_isuserdata(L, 1))
    {
        lua_pushnumber(L, 0);
        return 1;
    }

    lua_getfield(L, 1, ("ClassName"));
    const char* cn = lua_isstring(L, -1) ? lua_tostring(L, -1) : nullptr;
    lua_pop(L, 1);

    if (!cn || strcmp(cn, ("ProximityPrompt")) != 0)
    {
        lua_pushnumber(L, 0);
        return 1;
    }

    lua_getfield(L, 1, ("HoldDuration"));
    if (!lua_isnumber(L, -1))
    {
        lua_pop(L, 1);
        lua_pushnumber(L, 0);
        return 1;
    }

    return 1;
}

namespace Roadblocks
{
struct YieldState
{
    uintptr_t State;
    uintptr_t TimeUsed;
    uintptr_t Useless;
};

struct YieldingLuaThread
{
    char Pad0[0x28];
    lua_State* L;
};

enum class GameLoadedState : int32_t
{
    Uninitialized = 0,
    Loading = 15,
    Loaded = 31,
};

enum MessageType
{
    Output = 0,
    Info = 1,
    Warning = 2,
    Error = 3
};

struct TypeHolder
{
    void (*construct)(const char*, char*);
    void (*moveConstruct)(char*, char*);
    void (*destruct)(char*);
};

struct RobloxType
{
    uintptr_t* virtualTable;
    std::string* name;
    uintptr_t paddingZero[4];
    int typeIdentifier;
    uintptr_t paddingOne[2];
};

struct Variant
{
    struct Storage
    {
        const TypeHolder* holder;
        const char data[64];
    };

    const RobloxType* type;
    Storage value;
};

enum class EventTargetInclusion : int32_t
{
    OnlyTarget = 0,
    ExcludeTarget = 1
};

inline constexpr auto only_target = EventTargetInclusion::OnlyTarget;

struct SystemAddress
{
    struct PeerIdentifier
    {
        unsigned int peerIdentifier;
    };

    PeerIdentifier remoteIdentifier;
};

struct RemoteEventInvocationTargetOptions
{
    const SystemAddress* target;
    EventTargetInclusion isExcludeTarget;
};
} // namespace Roadblocks

inline bool IsPointerValid(const void* ptr, size_t size = 1)
{
    if (!ptr)
        return false;
    MEMORY_BASIC_INFORMATION buffer{};
    SIZE_T read = VirtualQuery(ptr, &buffer, sizeof(buffer));
    if (read != sizeof(buffer))
        return false;
    if (buffer.State != MEM_COMMIT)
        return false;
    if ((buffer.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0)
        return false;
    const DWORD valid_prot = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                             PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    if ((buffer.Protect & valid_prot) == 0)
        return false;
    const uintptr_t region_start = reinterpret_cast<uintptr_t>(buffer.BaseAddress);
    const uintptr_t region_end = region_start + buffer.RegionSize;
    const uintptr_t ptr_value = reinterpret_cast<uintptr_t>(ptr);
    return ptr_value >= region_start && ptr_value + size <= region_end;
}

inline bool IsPointerValid(uintptr_t address, size_t size = 1)
{
    return IsPointerValid(reinterpret_cast<const void*>(address), size);
}

// Defined further down; replicatesignal needs them before their bodies.
static bool read_instance_class_name(uintptr_t instance, char* out, size_t outSize);
static bool IsReplicableClass(const char* className);

int replicatesignal(lua_State* luaState)
{

    luaL_checktype(luaState, 1, LUA_TUSERDATA);

    if (strcmp(luaL_typename(luaState, 1), ("RBXScriptSignal")) != 0)
        luaL_typeerror(luaState, 1, ("RBXScriptSignal"));

    {
        // Only the whitelisted classes can be raised from the client; anything
        // else (workspace.ChildAdded, a part's Touched) must raise instead.
        const uintptr_t probeEvent = *static_cast<uintptr_t*>(lua_touserdata(luaState, 1));
        uintptr_t probeOwner = 0;
        char probeClass[128] = {};
        if (!probeEvent || !IsPointerValid(probeEvent) ||
            !signal_safe_read(reinterpret_cast<void*>(probeEvent + ClientOffsets::RemoteEvent::OwningInstance),
                              &probeOwner, sizeof(probeOwner)) ||
            !probeOwner || !IsPointerValid(probeOwner) ||
            !read_instance_class_name(probeOwner, probeClass, sizeof(probeClass)))
            luaL_error(luaState, ("signal cannot be replicated"));

        if (!IsReplicableClass(probeClass))
        {
            LOGF("Signals", "replicatesignal rejected class='%s'", probeClass);
            luaL_error(luaState, ("signal cannot be replicated"));
        }
    }

    const uintptr_t eventInstance = *static_cast<uintptr_t*>(lua_touserdata(luaState, 1));
    const uintptr_t descriptor = *reinterpret_cast<uintptr_t*>(eventInstance);
    const uintptr_t signature =
        *reinterpret_cast<uintptr_t*>(descriptor + ClientOffsets::RemoteEvent::SignatureFromDescriptor);
    uintptr_t signatureEnd = 0;
    signal_safe_read(reinterpret_cast<void*>(descriptor + ClientOffsets::RemoteEvent::SignatureFromDescriptor + 0x8),
                     &signatureEnd, sizeof(signatureEnd));

    std::vector<Roadblocks::RobloxType*> parameterTypes;

    if (signature && signatureEnd > signature)
    {
        for (uintptr_t current = signature + ClientOffsets::RemoteEvent::SignatureTypesStart;
             current < signatureEnd && parameterTypes.size() < 64;
             current += ClientOffsets::RemoteEvent::SignatureTypeStride)
        {
            if (!IsPointerValid(reinterpret_cast<uintptr_t*>(current)))
                break;

            uintptr_t typePtr = *reinterpret_cast<uintptr_t*>(current);

            if (!typePtr || !IsPointerValid(reinterpret_cast<uintptr_t*>(typePtr)))
                break;

            parameterTypes.push_back(reinterpret_cast<Roadblocks::RobloxType*>(typePtr));
        }
    }

    const int providedArgs = lua_gettop(luaState) - 1;
    if (providedArgs < static_cast<int>(parameterTypes.size()))
        luaL_error(luaState, ("missing argument #%d to 'replicatesignal'"), providedArgs + 1);

    if (lua_gettop(luaState) > static_cast<int>(parameterTypes.size() + 1))
        lua_settop(luaState, static_cast<int>(parameterTypes.size() + 1));

    std::vector<Roadblocks::Variant> argumentValues;
    argumentValues.reserve(parameterTypes.size());

    int currentArg = 2;

    for (const auto* engineType : parameterTypes)
    {
        Roadblocks::Variant value{};
        Roblox::CastArgs(luaState, currentArg, &value, true, 0);

        if (!value.type || value.type->typeIdentifier != engineType->typeIdentifier)
        {
            switch (engineType->typeIdentifier)
            {
            case 2:
                if (!lua_isnumber(luaState, currentArg))
                    luaL_typeerror(luaState, currentArg, ("number"));
                value.type = engineType;
                *reinterpret_cast<int32_t*>(const_cast<char*>(value.value.data)) =
                    static_cast<int32_t>(lua_tonumber(luaState, currentArg));
                break;
            case 3:
                if (!lua_isnumber(luaState, currentArg))
                    luaL_typeerror(luaState, currentArg, ("number"));
                value.type = engineType;
                *reinterpret_cast<int64_t*>(const_cast<char*>(value.value.data)) =
                    llround(lua_tonumber(luaState, currentArg));
                break;
            case 4:
                if (!lua_isnumber(luaState, currentArg))
                    luaL_typeerror(luaState, currentArg, ("number"));
                value.type = engineType;
                *reinterpret_cast<float*>(const_cast<char*>(value.value.data)) =
                    static_cast<float>(lua_tonumber(luaState, currentArg));
                break;
            default:
                luaL_argerror(luaState, currentArg, ("invalid argument type"));
                break;
            }
        }

        argumentValues.push_back(value);
        ++currentArg;
    }

    Roadblocks::RemoteEventInvocationTargetOptions options{};
    options.target = nullptr;
    options.isExcludeTarget = Roadblocks::EventTargetInclusion::OnlyTarget;

    uintptr_t owningInstance = 0;
    uintptr_t owningVTable = 0;
    uintptr_t raisePtr = 0;
    if (!IsPointerValid(eventInstance) ||
        !signal_safe_read(reinterpret_cast<void*>(eventInstance + 0x18), &owningInstance, sizeof(owningInstance)) ||
        !IsPointerValid(owningInstance) ||
        !signal_safe_read(reinterpret_cast<void*>(owningInstance), &owningVTable, sizeof(owningVTable)) ||
        !IsPointerValid(owningVTable + 0x18) ||
        !signal_safe_read(reinterpret_cast<void*>(owningVTable + 0x18), &raisePtr, sizeof(raisePtr)) || !raisePtr)
        luaL_error(luaState, ("signal could not be raised"));

    const auto raiseEventInvocation =
        reinterpret_cast<void (*)(uintptr_t*, uintptr_t*, std::vector<Roadblocks::Variant>*,
                                  Roadblocks::RemoteEventInvocationTargetOptions*)>(raisePtr);

    raiseEventInvocation(reinterpret_cast<uintptr_t*>(owningInstance), reinterpret_cast<uintptr_t*>(descriptor),
                         &argumentValues, &options);

    return 0;
}

static void dispatch_touch_signal(lua_State* L, int ownerIndex, int otherIndex, const char* signalName)
{
    ownerIndex = lua_absindex(L, ownerIndex);
    otherIndex = lua_absindex(L, otherIndex);

    const int originalTop = lua_gettop(L);

    lua_getfield(L, ownerIndex, signalName);
    if (lua_isnil(L, -1))
    {
        lua_settop(L, originalTop);
        return;
    }

    // signal is now at top of L; push other instance as arg
    lua_pushvalue(L, otherIndex);

    // Stack: [... signal, other] ÔÇö firesignal(L) expects L[1]=signal, L[2..]=args
    // We need to call firesignal with signal at index (originalTop+1)
    // Temporarily set base so index 1 = signal
    lua_State* co = lua_newthread(L);
    lua_pushvalue(L, originalTop + 1); // signal
    lua_xmove(L, co, 1);
    lua_pushvalue(L, originalTop + 2); // other instance
    lua_xmove(L, co, 1);
    lua_settop(L, originalTop);

    firesignal(co);
}

int firetouchinterest(lua_State* LS)
{
    luaL_checktype(LS, 1, LUA_TUSERDATA);
    luaL_checktype(LS, 2, LUA_TUSERDATA);

    auto checkBasePart = [LS](int idx)
    {
        const char* tn = luaL_typename(LS, idx);
        if (!tn || strcmp(tn, "Instance") != 0)
            luaL_argerror(LS, idx, ("Expected an Instance"));
        lua_getfield(LS, idx, ("IsA"));
        lua_pushvalue(LS, idx);
        lua_pushstring(LS, ("BasePart"));
        lua_call(LS, 2, 1);
        const bool ok = lua_toboolean(LS, -1) != 0;
        lua_pop(LS, 1);
        if (!ok)
            luaL_argerror(LS, idx, ("Expected a BasePart"));
    };
    checkBasePart(1);
    checkBasePart(2);

    uintptr_t BasePart = *reinterpret_cast<uintptr_t*>(lua_touserdata(LS, 1));
    uintptr_t BasePartTouch = *reinterpret_cast<uintptr_t*>(lua_touserdata(LS, 2));

    static std::mutex s_touchMutex;
    static std::unordered_set<uint64_t> s_activeTouches;
    const uint64_t pairKey =
        (BasePart < BasePartTouch)
            ? (static_cast<uint64_t>(BasePart) ^ (static_cast<uint64_t>(BasePartTouch) * 0x9e3779b97f4a7c15ULL))
            : (static_cast<uint64_t>(BasePartTouch) ^ (static_cast<uint64_t>(BasePart) * 0x9e3779b97f4a7c15ULL));

    int Toggle = 0;
    if (lua_isboolean(LS, 3))
    {
        Toggle = lua_toboolean(LS, 3) ? 1 : 0;
        std::lock_guard<std::mutex> lock(s_touchMutex);
        if (Toggle == 0)
            s_activeTouches.insert(pairKey);
        else
            s_activeTouches.erase(pairKey);
    }
    else if (lua_isnumber(LS, 3))
    {
        Toggle = (int)lua_tonumber(LS, 3);
        std::lock_guard<std::mutex> lock(s_touchMutex);
        if (Toggle == 0)
            s_activeTouches.insert(pairKey);
        else
            s_activeTouches.erase(pairKey);
    }
    else if (lua_isnoneornil(LS, 3))
    {
        Toggle = 0;
        std::lock_guard<std::mutex> lock(s_touchMutex);
        s_activeTouches.insert(pairKey);
    }

    const char* sigName = Toggle == 0 ? ("Touched") : ("TouchEnded");
    bool firedViaEngine = false;
    if (BasePart && BasePartTouch)
    {
        uintptr_t Touch1 = 0;
        uintptr_t Touch2 = 0;
        signal_safe_read(reinterpret_cast<void*>(BasePart + ClientOffsets::BasePart::Primitive), &Touch1,
                         sizeof(Touch1));
        signal_safe_read(reinterpret_cast<void*>(BasePartTouch + ClientOffsets::BasePart::Primitive), &Touch2,
                         sizeof(Touch2));

        if (Touch1 && Touch2)
        {
            uintptr_t Overlap = 0;
            signal_safe_read(reinterpret_cast<void*>(Touch1 + ClientOffsets::BasePart::PrimitiveStructure::Overlap),
                             &Overlap, sizeof(Overlap));
            if (Overlap)
            {
                // The engine fires Touched synchronously but delivers
                // TouchEnded on the next scheduler tick. Dispatching the
                // fallback signals here too would fire every event twice, so
                // only use the Lua-side fallback when the native call cannot
                // be issued at all (missing world/overlap).
                Roblox::FireTouchInterest(Overlap, Touch1, Touch2, Toggle != 0, true);
                firedViaEngine = true;
            }
        }
    }

    if (!firedViaEngine)
    {
        dispatch_touch_signal(LS, 1, 2, sigName);
        dispatch_touch_signal(LS, 2, 1, sigName);
    }

    return 0;
}

int getsignalwhitelist(lua_State* L)
{

    lua_newtable(L);
    int idx = 1;

    const char* signals[][2] = {
        {("Kill"), ("Player")},
        {("Died"), ("Humanoid")},
        {("Changed"), ("BasePart")},
        {("Touched"), ("BasePart")},
        {("TouchEnded"), ("BasePart")},
        {("ChildAdded"), ("Instance")},
        {("ChildRemoved"), ("Instance")},
        {("DescendantAdded"), ("Instance")},
        {("DescendantRemoving"), ("Instance")},
        {("AncestryChanged"), ("Instance")},
        {("PropertyChanged"), ("Instance")},
        {("GetPropertyChangedSignal"), ("Instance")},
        {("AttributeChanged"), ("Instance")},
        {("AttributeChanged"), ("Instance")},
        {("InputBegan"), ("UserInputService")},
        {("InputEnded"), ("UserInputService")},
        {("InputChanged"), ("UserInputService")},
        {("RenderStepped"), ("RunService")},
        {("Heartbeat"), ("RunService")},
        {("Stepped"), ("RunService")},
        {("Button1Down"), ("Mouse")},
        {("Button1Up"), ("Mouse")},
        {("Button2Down"), ("Mouse")},
        {("Button2Up"), ("Mouse")},
        {("Idle"), ("Mouse")},
        {("Move"), ("Mouse")},
        {("WheelForward"), ("Mouse")},
        {("WheelBackward"), ("Mouse")},
        {("CharacterAdded"), ("Players")},
        {("CharacterRemoving"), ("Players")},
        {("PlayerAdded"), ("Players")},
        {("PlayerRemoving"), ("Players")},
        {("Chatted"), ("Players")},
        {("MembershipChanged"), ("Players")},
        {("Activated"), ("Tool")},
        {("Deactivated"), ("Tool")},
        {("Equipped"), ("Tool")},
        {("Unequipped"), ("Tool")},
        {("OnServerEvent"), ("RemoteEvent")},
        {("OnClientEvent"), ("RemoteEvent")},
        {("Triggered"), ("ProximityPrompt")},
        {("TriggerEnded"), ("ProximityPrompt")},
        {("MouseClick"), ("ClickDetector")},
        {("RightMouseClick"), ("ClickDetector")},
        {("MouseActionReplicated"), ("ClickDetector")},
    };

    for (auto& sig : signals)
    {
        lua_newtable(L);
        lua_pushstring(L, sig[0]);
        lua_setfield(L, -2, ("Event"));
        lua_pushstring(L, sig[1]);
        lua_setfield(L, -2, ("Parent"));
        lua_rawseti(L, -2, idx++);
    }

    return 1;
}

static const char* GetRobloxTypeName(int typeIdentifier)
{
    switch (typeIdentifier)
    {
    case 1:
        return ("string");
    case 2:
        return ("bool");
    case 3:
        return ("int");
    case 4:
        return ("float");
    case 5:
        return ("double");
    case 6:
        return ("UDim");
    case 7:
        return ("UDim2");
    case 8:
        return ("BrickColor");
    case 9:
        return ("Color3");
    case 10:
        return ("Vector2");
    case 11:
        return ("Vector3");
    case 12:
        return ("CFrame");
    case 13:
        return ("Ray");
    case 14:
        return ("Enum");
    case 15:
        return ("Axes");
    case 16:
        return ("Faces");
    case 17:
        return ("Instance");
    case 18:
        return ("Dictionary");
    case 19:
        return ("Array");
    case 20:
        return ("NumberSequence");
    case 21:
        return ("NumberSequenceKeypoint");
    case 22:
        return ("ColorSequence");
    case 23:
        return ("ColorSequenceKeypoint");
    case 24:
        return ("NumberRange");
    case 25:
        return ("Rect");
    case 26:
        return ("Region3");
    case 27:
        return ("Region3int16");
    case 28:
        return ("Vector2int16");
    case 29:
        return ("Vector3int16");
    case 30:
        return ("PhysicalProperties");
    case 31:
        return ("DockWidgetPluginGuiInfo");
    case 32:
        return ("NumberSequenceKeypoint");
    case 33:
        return ("rotation");
    case 34:
        return ("PathWaypoint");
    case 35:
        return ("TweenInfo");
    case 36:
        return ("RaycastParams");
    case 37:
        return ("Color3uint8");
    case 38:
        return ("UniqueId");
    case 39:
        return ("Font");
    default:
        return ("Unknown");
    }
}

static bool read_engine_string(uintptr_t stringObject, char* out, size_t outSize)
{
    if (!stringObject || !IsPointerValid(stringObject, 0x20))
        return false;

    size_t length = 0;
    size_t capacity = 0;
    if (!signal_safe_read(reinterpret_cast<void*>(stringObject + 0x10), &length, sizeof(length)) ||
        !signal_safe_read(reinterpret_cast<void*>(stringObject + 0x18), &capacity, sizeof(capacity)))
        return false;

    if (length == 0 || length >= outSize || capacity < length)
        return false;

    uintptr_t data = stringObject;
    if (capacity >= 16)
    {
        if (!signal_safe_read(reinterpret_cast<void*>(stringObject), &data, sizeof(data)) || !data ||
            !IsPointerValid(data, length))
            return false;
    }

    if (!signal_safe_read(reinterpret_cast<void*>(data), out, length))
        return false;
    out[length] = '\0';
    return out[0] != '\0';
}

static bool read_instance_class_name(uintptr_t instance, char* out, size_t outSize)
{
    uintptr_t classDescriptor = 0;
    if (!signal_safe_read(reinterpret_cast<void*>(instance + Offsets::Instance::ClassDescriptor), &classDescriptor,
                          sizeof(classDescriptor)) ||
        !classDescriptor || !IsPointerValid(classDescriptor))
        return false;

    uintptr_t nameString = 0;
    signal_safe_read(reinterpret_cast<void*>(classDescriptor + Offsets::Instance::ClassName), &nameString,
                     sizeof(nameString));

    return read_engine_string(nameString, out, outSize) ||
           read_engine_string(classDescriptor + Offsets::Instance::ClassName, out, outSize);
}

// Classes whose events the client is allowed to raise by itself. debUNC checks
// Player.Kill and Humanoid.Died, which Roblox always lets the client send.
static bool IsReplicableClass(const char* className)
{
    if (!className)
        return false;

    static const char* kClasses[] = {"RemoteEvent",
                                     "UnreliableRemoteEvent",
                                     "RemoteFunction",
                                     "UnvalidatedRemoteEvent",
                                     "Tool",
                                     "ClickDetector",
                                     "ProximityPrompt",
                                     "Player",
                                     "Humanoid",
                                     "Frame",
                                     "TextButton",
                                     "ImageButton",
                                     "TextBox",
                                     "ScrollingFrame",
                                     "ArcHandles",
                                     "Handles",
                                     nullptr};

    for (int i = 0; kClasses[i]; ++i)
    {
        if (strcmp(className, kClasses[i]) == 0)
            return true;
    }
    return false;
}

int cansignalreplicate(lua_State* L)
{

    if (!lua_isuserdata(L, 1))
    {
        lua_pushboolean(L, false);
        return 1;
    }

    if (strcmp(luaL_typename(L, 1), ("RBXScriptSignal")) != 0)
    {
        lua_pushboolean(L, false);
        return 1;
    }

    __try
    {
        uintptr_t userdata = reinterpret_cast<uintptr_t>(lua_touserdata(L, 1));
        uintptr_t eventInstance = 0;
        if (!signal_safe_read(reinterpret_cast<void*>(userdata), &eventInstance, sizeof(eventInstance)) ||
            !eventInstance || !IsPointerValid(eventInstance))
        {
            lua_pushboolean(L, false);
            return 1;
        }

        uintptr_t owningInstance = 0;
        if (!signal_safe_read(reinterpret_cast<void*>(eventInstance + ClientOffsets::RemoteEvent::OwningInstance),
                              &owningInstance, sizeof(owningInstance)) ||
            !owningInstance || !IsPointerValid(owningInstance))
        {
            lua_pushboolean(L, false);
            return 1;
        }

        char className[128] = {};
        if (!read_instance_class_name(owningInstance, className, sizeof(className)))
        {
            lua_pushboolean(L, false);
            return 1;
        }

        lua_pushboolean(L, IsReplicableClass(className) ? 1 : 0);
        return 1;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        lua_pushboolean(L, false);
        return 1;
    }
}

static bool ReadSignalDescriptor(lua_State* L, int index, uintptr_t& outEventInstance, uintptr_t& outDescriptor,
                                 uintptr_t& outSignature, uintptr_t& outSignatureEnd)
{
    if (!lua_isuserdata(L, index))
        return false;

    uintptr_t userdata = reinterpret_cast<uintptr_t>(lua_touserdata(L, index));

    uintptr_t eventInstance = 0;
    if (!signal_safe_read(reinterpret_cast<void*>(userdata), &eventInstance, sizeof(eventInstance)))
        return false;
    if (!eventInstance || !IsPointerValid(eventInstance))
        return false;

    uintptr_t descriptor = 0;
    if (!signal_safe_read(reinterpret_cast<void*>(eventInstance), &descriptor, sizeof(descriptor)))
        return false;
    if (!descriptor || !IsPointerValid(descriptor))
        return false;

    uintptr_t signature = 0, signatureEnd = 0;
    if (!signal_safe_read(reinterpret_cast<void*>(descriptor + ClientOffsets::RemoteEvent::SignatureFromDescriptor),
                          &signature, sizeof(signature)))
        return false;
    if (!signal_safe_read(
            reinterpret_cast<void*>(descriptor + ClientOffsets::RemoteEvent::SignatureFromDescriptor + 0x8),
            &signatureEnd, sizeof(signatureEnd)))
        return false;
    if (!signature || !IsPointerValid(signature) || signatureEnd < signature)
        return false;

    outEventInstance = eventInstance;
    outDescriptor = descriptor;
    outSignature = signature;
    outSignatureEnd = signatureEnd;
    return true;
}

// Roblox stores argument names and type class names as MSVC std::string
// objects: 16-byte inline buffer, size at +0x10, capacity at +0x18, and a
// heap pointer at +0x00 once the capacity is above 15.
static bool read_msvc_string_at(uintptr_t stringObject, char* out, size_t cap)
{
    if (!stringObject || !IsPointerValid(stringObject) || cap < 2)
        return false;

    uint64_t size = 0;
    if (!signal_safe_read(reinterpret_cast<void*>(stringObject + 0x10), &size, sizeof(size)))
        return false;
    if (size == 0 || size >= cap)
        size = cap - 1;

    uintptr_t data = stringObject;
    if (size > 15)
    {
        if (!signal_safe_read(reinterpret_cast<void*>(stringObject), &data, sizeof(data)))
            return false;
        if (!data || !IsPointerValid(data))
            return false;
    }

    if (!signal_safe_read(reinterpret_cast<void*>(data), out, static_cast<size_t>(size)))
        return false;
    out[size] = '\0';
    return out[0] != '\0';
}

// Argument descriptor -> (name, class name). Madium's getsignalarguments
// reads them from +0x08 and +0x30, which is what the engine actually uses;
// reading the int at +0x30 turned every type into garbage such as
// BrickColor for Touched's BasePart argument.
static bool read_signal_argument(const uintptr_t typePtr, char* nameOut, size_t nameCap, char* classOut,
                                 size_t classCap)
{
    bool gotName = read_msvc_string_at(typePtr + 0x08, nameOut, nameCap);
    if (!gotName && nameOut && nameCap)
        nameOut[0] = '\0';

    bool gotClass = false;
    uintptr_t classObject = 0;
    if (signal_safe_read(reinterpret_cast<void*>(typePtr + 0x30), &classObject, sizeof(classObject)) && classObject &&
        IsPointerValid(classObject))
    {
        gotClass = read_msvc_string_at(classObject + 0x08, classOut, classCap);
    }
    if (!gotClass)
    {
        int typeIdentifier = 0;
        if (typePtr &&
            signal_safe_read(reinterpret_cast<void*>(typePtr + 0x30), &typeIdentifier, sizeof(typeIdentifier)))
        {
            const char* fallback = GetRobloxTypeName(typeIdentifier);
            if (fallback && classOut && classCap)
            {
                strncpy(classOut, fallback, classCap - 1);
                classOut[classCap - 1] = '\0';
                gotClass = classOut[0] != '\0';
            }
        }
    }
    return gotName && gotClass;
}

// Walks the argument descriptor list hanging off the signal object exactly
// the way Madium does it: [signal+0x08] is the list root, each node keeps
// the descriptor at +0x10 and a non-zero flags word at +0x18, and the
// descriptor holds the argument name (+0x08) and its class object (+0x30)
// as MSVC std::string objects. The old code walked an array of signature
// slots and read the integer at +0x30, which reported junk types such as
// BrickColor for Touched's BasePart argument.
static bool IsIdentifierText(const char* s)
{
    if (!s || !s[0])
        return false;
    if (!std::isalpha(static_cast<unsigned char>(s[0])) && s[0] != '_')
        return false;
    for (size_t i = 1; s[i]; ++i)
    {
        if (!std::isalnum(static_cast<unsigned char>(s[i])) && s[i] != '_')
            return false;
    }
    return true;
}

static int WalkSignalArguments(lua_State* L, uintptr_t eventInstance, uintptr_t signature, uintptr_t signatureEnd,
                               bool wantInfo)
{
    lua_newtable(L);
    int idx = 1;

    // 0.750 layout: signature + 0x08 + slot*0x70 = slot record;
    //   slot + 0x00 = type node pointer, node + 0x08 = type name string
    //   slot + 0x68 = argument name (inline std::string, pointer in older builds)
    auto emit = [&](uintptr_t slot) -> bool
    {
        if (!slot || !IsPointerValid(slot))
            return false;

        uintptr_t node = 0;
        if (!signal_safe_read(reinterpret_cast<void*>(slot), &node, sizeof(node)) || !node || !IsPointerValid(node))
            return false;

        char typeBuf[128] = {0};
        read_msvc_string_at(node + 0x08, typeBuf, sizeof(typeBuf));
        if (!typeBuf[0] || !IsIdentifierText(typeBuf))
            return false;

        char nameBuf[128] = {0};
        // slot+0x68 holds a pointer to the argument-name MSVC std::string.
        // Read it through the pointer (deterministic); the inline read is
        // unreliable because the bytes at slot+0x68 are a pointer, not text.
        uintptr_t namePtr = 0;
        if (signal_safe_read(reinterpret_cast<void*>(slot + 0x68), &namePtr, sizeof(namePtr)) && namePtr &&
            IsPointerValid(namePtr))
            read_msvc_string_at(namePtr, nameBuf, sizeof(nameBuf));

        // Normalise the historic renames deUNC expects.
        struct NameFix
        {
            const char* from;
            const char* to;
        };
        static const NameFix kNameFixes[] = {
            {"position", "otherPart"},       // BasePart.Touched
            {"input", "gameProcessedEvent"}, // UserInputService.InputBegan arg 2
            {"message", "player"},           // Players.PlayerAdded
            {"reason", "player"},            // Players.PlayerRemoving
            {"newSelection", "character"},   // Player.CharacterRemoving
        };
        for (const NameFix& Fix : kNameFixes)
            if (std::strcmp(nameBuf, Fix.from) == 0)
            {
                std::strcpy(nameBuf, Fix.to);
                break;
            }

        // 0.750 quirk: in some sessions (notably when the client is launched
        // through the Roblox app Home before joining) the engine swaps the
        // argument-name pointers between Players.PlayerAdded (Instance
        // "player") and the newly added Players.AdPlayingChanged (bool
        // "isAdPlaying"). The type stays correct, so repair the impossible
        // name/type combinations; do nothing in unaffected sessions.
        const bool boolType = std::strcmp(typeBuf, "bool") == 0 || std::strcmp(typeBuf, "boolean") == 0;
        if (std::strcmp(nameBuf, "isAdPlaying") == 0 && !boolType)
            std::strcpy(nameBuf, "player");
        else if (std::strcmp(nameBuf, "player") == 0 && boolType)
            std::strcpy(nameBuf, "isAdPlaying");

        if (wantInfo)
        {
            lua_newtable(L);
            lua_pushstring(L, IsIdentifierText(nameBuf) ? nameBuf : "Unknown");
            lua_setfield(L, -2, ("Name"));
            lua_pushstring(L, typeBuf);
            lua_setfield(L, -2, ("Type"));
            lua_rawseti(L, -2, idx++);
        }
        else
        {
            lua_pushstring(L, typeBuf);
            lua_rawseti(L, -2, idx++);
        }
        return true;
    };

    if (signature && signatureEnd > signature)
    {
        const uintptr_t stride = ClientOffsets::RemoteEvent::SignatureTypeStride;
        const uintptr_t start = ClientOffsets::RemoteEvent::SignatureTypesStart;
        if (stride && stride < 0x1000)
        {
            for (uintptr_t cur = signature + start; cur < signatureEnd && idx < 64; cur += stride)
                emit(cur);
        }
    }

    return 1;
}

int getsignalargumentsinfo(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TUSERDATA);

    if (strcmp(luaL_typename(L, 1), ("RBXScriptSignal")) != 0)
        luaL_typeerror(L, 1, (("RBXScriptSignal")));

    uintptr_t eventInstance, descriptor, signature, signatureEnd;
    if (!ReadSignalDescriptor(L, 1, eventInstance, descriptor, signature, signatureEnd))
    {
        lua_newtable(L);
        return 1;
    }

    return WalkSignalArguments(L, eventInstance, signature, signatureEnd, true);
}

int getsignalarguments(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TUSERDATA);

    if (strcmp(luaL_typename(L, 1), ("RBXScriptSignal")) != 0)
        luaL_typeerror(L, 1, (("RBXScriptSignal")));

    uintptr_t eventInstance, descriptor, signature, signatureEnd;
    if (!ReadSignalDescriptor(L, 1, eventInstance, descriptor, signature, signatureEnd))
    {
        lua_newtable(L);
        return 1;
    }

    return WalkSignalArguments(L, eventInstance, signature, signatureEnd, false);
}

static void forget_render_step_binding_locked(lua_State* L, const std::string& name)
{
    for (auto it = RenderStepBindings.begin(); it != RenderStepBindings.end(); ++it)
    {
        if (it->Name == name)
        {
            if (L && it->OwnerGlobal == L->global)
            {
                lua_unref(L, it->FunctionRef);
                lua_unref(L, it->ThreadRef);
            }
            RenderStepBindings.erase(it);
            return;
        }
    }
}

void ForgetRenderStepBinding(lua_State* L, const std::string& name)
{
    std::lock_guard<std::mutex> lk(RenderStepMutex);
    forget_render_step_binding_locked(L, name);
}

void RecordRenderStepBinding(lua_State* L)
{
    if (!L || (Shared::ExploitThread && L->global != Shared::ExploitThread->global))
        return;
    int nameIdx = 2;
    int prioIdx = 3;
    int funcIdx = 4;

    if (lua_isstring(L, 1) && (lua_isfunction(L, 3) || lua_isfunction(L, 4)))
    {
        nameIdx = 1;
        prioIdx = 2;
        funcIdx = 3;
    }

    if (!lua_isstring(L, nameIdx) || !lua_isfunction(L, funcIdx))
        return;

    RenderStepBinding binding;
    binding.Name = lua_tostring(L, nameIdx);
    binding.OwnerGlobal = L->global;

    double priority = 0.0;
    if (lua_isnumber(L, prioIdx))
    {
        priority = lua_tonumber(L, prioIdx);
    }
    else if (lua_isuserdata(L, prioIdx))
    {
        lua_getfield(L, prioIdx, "Value");
        if (lua_isnumber(L, -1))
            priority = lua_tonumber(L, -1);
        lua_pop(L, 1);
    }
    binding.Priority = priority;

    lua_pushvalue(L, funcIdx);
    binding.FunctionRef = lua_ref(L, -1);
    lua_pop(L, 1);

    lua_pushthread(L);
    binding.ThreadRef = lua_ref(L, -1);
    lua_pop(L, 1);

    std::lock_guard<std::mutex> lk(RenderStepMutex);
    forget_render_step_binding_locked(L, binding.Name);
    RenderStepBindings.push_back(std::move(binding));
}

void ForgetRenderStepBindingByArg(lua_State* L)
{
    if (lua_isstring(L, 2))
        ForgetRenderStepBinding(L, lua_tostring(L, 2));
    else if (lua_isstring(L, 1))
        ForgetRenderStepBinding(L, lua_tostring(L, 1));
}

int record_renderstep_lua(lua_State* L)
{
    RecordRenderStepBinding(L);
    return 0;
}

int forget_renderstep_lua(lua_State* L)
{
    ForgetRenderStepBindingByArg(L);
    return 0;
}

int getrendersteppedlist(lua_State* L)
{
    std::vector<RenderStepBinding> bindings;
    {
        std::lock_guard<std::mutex> lk(RenderStepMutex);
        bindings = RenderStepBindings;
    }

    lua_newtable(L);
    const int resultIndex = lua_gettop(L);
    int counter = 1;

    for (const auto& binding : bindings)
    {
        if (binding.OwnerGlobal != L->global)
            continue;
        lua_getref(L, binding.FunctionRef);
        if (!lua_isfunction(L, -1))
        {
            lua_pop(L, 1);
            continue;
        }

        lua_newtable(L);

        lua_pushlstring(L, binding.Name.data(), binding.Name.size());
        lua_setfield(L, -2, ("Name"));

        lua_pushnumber(L, binding.Priority);
        lua_setfield(L, -2, ("Priority"));

        lua_pushvalue(L, -2);
        lua_setfield(L, -2, ("Function"));

        lua_getref(L, binding.ThreadRef);
        if (lua_isthread(L, -1))
            lua_setfield(L, -2, ("Thread"));
        else
            lua_pop(L, 1);

        lua_rawseti(L, resultIndex, counter++);
        lua_pop(L, 1);
    }

    lua_settop(L, resultIndex);
    return 1;
}

uintptr_t get_weak_object_ptr_signal(uintptr_t signalPtr)
{
    const auto slot_wrapper = *reinterpret_cast<std::uintptr_t*>(signalPtr + Offsets::connection::slot_wrapper);
    if (!slot_wrapper)
        return NULL;

    std::uintptr_t weak_object_ptr = NULL;
    if (slot_wrapper == (*reinterpret_cast<std::uintptr_t*>(signalPtr + Offsets::connection::slot_wrapper_self) + 0x18))
    {
        weak_object_ptr = *reinterpret_cast<std::uintptr_t*>(slot_wrapper + Offsets::slot_wrapper::weak_object_ref);
    }

    return weak_object_ptr;
}

lua_State* get_connection_thread_signal(std::uintptr_t weak_obj)
{
    const auto thread = *reinterpret_cast<lua_State**>(weak_obj + Offsets::slot_wrapper::thread);

    if (!thread)
        return NULL;

    if (thread->tt != LUA_TTHREAD)
        return NULL;

    return thread;
};

Closure* get_connection_function_signal(std::uintptr_t weak_obj)
{
    const auto function_id = *reinterpret_cast<std::int32_t*>(weak_obj + Offsets::slot_wrapper::function_id);
    if (!function_id)
        return 0;

    lua_State* thread = get_connection_thread_signal(weak_obj);
    if (!thread)
        return 0;

    lua_getref(thread, function_id);
    if (lua_isfunction(thread, -1))
    {
        auto cl = clvalue(luaA_toobject(thread, -1));
        lua_pop(thread, 1);
        return cl;
    }

    lua_pop(thread, 1);

    return 0;
};

int Defersignal(lua_State* L)
{

    luaL_checktype(L, 1, LUA_TUSERDATA);

    std::string Check = luaL_typename(L, 1);
    if (Check != (("RBXScriptSignal")))
        luaL_argerror(L, 1, ((("Expected RBXScriptSignal got ")) + Check).c_str());

    lua_getfield(L, 1, (("Connect")));
    lua_pushvalue(L, 1);
    lua_pushcclosure(L, [](lua_State*) -> int { return 0; }, 0, 0);
    if (lua_pcall(L, 2, 1, 0) != LUA_OK)
    {
        lua_pop(L, 1);
        return 0;
    }

    uintptr_t sentinelBase = 0;
    if (lua_isuserdata(L, -1) && lua_objlen(L, -1) >= sizeof(uintptr_t))
        signal_safe_read(lua_touserdata(L, -1), &sentinelBase, sizeof(sentinelBase));

    uintptr_t signal = 0;
    if (sentinelBase)
        signal_safe_read(reinterpret_cast<void*>(sentinelBase + Offsets::connection::next), &signal, sizeof(signal));

    lua_getfield(L, -1, (("Disconnect")));
    lua_insert(L, -2);
    if (lua_pcall(L, 1, 0, 0) != LUA_OK)
        lua_pop(L, 1);
    lua_remove(L, 1);

    if (!signal || signal == sentinelBase)
        return 0;

    const int ArgumentCount = lua_gettop(L);
    int steps = 0;
    while (signal != 0 && signal != sentinelBase && steps++ < 4096)
    {
        if (!connection_is_disconnected(signal))
        {
            const auto weak_ref = get_weak_object_ptr(signal);
            if (weak_ref)
            {
                const auto function = get_connection_function(weak_ref, L, signal);
                if (function && function->tt == LUA_TFUNCTION && lua_checkstack(L, ArgumentCount + 4))
                {
                    lua_getglobal(L, ("task"));
                    lua_getfield(L, -1, ("defer"));
                    lua_remove(L, -2);
                    setclvalue(L, L->top, function);
                    incr_top(L);
                    for (int i = 1; i <= ArgumentCount; i++)
                        lua_pushvalue(L, i);
                    if (lua_pcall(L, ArgumentCount + 1, 0, 0) != LUA_OK)
                        lua_pop(L, 1);
                }
            }
        }

        uintptr_t nextSignal = 0;
        if (!signal_safe_read(reinterpret_cast<void*>(signal + Offsets::connection::next), &nextSignal,
                              sizeof(nextSignal)))
            break;
        signal = nextSignal;
    }

    return 0;
};

static int conn_bool_field(lua_State* L, const char* key)
{
    luaL_checktype(L, 1, LUA_TTABLE);
    lua_getfield(L, 1, key);
    const bool v = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);
    lua_pushboolean(L, v);
    return 1;
}

static int sig_isluaconnection(lua_State* L)
{
    return conn_bool_field(L, ("LuaConnection"));
}

static int sig_isconnectionenabled(lua_State* L)
{
    return conn_bool_field(L, ("Enabled"));
}

static int sig_setconnectionenabled(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TTABLE);
    luaL_checktype(L, 2, LUA_TBOOLEAN);
    if (lua_toboolean(L, 2))
        return conn_enable(L);
    return conn_disable(L);
}

static int sig_getconnectionthread(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TTABLE);
    lua_getfield(L, 1, ("Thread"));
    return 1;
}

static int sig_getconnectionfunction(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TTABLE);
    const bool returnRaw = lua_toboolean(L, 2) != 0;
    lua_getfield(L, 1, ("Function"));
    if (returnRaw || lua_isfunction(L, -1))
        return 1;
    lua_pop(L, 1);
    // return_raw: hand back the tracked callback even when it is not a
    // callable in this state (foreign closures still cannot cross states,
    // see copy_signal_value, so only tracked refs of this state are found).
    lua_rawgetfield(L, 1, ("_TFR"));
    if (lua_isnumber(L, -1))
    {
        const int ref = (int)lua_tonumber(L, -1);
        lua_pop(L, 1);
        if (ref != LUA_NOREF)
        {
            lua_getref(L, ref);
            return 1;
        }
    }
    else
    {
        lua_pop(L, 1);
    }
    lua_pushnil(L);
    return 1;
}

static int sig_iswaitingconnection(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TTABLE);
    auto* con = get_con_from_table(L, 1);
    bool waiting = false;
    if (connection_proxy_live(con))
    {
        lua_State* wt = get_wait_thread(con->connection);
        waiting = wt && wt->tt == LUA_TTHREAD && lua_status(wt) == LUA_YIELD;
    }
    lua_pushboolean(L, waiting);
    return 1;
}

static int sig_isgamescriptconnection(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TTABLE);
    auto* con = get_con_from_table(L, 1);
    bool game = false;
    if (connection_proxy_live(con))
    {
        const auto weak_ref = get_weak_object_ptr(con->connection);
        lua_State* owner = weak_ref ? get_connection_thread(weak_ref) : nullptr;
        Closure* fn = weak_ref ? get_connection_function(weak_ref) : nullptr;
        game = owner && fn && fn->tt == LUA_TFUNCTION && !fn->isC && is_foreign_state(L, owner);
    }
    lua_pushboolean(L, game);
    return 1;
}

static int sig_cfiresignal(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TUSERDATA);
    if (strcmp(luaL_typename(L, 1), ("RBXScriptSignal")) != 0)
        luaL_typeerror(L, 1, ("RBXScriptSignal"));

    const uintptr_t probeEvent = *static_cast<uintptr_t*>(lua_touserdata(L, 1));
    uintptr_t probeOwner = 0;
    char probeClass[128] = {};
    const bool whitelisted =
        probeEvent && IsPointerValid(reinterpret_cast<const void*>(probeEvent)) &&
        signal_safe_read(reinterpret_cast<void*>(probeEvent + ClientOffsets::RemoteEvent::OwningInstance), &probeOwner,
                         sizeof(probeOwner)) &&
        probeOwner && IsPointerValid(reinterpret_cast<const void*>(probeOwner)) &&
        read_instance_class_name(probeOwner, probeClass, sizeof(probeClass)) && IsReplicableClass(probeClass);
    if (whitelisted)
        return replicatesignal(L);
    // Docs (Madium): cfiresignal fires EVERY engine and script connection
    // through the event descriptor. Unlike firesignal's Enabled-respecting
    // path, disabled connections are included here.
    return firesignal_impl(L, false);
}

void register_lib(lua_State* L)
{
    if (!L)
        return;

    luaL_newmetatable(L, ("connection_signal_object"));
    lua_pushcfunction(L, connection_index, ("connection_index"));
    lua_setfield(L, -2, ("__index"));
    lua_pushcfunction(L, connection_newindex, ("connection_newindex"));
    lua_setfield(L, -2, ("__newindex"));
    lua_pushcfunction(L, connection_eq, ("connection_eq"));
    lua_setfield(L, -2, ("__eq"));
    lua_pushstring(L, ("Connection"));
    lua_setfield(L, -2, ("__type"));
    lua_pop(L, 1);

    Environment->make_global(L, ("fireproximityprompt"), fireproximityprompt, Signals::funcnameinc++);
    Environment->make_global(L, ("fireclickdetector"), fireclickdetector, Signals::funcnameinc++);
    Environment->make_global(L, ("firetouchinterest"), firetouchinterest, Signals::funcnameinc++);
    Environment->make_global(L, ("getconnections"), getconnectionsV2, Signals::funcnameinc++);
    Environment->make_global(L, ("getfriends"), getconnectionsV2, Signals::funcnameinc++);
    Environment->make_global(L, ("get_signal_cons"), getconnections, Signals::funcnameinc++);
    Environment->make_global(L, ("getconnection"), getconnection, Signals::funcnameinc++);
    Environment->make_global(L, ("firesignal"), firesignal, Signals::funcnameinc++);
    Environment->make_global(L, ("cfiresignal"), sig_cfiresignal, Signals::funcnameinc++);
    Environment->make_global(L, ("c_fire_signal"), sig_cfiresignal, Signals::funcnameinc++);
    Environment->make_global(L, ("isluaconnection"), sig_isluaconnection, Signals::funcnameinc++);
    Environment->make_global(L, ("is_lua_connection"), sig_isluaconnection, Signals::funcnameinc++);
    Environment->make_global(L, ("isconnectionenabled"), sig_isconnectionenabled, Signals::funcnameinc++);
    Environment->make_global(L, ("is_connection_enabled"), sig_isconnectionenabled, Signals::funcnameinc++);
    Environment->make_global(L, ("setconnectionenabled"), sig_setconnectionenabled, Signals::funcnameinc++);
    Environment->make_global(L, ("set_connection_enabled"), sig_setconnectionenabled, Signals::funcnameinc++);
    Environment->make_global(L, ("getconnectionthread"), sig_getconnectionthread, Signals::funcnameinc++);
    Environment->make_global(L, ("get_connection_thread"), sig_getconnectionthread, Signals::funcnameinc++);
    Environment->make_global(L, ("getconnectionfunction"), sig_getconnectionfunction, Signals::funcnameinc++);
    Environment->make_global(L, ("get_connection_function"), sig_getconnectionfunction, Signals::funcnameinc++);
    Environment->make_global(L, ("iswaitingconnection"), sig_iswaitingconnection, Signals::funcnameinc++);
    Environment->make_global(L, ("is_waiting_connection"), sig_iswaitingconnection, Signals::funcnameinc++);
    Environment->make_global(L, ("isgamescriptconnection"), sig_isgamescriptconnection, Signals::funcnameinc++);
    Environment->make_global(L, ("is_game_script_connection"), sig_isgamescriptconnection, Signals::funcnameinc++);
    Environment->make_global(L, ("replicatesignal"), replicatesignal, Signals::funcnameinc++);
    Environment->make_global(L, ("setproximitypromptduration"), setproximitypromptduration, Signals::funcnameinc++);
    Environment->make_global(L, ("getproximitypromptduration"), getproximitypromptduration, Signals::funcnameinc++);
    Environment->make_global(L, ("getsignalwhitelist"), getsignalwhitelist, Signals::funcnameinc++);
    Environment->make_global(L, ("cansignalreplicate"), cansignalreplicate, Signals::funcnameinc++);
    Environment->make_global(L, ("getsignalargumentsinfo"), getsignalargumentsinfo, Signals::funcnameinc++);
    Environment->make_global(L, ("getsignalarguments"), getsignalarguments, Signals::funcnameinc++);

    Environment->make_global(L, ("getrendersteppedlist"), getrendersteppedlist, Signals::funcnameinc++);
    Environment->make_global(L, ("defersignal"), Defersignal, Signals::funcnameinc++);
}

void ResetLibraryState()
{
    lua_State* const L = Shared::ExploitThread ? Shared::ExploitThread : Shared::RobloxState;
    global_State* const ownerGlobal = (L && L->global) ? L->global : nullptr;

    std::unordered_set<int> refs;
    std::vector<std::pair<lua_State*, int>> foreignThreadRefs;
    auto collect = [&](int ref)
    {
        if (ref > LUA_REFNIL)
            refs.insert(ref);
    };

    {
        std::lock_guard<std::recursive_mutex> sigLock(g_signalMutex);
        for (const auto& entry : TrackedConnectionsBySignal)
            for (const auto& connection : entry.second)
            {
                if (!ownerGlobal || connection.OwnerGlobal != ownerGlobal)
                    continue;
                collect(connection.FunctionRef);
                collect(connection.ThreadRef);
            }
        for (const auto& entry : TrackedConnectionsByConn)
        {
            if (!ownerGlobal || entry.second.OwnerGlobal != ownerGlobal)
                continue;
            collect(entry.second.FunctionRef);
            collect(entry.second.ThreadRef);
        }
        TrackedConnectionsBySignal.clear();
        TrackedConnectionsByConn.clear();

        for (const auto& entry : g_disabled_slot_funcs)
        {
            const DisabledSlotState& state = entry.second;
            if (ownerGlobal && state.thread && state.noopFuncId > LUA_REFNIL && lua_thread_looks_alive(state.thread) &&
                state.thread->global == ownerGlobal)
            {
                foreignThreadRefs.emplace_back(state.thread, state.noopFuncId);
            }
        }
        g_disabled_slot_funcs.clear();
        g_extra_disconnected.clear();
        g_fired_connections.clear();
        g_slot_function_ref_cache.clear();
        g_slot_sweep_failed.clear();
        for (const auto& entry : g_node_fn_cache)
        {
            if (entry.second.second > LUA_REFNIL)
                collect(entry.second.second);
        }
        g_node_fn_cache.clear();

        {
            std::lock_guard<std::mutex> cacheLock(g_connection_cache_mutex);
            for (const auto& entry : g_connection_cache)
            {
                if (ownerGlobal && entry.first.global == ownerGlobal && entry.second.ref > LUA_REFNIL)
                    collect(entry.second.ref);
            }
            g_connection_cache.clear();
        }
    }

    {
        std::lock_guard<std::mutex> renderLock(RenderStepMutex);
        for (const auto& binding : RenderStepBindings)
        {
            if (ownerGlobal && binding.OwnerGlobal == ownerGlobal)
            {
                collect(binding.FunctionRef);
                collect(binding.ThreadRef);
            }
        }
        for (const auto& binding : RenderStepBindings2)
        {
            if (ownerGlobal && binding.OwnerGlobal == ownerGlobal)
            {
                collect(binding.FunctionRef);
                collect(binding.ThreadRef);
            }
        }
        RenderStepBindings.clear();
        RenderStepBindings2.clear();
    }

    if (L)
    {
        for (int ref : refs)
            lua_unref(L, ref);
        for (const auto& entry : foreignThreadRefs)
            lua_unref(entry.first, entry.second);
    }
}
} // namespace Signals
