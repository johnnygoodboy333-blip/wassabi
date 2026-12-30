#include "client/env/env.hpp"
#include "client/env/hooks/hooks.hpp"
#include "client/env/libs/closures/closures.hpp"
#include "client/env/libs/debug/Debug.hpp"
#include "client/env/libs/signals/signals.hpp"
#include "client/env/yielding/yielding.hpp"
#include "core/diagnostics/log.hpp"
#include "core/execution/execution.hpp"
#include "core/globals.hpp"
#include "core/roblox/offsets/update.hpp"
#include "core/scheduler/scheduler.hpp"
#include "utils/utils.hpp"

#include <ldo.h>
#include <lfunc.h>
#include <lgc.h>
#include <lstate.h>
#include <lstring.h>
#include <lualib.h>

#include <chrono>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <random>

namespace Oth
{
int tc(lua_State* L);
lua_State* GetOriginalThread(lua_State* L);
bool TryGetFakeFrame(lua_State* L, int level, std::string& outName, int& outLine, int* outFuncRef = nullptr);
} // namespace Oth

namespace Closures
{
int funcnameinc = 0;
std::unordered_map<Closure*, HookRecord> HookRecords;
std::shared_mutex HookRecordsMutex;
std::atomic<int> HookedCClosureCount{0};
std::atomic<uint64_t> HookRecordsVersion{0};

static void SyncHookedCClosureCountLocked()
{
    int count = 0;
    for (const auto& entry : HookRecords)
    {
        if (entry.first && entry.first->isC)
            ++count;
    }
    HookedCClosureCount.store(count, std::memory_order_release);
    HookRecordsVersion.fetch_add(1, std::memory_order_acq_rel);
}
std::unordered_map<Proto*, int> HookProtoRecords;
std::unordered_map<Proto*, ProtoHookBackup> HookedProtos;
std::unordered_map<Proto*, Proto*> ClonedProtoOrigins;
std::unordered_map<Closure*, NewCClosureRecord> NewCClosureRefs;
std::unordered_set<Closure*> WrappedClosures;
static std::unordered_map<Closure*, lua_Continuation> PendingRestoreCont;
static std::shared_mutex NewCClosureMutex;
std::unordered_map<global_State*, int> LuaHookDispatcherRefs;
static std::recursive_mutex g_hookWriteMutex;
std::unordered_map<lua_State*, std::vector<NamecallFrame>> NamecallFrames;
static std::mutex NamecallFramesMutex;
static std::atomic<int> ActiveNamecallFrameCount{0};
std::unordered_map<void*, SignalRecord> SignalRecords;
int DebugInfoOriginalRef = LUA_NOREF;
static lua_CFunction OrigDebugInfoFn = nullptr;
static lua_CFunction OrigDebugTracebackFn = nullptr;
static lua_CFunction OrigErrorFn = nullptr;
int InvokeOriginalRef = LUA_NOREF;
bool InvokeHookInstalled = false;
std::unordered_set<Closure*> HardenedErrorFrames;
std::unordered_set<Closure*> ProtectedClosures;

std::string MakeHookGuid()
{
    static std::mutex rngMutex;
    static std::mt19937_64 rng(
        []()
        {
            std::random_device rd;
            return (static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(rd());
        }());
    unsigned char bytes[16];
    {
        std::lock_guard<std::mutex> lock(rngMutex);
        for (int i = 0; i < 16; i += 8)
        {
            const uint64_t chunk = rng();
            std::memcpy(bytes + i, &chunk, sizeof(chunk));
        }
    }
    bytes[6] = static_cast<unsigned char>((bytes[6] & 0x0F) | 0x40);
    bytes[8] = static_cast<unsigned char>((bytes[8] & 0x3F) | 0x80);

    static const char hex[] = "0123456789abcdef";
    char text[37];
    int at = 0;
    auto emit = [&](unsigned char byte)
    {
        text[at++] = hex[byte >> 4];
        text[at++] = hex[byte & 0x0F];
    };
    for (int i = 0; i < 4; ++i)
        emit(bytes[i]);
    text[at++] = '-';
    for (int i = 4; i < 6; ++i)
        emit(bytes[i]);
    text[at++] = '-';
    for (int i = 6; i < 8; ++i)
        emit(bytes[i]);
    text[at++] = '-';
    for (int i = 8; i < 10; ++i)
        emit(bytes[i]);
    text[at++] = '-';
    for (int i = 10; i < 16; ++i)
        emit(bytes[i]);
    text[at] = '\0';
    return std::string(text, at);
}

bool LayerHasHandle(lua_State* L, const HookLayer& layer, int handleIndex)
{
    if (layer.HandleRef == LUA_NOREF || lua_type(L, handleIndex) != LUA_TSTRING)
        return false;
    handleIndex = lua_absindex(L, handleIndex);
    lua_getref(L, layer.HandleRef);
    const bool equal = lua_equal(L, -1, handleIndex) != 0;
    lua_pop(L, 1);
    return equal;
}

// HiddenClosures holds raw Closure*. Without an anchor a hidden function
// can be collected and its address reused by an unrelated closure, which
// silently hides the wrong frame on the next trace. The registry ref pins
// the exact closure for as long as it stays marked hidden; UnhideClosure
// releases it.
inline std::unordered_map<Closure*, int> HiddenClosureRefs;

void ResetLibraryState()
{
    // Registry refs can be shared between records (clone_closure copies
    // NewCClosureRefs::FunctionRef and HookRecord snapshots share layer refs),
    // so release every distinct ref exactly once before dropping the maps.
    std::unordered_set<int> registryRefs;
    auto collectRef = [&registryRefs](int ref)
    {
        if (ref > LUA_REFNIL)
            registryRefs.insert(ref);
    };

    {
        std::unique_lock<std::shared_mutex> lk(HookRecordsMutex);
        for (const auto& entry : HookRecords)
        {
            const HookRecord& record = entry.second;
            collectRef(record.TargetRef);
            collectRef(record.OriginalRef);
            collectRef(record.HookRef);
            for (const auto& layer : record.Layers)
            {
                collectRef(layer.HandleRef);
                collectRef(layer.BodyRef);
                collectRef(layer.HookRef);
            }
        }
        HookRecords.clear();
        HookedCClosureCount.store(0, std::memory_order_release);
        HookRecordsVersion.fetch_add(1, std::memory_order_acq_rel);
    }
    {
        std::unique_lock<std::shared_mutex> lk(HookRecordsMutex);
        for (const auto& entry : HookProtoRecords)
            collectRef(entry.second);
        HookProtoRecords.clear();
        for (const auto& entry : LuaHookDispatcherRefs)
            collectRef(entry.second);
        LuaHookDispatcherRefs.clear();
    }
    for (const auto& entry : HookedProtos)
    {
        collectRef(entry.second.HookRef);
        collectRef(entry.second.DispatcherRef);
    }
    HookedProtos.clear();
    ClonedProtoOrigins.clear();
    {
        std::unique_lock<std::shared_mutex> lk(NewCClosureMutex);
        for (const auto& entry : NewCClosureRefs)
            collectRef(entry.second.FunctionRef);
        NewCClosureRefs.clear();
    }
    WrappedClosures.clear();
    PendingRestoreCont.clear();
    {
        std::lock_guard<std::mutex> lk(NamecallFramesMutex);
        for (const auto& entry : NamecallFrames)
        {
            for (const auto& frame : entry.second)
            {
                collectRef(frame.AtomRef);
                collectRef(frame.ThreadRef);
            }
        }
        NamecallFrames.clear();
        ActiveNamecallFrameCount.store(0, std::memory_order_release);
    }
    for (const auto& entry : SignalRecords)
    {
        collectRef(entry.second.SignalRef);
        collectRef(entry.second.ConnectionsRef);
        collectRef(entry.second.FunctionsRef);
        collectRef(entry.second.HookRef);
        collectRef(entry.second.CallbackRef);
    }
    SignalRecords.clear();
    collectRef(InvokeOriginalRef);
    InvokeOriginalRef = LUA_NOREF;
    InvokeHookInstalled = false;
    collectRef(DebugInfoOriginalRef);
    DebugInfoOriginalRef = LUA_NOREF;
    OrigDebugInfoFn = nullptr;
    OrigDebugTracebackFn = nullptr;
    OrigErrorFn = nullptr;
    HiddenClosures.clear();
    HiddenLevels.clear();
    for (const auto& entry : HiddenClosureRefs)
        collectRef(entry.second);
    HiddenClosureRefs.clear();
    HardenedErrorFrames.clear();
    ProtectedClosures.clear();

    lua_State* L = Shared::ExploitThread ? Shared::ExploitThread : Shared::RobloxState;
    if (L)
    {
        for (int ref : registryRefs)
            lua_unref(L, ref);
    }
}

void HideClosure(lua_State* L, Closure* cl)
{
    if (!cl)
        return;
    if (!HiddenClosures.insert(cl).second)
        return; // already hidden, anchor already held

    luaC_threadbarrier(L);
    setclvalue(L, L->top, cl);
    incr_top(L);
    HiddenClosureRefs[cl] = lua_ref(L, -1);
    lua_pop(L, 1);
    // Keep the closure's environment untouched: a hidden function still has
    // to run with its arguments and return values intact (setstackhidden docs).
    // Only its stack frames are hidden, via HiddenClosures / frame filters.
}

void HideClosure(lua_State* L, Closure* hidden, Closure*)
{
    HideClosure(L, hidden);
}

void UnhideClosure(lua_State* L, Closure* cl)
{
    if (!cl)
        return;
    if (HiddenClosures.erase(cl) == 0)
        return;

    auto ref = HiddenClosureRefs.find(cl);
    if (ref != HiddenClosureRefs.end())
    {
        if (L)
            lua_unref(L, ref->second);
        HiddenClosureRefs.erase(ref);
    }
}

// lua_FrameHiddenFn implementation installed into the VM.
// Returns 1 when the activation record at 'level' should be omitted.
// Consulted by lua_debugtrace and luaL_traceback; debug.info answers
// through debug_info_wrapper instead, which walks the same set.
int FrameHiddenFilter(lua_State* L, int level)
{
    if (!L || level < 0)
        return 0;

    // same bound lua_getinfo uses: level 0 .. ci - base_ci - 1
    if (unsigned(level) >= unsigned(L->ci - L->base_ci))
        return 0;

    TValue* func = (L->ci - level)->func;
    if (!func || !ttisfunction(func))
        return 0;

    return HiddenClosures.contains(clvalue(func)) ? 1 : 0;
}

static inline bool cl_isC(Closure* c)
{
    return c->isC;
}

static inline uint8_t cl_nups(Closure* c)
{
    return c->nupvalues;
}

static inline void gc_barrier(lua_State* L, global_State* g)
{
    L->marked &= ~4u;
    L->gclist = g->gray;
    g->gray = obj2gco(L);
}

Closure* to_closure(lua_State* L, int index)
{
    luaL_checktype(L, index, LUA_TFUNCTION);
    return clvalue(index2addr(L, index));
}

void push_closure(lua_State* L, Closure* closure)
{
    luaC_threadbarrier(L);
    setclvalue(L, L->top, closure);
    incr_top(L);
}

// A chained hook captures the previous layer's body in an upvalue. When a
// middle layer is removed by its GUID handle, every later layer that captured
// that body has to be rewired to the removed layer's own previous body.
static void RepointHookUpvalues(lua_State* L, Closure* hook, Closure* from, Closure* to)
{
    if (!hook || !from || !to || from == to)
        return;

    if (hook->isC)
    {
        auto wrapped = NewCClosureRefs.find(hook);
        if (wrapped == NewCClosureRefs.end() || wrapped->second.FunctionRef == LUA_NOREF)
            return;
        lua_getref(L, wrapped->second.FunctionRef);
        if (lua_isfunction(L, -1) && !lua_iscfunction(L, -1))
            RepointHookUpvalues(L, clvalue(index2addr(L, -1)), from, to);
        lua_pop(L, 1);
        return;
    }

    push_closure(L, hook);
    const int functionIndex = lua_gettop(L);
    for (int n = 1;; ++n)
    {
        if (!lua_getupvalue(L, functionIndex, n))
            break;
        TValue* value = index2addr(L, -1);
        if (ttisfunction(value) && clvalue(value) == from)
        {
            push_closure(L, to);
            lua_setupvalue(L, functionIndex, n);
        }
        else
        {
            lua_pop(L, 1);
        }
    }
    lua_pop(L, 1);
}

// Closure::c.debugname is a GC object (TString*), not a char*. Every
// collection cycle traverseclosure() runs stringmark() over it and
// lgcdebug validates it as a real object reference, so it MUST be an
// interned string owned by this state. A reinterpret_cast'd C literal
// makes the VM read a fake GC header at a .rdata address: the mark bit
// lands on unrelated memory, the string table gets walked through a
// bogus pointer, and closure metadata comes out corrupted.
//
// luaS_new interns the bytes into a proper TString; the barrier keeps
// that string alive when the target closure is already black.
static inline void set_closure_debugname(lua_State* L, Closure* cl, const char* name)
{
    if (!cl || !cl->isC || !name)
        return;

    cl->c.debugname = luaS_new(L, name);
    luaC_objbarrier(L, cl, cl->c.debugname);
}

int finish_yieldable_call(lua_State* L)
{
    if (L->status == SCHEDULED_REENTRY || L->status == LUA_YIELD || L->status == LUA_BREAK)
        return C_CALL_YIELD;

    return lua_gettop(L);
}

inline void ReleaseNamecallFrame(lua_State* L, const NamecallFrame& frame)
{
    if (frame.AtomRef != LUA_NOREF)
        lua_unref(L, frame.AtomRef);
    if (frame.ThreadRef != LUA_NOREF)
        lua_unref(L, frame.ThreadRef);
}

bool RestoreNamecallAtom(lua_State* L)
{
    if (ActiveNamecallFrameCount.load(std::memory_order_acquire) <= 0)
        return false;
    std::lock_guard<std::mutex> lk(NamecallFramesMutex);
    auto found = NamecallFrames.find(L);
    if (found == NamecallFrames.end())
        return false;
    auto& frames = found->second;
    const int depth = int(L->ci - L->base_ci);
    for (auto it = frames.begin(); it != frames.end();)
    {
        CallInfo* frame = (it->Depth > 0 && it->Depth <= depth) ? (L->base_ci + it->Depth) : nullptr;
        const bool active = frame && frame->func && ttisfunction(frame->func) && clvalue(frame->func) == it->Target;
        if (!active)
        {
            ReleaseNamecallFrame(L, *it);
            it = frames.erase(it);
            ActiveNamecallFrameCount.fetch_sub(1, std::memory_order_release);
        }
        else
            ++it;
    }
    if (frames.empty())
    {
        NamecallFrames.erase(found);
        return false;
    }
    {
        // A nested namecall can enter the restored __namecall target while the
        // outer hooked namecall is still on the stack. The VM has just placed
        // the inner call's atom on L; do not overwrite it with the outer one.
        const int depth = int(L->ci - L->base_ci);
        const auto& top = frames.back();
        if (top.Depth < depth && L->ci && L->ci->func && ttisfunction(L->ci->func) &&
            clvalue(L->ci->func) == top.Target)
            return false;
    }
    L->namecall = frames.back().Atom;
    return true;
}

void UpdateNamecallAtom(lua_State* L, TString* atom)
{
    L->namecall = atom;
    if (ActiveNamecallFrameCount.load(std::memory_order_acquire) <= 0)
        return;
    std::lock_guard<std::mutex> lk(NamecallFramesMutex);
    auto found = NamecallFrames.find(L);
    if (found == NamecallFrames.end() || found->second.empty())
        return;
    auto& frame = found->second.back();
    if (frame.AtomRef != LUA_NOREF)
    {
        lua_unref(L, frame.AtomRef);
        frame.AtomRef = LUA_NOREF;
    }
    frame.Atom = atom;
    if (atom)
    {
        lua_pushlstring(L, atom->data, atom->len);
        frame.AtomRef = lua_ref(L, -1);
        lua_pop(L, 1);
    }
}

void BeginNamecallFrame(lua_State* L, Closure* target)
{
    bool overflow = false;
    {
        std::lock_guard<std::mutex> lk(NamecallFramesMutex);
        auto& frames = NamecallFrames[L];
        const int depth = int(L->ci - L->base_ci);
        while (!frames.empty() && frames.back().Depth >= depth)
        {
            ReleaseNamecallFrame(L, frames.back());
            frames.pop_back();
            ActiveNamecallFrameCount.fetch_sub(1, std::memory_order_release);
        }
        if (frames.size() >= 128)
        {
            overflow = true;
        }
        else
        {
            NamecallFrame frame{depth, target, L->namecall};
            lua_pushthread(L);
            frame.ThreadRef = lua_ref(L, -1);
            lua_pop(L, 1);
            if (frame.Atom)
            {
                lua_pushlstring(L, frame.Atom->data, frame.Atom->len);
                frame.AtomRef = lua_ref(L, -1);
                lua_pop(L, 1);
            }
            frames.push_back(frame);
            ActiveNamecallFrameCount.fetch_add(1, std::memory_order_release);
        }
    }
    if (overflow)
        luaL_error(L, "namecall hook nesting limit exceeded");
}

void EndNamecallFrame(lua_State* L)
{
    if (ActiveNamecallFrameCount.load(std::memory_order_acquire) <= 0)
        return;
    std::lock_guard<std::mutex> lk(NamecallFramesMutex);
    auto found = NamecallFrames.find(L);
    if (found == NamecallFrames.end())
        return;
    auto& frames = found->second;
    const int depth = int(L->ci - L->base_ci);
    if (frames.empty() || frames.back().Depth != depth || frames.back().Target != curr_func(L))
        return;
    L->namecall = frames.back().Atom;
    ReleaseNamecallFrame(L, frames.back());
    frames.pop_back();
    ActiveNamecallFrameCount.fetch_sub(1, std::memory_order_release);
    if (frames.empty())
        NamecallFrames.erase(found);
}

static std::unordered_map<lua_State*, std::vector<int>> g_builtinPcallFrames;
static std::mutex g_builtinPcallMutex;

static void PushBuiltinPcallFrame(lua_State* L, int ciDepth)
{
    std::lock_guard<std::mutex> lk(g_builtinPcallMutex);
    g_builtinPcallFrames[L].push_back(ciDepth);
}

static bool PopBuiltinPcallFrameIfMatch(lua_State* L, int ciDepth)
{
    std::lock_guard<std::mutex> lk(g_builtinPcallMutex);
    auto it = g_builtinPcallFrames.find(L);
    if (it == g_builtinPcallFrames.end() || it->second.empty() || it->second.back() != ciDepth)
        return false;
    it->second.pop_back();
    if (it->second.empty())
        g_builtinPcallFrames.erase(it);
    return true;
}

inline int HookCDispatcher(lua_State* L);
static const char* strip_error_location(const char* msg, size_t len, size_t& outLen);

static void ThrowFormattedDispatcherError(lua_State* L, int callerWhereLevel = 1)
{
    EndNamecallFrame(L);
    if (lua_isstring(L, -1))
    {
        size_t len = 0;
        const char* err = lua_tolstring(L, -1, &len);
        size_t strippedLen = 0;
        const char* stripped = strip_error_location(err, len, strippedLen);
        const bool hadLocation = (stripped != err);
        Closure* cur = curr_func(L);
        bool isHookedTarget = false;
        if (cur)
        {
            std::shared_lock<std::shared_mutex> lk(HookRecordsMutex);
            isHookedTarget = HookRecords.contains(cur);
        }
        const bool isNewCC =
            cur && cur->isC && !isHookedTarget && cur->c.f != HookCDispatcher && WrappedClosures.contains(cur);
        const bool isCStackOverflow = strippedLen == 16 && std::memcmp(stripped, "C stack overflow", 16) == 0;
        if (isNewCC && !isCStackOverflow)
        {
            lua_pushlstring(L, stripped, strippedLen);
        }
        else if (hadLocation || isCStackOverflow)
        {
            luaL_where(L, callerWhereLevel);
            lua_pushlstring(L, stripped, strippedLen);
            lua_concat(L, 2);
        }
    }
    // Raise with the client's own throw so its protected calls catch it.
    if (Roblox::LuaD_Throw)
    {
        Roblox::LuaD_Throw(L, LUA_ERRRUN);
        return;
    }
    lua_error(L);
}

int DispatchContinuation(lua_State* L, int status)
{
    EndNamecallFrame(L);
    const int ciDepth = int(L->ci - L->base_ci);
    if (PopBuiltinPcallFrameIfMatch(L, ciDepth))
    {
        const bool ok = lua_gettop(L) >= 1 && lua_toboolean(L, 1) != 0;
        if (lua_gettop(L) >= 1)
            lua_remove(L, 1);
        if (!ok)
            ThrowFormattedDispatcherError(L);
    }
    return lua_gettop(L);
}

// Continuation kept on a hooked C closure that gets restored while it is
// still executing. Restoring its original continuation mid-call would make
// the VM run that continuation against the dispatcher's stack and mangle
// the return value / error. Keep the dispatcher-compatible continuation for
// this activation and only swap the original continuation back once the VM
// has finished the call.
static int DeferredRestoreContinuation(lua_State* L, int status)
{
    EndNamecallFrame(L);
    const int ciDepth = int(L->ci - L->base_ci);
    if (PopBuiltinPcallFrameIfMatch(L, ciDepth))
    {
        const bool ok = lua_gettop(L) >= 1 && lua_toboolean(L, 1) != 0;
        if (lua_gettop(L) >= 1)
            lua_remove(L, 1);
        if (!ok)
            ThrowFormattedDispatcherError(L);
    }
    Closure* current = curr_func(L);
    {
        std::lock_guard<std::recursive_mutex> lk(g_hookWriteMutex);
        auto it = PendingRestoreCont.find(current);
        if (it != PendingRestoreCont.end())
        {
            current->c.cont = it->second;
            PendingRestoreCont.erase(it);
        }
    }
    return lua_gettop(L);
}

inline int HookCDispatcher(lua_State* L);

static const char* strip_error_location(const char* msg, size_t len, size_t& outLen)
{
    outLen = len;
    if (!msg)
        return "";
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

static thread_local int t_inBuiltinPcall = 0;

struct BuiltinPcallDepthGuard
{
    BuiltinPcallDepthGuard()
    {
        ++t_inBuiltinPcall;
    }
    ~BuiltinPcallDepthGuard()
    {
        --t_inBuiltinPcall;
    }
};

static inline int call_referenced_function(lua_State* L, int ref, bool allowBuiltinPcall = true,
                                           int callerWhereLevel = 1, bool transparent = false)
{
    Closure* pcallCl = (allowBuiltinPcall && t_inBuiltinPcall == 0 && L->global) ? L->global->builtinPcall : nullptr;
    if (pcallCl)
    {
        std::shared_lock<std::shared_mutex> lk(HookRecordsMutex);
        auto rec = HookRecords.find(pcallCl);
        if (rec != HookRecords.end() && rec->second.OriginalClosure)
            pcallCl = rec->second.OriginalClosure;
    }

    // A newcclosure wrapper must behave like the native C closure it replaces
    // when called at extreme C-call depths: it must not consume extra C->Lua
    // call depth. Only close to LUAI_MAXCCALLS (deep coroutine.wrap nesting)
    // temporarily lower the counters, so ordinary calls keep the exact engine
    // C-call accounting they always had (some Roblox engine code depends on it).
    const unsigned short savedNCcalls = L->nCcalls;
    const unsigned short savedBaseCcalls = L->baseCcalls;
    int depthDrop = 0;
    if (transparent && savedNCcalls >= static_cast<unsigned short>(LUAI_MAXCCALLS - 16))
    {
        depthDrop = pcallCl ? 2 : 1;
        // The VM lets a freshly resumed coroutine sit right at LUAI_MAXCCALLS
        // before any C->Lua transition happens (native C callbacks run fine at
        // that depth). Leave one slot for the wrapper's own transition(s).
        if (savedNCcalls >= LUAI_MAXCCALLS)
            ++depthDrop;
    }
    int adjustedNCcalls = int(savedNCcalls) - depthDrop;
    int adjustedBaseCcalls = int(savedBaseCcalls) - depthDrop;
    if (adjustedNCcalls < 0)
        adjustedNCcalls = 0;
    if (adjustedBaseCcalls < 0)
        adjustedBaseCcalls = 0;

    // If the next C->Lua transition would reach LUAI_MAXCCALLS, raise from the
    // dispatcher with the caller's source:line so Luau stack walkers do not lose
    // the invoking frame (pusherror omits location when L->ci is a C frame).
    if (adjustedNCcalls + 1 >= LUAI_MAXCCALLS)
    {
        EndNamecallFrame(L);
        luaL_where(L, callerWhereLevel);
        lua_pushliteral(L, "C stack overflow");
        lua_concat(L, 2);
        lua_error(L);
    }

    lua_checkstack(L, 3);
    lua_getref(L, ref);
    if (!lua_isfunction(L, -1))
    {
        EndNamecallFrame(L);
        luaL_error(L, ("hookfunction: referenced value is not a function"));
    }

    lua_insert(L, 1);

    if (depthDrop > 0)
    {
        L->nCcalls = static_cast<unsigned short>(adjustedNCcalls);
        L->baseCcalls = static_cast<unsigned short>(adjustedBaseCcalls);
    }

    if (pcallCl)
    {
        luaC_threadbarrier(L);
        setclvalue(L, L->top, pcallCl);
        incr_top(L);
        lua_insert(L, 1);

        const int ciDepth = int(L->ci - L->base_ci);
        {
            BuiltinPcallDepthGuard depthGuard;
            luaD_callint(L, L->base, LUA_MULTRET, lua_isyieldable(L) != 0);
        }
        if (depthDrop > 0)
        {
            L->nCcalls = savedNCcalls;
            L->baseCcalls = savedBaseCcalls;
        }
        if (isyielded(L) || L->status == SCHEDULED_REENTRY || L->status == LUA_YIELD || L->status == LUA_BREAK)
        {
            PushBuiltinPcallFrame(L, ciDepth);
            return C_CALL_YIELD;
        }

        const bool ok = lua_gettop(L) >= 1 && lua_toboolean(L, 1) != 0;
        if (lua_gettop(L) >= 1)
            lua_remove(L, 1);
        if (!ok)
            ThrowFormattedDispatcherError(L, callerWhereLevel);
        return lua_gettop(L);
    }

    luaD_callint(L, L->base, LUA_MULTRET, lua_isyieldable(L) != 0);
    if (depthDrop > 0)
    {
        L->nCcalls = savedNCcalls;
        L->baseCcalls = savedBaseCcalls;
    }
    return finish_yieldable_call(L);
}

static inline TString* clone_tstring(lua_State* L, TString* source)
{
    if (!source || !L)
        return nullptr;
    return luaS_newlstr(L, source->data, source->len);
}

Closure* clone_closure(lua_State* L, Closure* source)
{
    Closure* clone = nullptr;

    if (source->isC)
    {
        clone = luaF_newCclosure(L, source->nupvalues, source->env);
        clone->stacksize = source->stacksize;
        clone->preload = source->preload;
        clone->c.f = source->c.f;
        clone->c.cont = static_cast<lua_Continuation>(source->c.cont);
        clone->c.debugname = clone_tstring(L, source->c.debugname);
        if (clone->c.debugname)
            luaC_objbarrier(L, clone, clone->c.debugname);

        for (int i = 0; i < source->nupvalues; ++i)
        {
            setobj2n(L, &clone->c.upvals[i], &source->c.upvals[i]);
            luaC_barrier(L, clone, &clone->c.upvals[i]);
        }
        if (clone->env)
            luaC_objbarrier(L, clone, clone->env);

        {
            std::unique_lock<std::shared_mutex> lk(NewCClosureMutex);
            auto wrapped = NewCClosureRefs.find(source);
            if (wrapped != NewCClosureRefs.end())
            {
                NewCClosureRefs[clone] = {wrapped->second.FunctionRef, false, wrapped->second.TemporaryInstallation};
            }
        }
    }
    else
    {
        clone = luaF_newLclosure(L, source->nupvalues, source->env, source->l.p);
        clone->stacksize = source->stacksize;
        clone->preload = source->preload;

        for (int i = 0; i < source->nupvalues; ++i)
        {
            setobj2n(L, &clone->l.uprefs[i], &source->l.uprefs[i]);
            luaC_barrier(L, clone, &clone->l.uprefs[i]);
        }
        if (clone->l.p)
            luaC_objbarrier(L, clone, clone->l.p);
        if (clone->env)
            luaC_objbarrier(L, clone, clone->env);
    }

    auto active = HookRecords.find(source);
    if (active != HookRecords.end() && active->second.HookRef != LUA_NOREF)
    {
        // A cloned dispatcher must own a snapshot of its bindings. Its
        // closure pointer differs from the source, and the source can
        // be rehooked or restored independently after cloning.
        HookRecord snapshot = active->second;
        push_closure(L, clone);
        snapshot.TargetRef = lua_ref(L, -1);
        auto retain = [&](int reference)
        {
            if (reference == LUA_NOREF)
                return LUA_NOREF;
            lua_getref(L, reference);
            const int retained = lua_ref(L, -1);
            lua_pop(L, 1);
            return retained;
        };
        snapshot.OriginalRef = retain(snapshot.OriginalRef);
        snapshot.HookRef = retain(snapshot.HookRef);
        snapshot.PreserveFrameIdentity = false;
        {
            std::unique_lock<std::shared_mutex> lk(HookRecordsMutex);
            HookRecords[clone] = snapshot;
            SyncHookedCClosureCountLocked();
        }
        lua_pop(L, 1);
    }
    return clone;
}

void push_clone(lua_State* L, Closure* source)
{
    push_closure(L, clone_closure(L, source));
}

static void copy_closure_body(lua_State* L, Closure* target, Closure* source)
{
    target->stacksize = source->stacksize;
    target->preload = source->preload;
    target->nupvalues = source->nupvalues;
    target->env = source->env;
    if (source->env)
        luaC_objbarrier(L, target, source->env);

    if (source->isC)
    {
        target->c.f = source->c.f;
        target->c.cont = static_cast<lua_Continuation>(source->c.cont);
        target->c.debugname = clone_tstring(L, source->c.debugname);
        if (target->c.debugname)
            luaC_objbarrier(L, target, target->c.debugname);

        for (int i = 0; i < source->nupvalues; ++i)
        {
            setobj2n(L, &target->c.upvals[i], &source->c.upvals[i]);
            luaC_barrier(L, target, &target->c.upvals[i]);
        }
    }
    else
    {
        target->l.p = source->l.p;
        if (source->l.p)
            luaC_objbarrier(L, target, source->l.p);

        for (int i = 0; i < source->nupvalues; ++i)
        {
            setobj2n(L, &target->l.uprefs[i], &source->l.uprefs[i]);
            luaC_barrier(L, target, &target->l.uprefs[i]);
        }
    }
}

static inline int call_hook_body(lua_State* L, int reference)
{
    Closure* current = curr_func(L);
    bool namecall = false;
    {
        std::shared_lock<std::shared_mutex> lk(HookRecordsMutex);
        auto record = HookRecords.find(current);
        namecall = record != HookRecords.end() && record->second.OriginalClosure &&
                   record->second.OriginalClosure->isC &&
                   IsInstanceNamecallFunction(record->second.OriginalClosure->c.f);
    }
    if (namecall)
        BeginNamecallFrame(L, current);
    const int result = call_referenced_function(L, reference, true, 1, true);
    if (namecall && result != C_CALL_YIELD)
        EndNamecallFrame(L);
    return result;
}

void SetPreserveFrameIdentity(Closure* target, bool value)
{
    if (!target)
        return;
    std::unique_lock<std::shared_mutex> lk(HookRecordsMutex);
    auto it = HookRecords.find(target);
    if (it != HookRecords.end())
        it->second.PreserveFrameIdentity = value;
}

static bool TryForwardBadInstanceMetamethodCall(lua_State* L, Closure* current, int& outRes)
{
    int originalRef = LUA_NOREF;
    bool isNamecall = false;
    {
        std::shared_lock<std::shared_mutex> lk(HookRecordsMutex);
        auto it = HookRecords.find(current);
        if (it == HookRecords.end() || !it->second.PreserveFrameIdentity || !it->second.OriginalClosure ||
            !it->second.OriginalClosure->isC)
            return false;
        isNamecall = IsInstanceNamecallFunction(it->second.OriginalClosure->c.f);
        originalRef = it->second.OriginalRef;
    }

    const int nargs = lua_gettop(L);
    const char* tn = nargs >= 1 ? luaL_typename(L, 1) : nullptr;
    const bool badSelf = nargs < 1 || !tn || std::strcmp(tn, ("Instance")) != 0;
    const bool badKey = isNamecall ? (L->namecall == nullptr) : (nargs < 2 || lua_type(L, 2) != LUA_TSTRING);
    if (!badSelf && !badKey)
        return false;

    lua_getref(L, originalRef);
    Closure* orig = to_closure(L, -1);
    lua_pop(L, 1);
    if (orig && orig->isC && orig->c.f)
    {
        outRes = orig->c.f(L);
        return true;
    }
    return false;
}

inline int NewCClosureDispatcher(lua_State* L)
{
    Closure* current = curr_func(L);
    int fwdRes = 0;
    if (TryForwardBadInstanceMetamethodCall(L, current, fwdRes))
        return fwdRes;

    int fnRef = LUA_NOREF;
    {
        std::shared_lock<std::shared_mutex> lk(NewCClosureMutex);
        auto it = NewCClosureRefs.find(current);
        if (it != NewCClosureRefs.end())
            fnRef = it->second.FunctionRef;
    }
    if (fnRef == LUA_NOREF)
    {
        luaL_error(L, ("newcclosure: missing wrapped function"));
    }

    return call_hook_body(L, fnRef);
}

inline int HookCDispatcher(lua_State* L)
{
    Closure* current = curr_func(L);

    int hookRef = LUA_NOREF;
    int originalRef = LUA_NOREF;
    bool preserveFrame = false;
    bool isNamecall = false;
    {
        std::shared_lock<std::shared_mutex> lk(HookRecordsMutex);
        auto it = HookRecords.find(current);
        if (it != HookRecords.end())
        {
            const HookRecord& rec = it->second;
            hookRef = rec.HookRef;
            if (rec.OriginalClosure && rec.OriginalClosure->isC)
            {
                isNamecall = IsInstanceNamecallFunction(rec.OriginalClosure->c.f);
                if (rec.PreserveFrameIdentity)
                {
                    preserveFrame = true;
                    originalRef = rec.OriginalRef;
                }
            }
        }
    }

    if (preserveFrame && originalRef != LUA_NOREF)
    {
        const int nargs = lua_gettop(L);
        const char* tn = nargs >= 1 ? luaL_typename(L, 1) : nullptr;
        const bool badSelf = nargs < 1 || !tn || std::strcmp(tn, ("Instance")) != 0;
        const bool badKey = isNamecall ? (L->namecall == nullptr) : (nargs < 2 || lua_type(L, 2) != LUA_TSTRING);
        if (badSelf || badKey)
        {
            lua_getref(L, originalRef);
            Closure* orig = to_closure(L, -1);
            lua_pop(L, 1);
            if (orig && orig->isC && orig->c.f)
                return orig->c.f(L);
        }
    }

    if (hookRef == LUA_NOREF)
        luaL_error(L, ("hookfunction: missing hook"));

    if (isNamecall)
        BeginNamecallFrame(L, current);
    const int result = call_referenced_function(L, hookRef, true, 1, true);
    if (isNamecall && result != C_CALL_YIELD)
        EndNamecallFrame(L);
    return result;
}

int HookLuaDispatcher(lua_State* L)
{
    // The caller frame is the hooked Lua closure itself (its Proto was replaced
    // by a per-target dispatcher chunk: `return __lunarium_hookfunction_dispatch(...)`).
    // Keying off (L->ci - 1)->func directly avoids calling debug.info(1, "f") and
    // shifting every argument with lua_remove(L, 1) on every hooked call.
    if (L->ci > L->base_ci)
    {
        TValue* callerValue = (L->ci - 1)->func;
        if (callerValue && ttisfunction(callerValue))
        {
            Closure* caller = clvalue(callerValue);
            if (caller && !caller->isC)
            {
                int hookRef = LUA_NOREF;
                bool isDispatcherProto = false;
                {
                    std::shared_lock<std::shared_mutex> lk(HookRecordsMutex);
                    auto byProto = HookProtoRecords.find(caller->l.p);
                    if (byProto != HookProtoRecords.end())
                    {
                        hookRef = byProto->second;
                        isDispatcherProto = true;
                    }
                    else
                    {
                        auto it = HookRecords.find(caller);
                        if (it != HookRecords.end())
                            hookRef = it->second.HookRef;
                    }
                }
                if (hookRef != LUA_NOREF)
                    return call_referenced_function(L, hookRef, false, isDispatcherProto ? 2 : 1);
            }
        }
    }

    luaL_error(L, ("hookfunction: missing Lua hook"));
}

static const std::string& HookDispatcherBytecode()
{
    static const std::string bytecode = Execution::CompileScript(("return __lunarium_hookfunction_dispatch(...)"));
    return bytecode;
}

// Builds a fresh dispatcher proto for one hooked Lua target. Every target
// gets its own Proto so the debugname can mirror the original function:
// debug.info(f, "n") resolves through getfuncname -> proto->debugname, and
// a shared dispatcher proto would report the dispatcher's name instead of
// the hooked function's name (Function Type Conversion detection).
//
// The luau_load closure is left on the stack: the caller must install
// target->l.p before popping it so the proto stays reachable.
static Proto* ensure_lua_hook_dispatcher_proto(lua_State* L)
{
    int existingRef = LUA_NOREF;
    {
        std::shared_lock<std::shared_mutex> lk(HookRecordsMutex);
        auto it = LuaHookDispatcherRefs.find(L->global);
        if (it != LuaHookDispatcherRefs.end())
            existingRef = it->second;
    }
    if (existingRef != LUA_NOREF)
    {
        lua_getref(L, existingRef);
        Closure* closure = clvalue(index2addr(L, -1));
        Proto* proto = closure->l.p;
        lua_pop(L, 1);
        return proto;
    }

    const std::string& bytecode = HookDispatcherBytecode();
    if (luau_load(L, ("=hookfunction"), bytecode.data(), bytecode.size(), NULL) != LUA_OK)
    {
        lua_error(L);
    }

    Closure* closure = clvalue(index2addr(L, -1));
    task_scheduler::SetProtoCapabilities(closure->l.p, &MaxCapabilities);
    const int newRef = lua_ref(L, -1);
    {
        std::unique_lock<std::shared_mutex> lk(HookRecordsMutex);
        LuaHookDispatcherRefs[L->global] = newRef;
    }
    Proto* proto = closure->l.p;
    lua_pop(L, 1);
    return proto;
}

// Fresh dispatcher proto for one hooked Lua closure. Loading the cached
// bytecode gives it its own GC-owned Proto, and the original proto's
// debugname is attached so debug.info(f, "n") reports the pre-hook name
// natively (Function Type Conversion detection) with no debug.info
// interception and no per-call overhead.
static Proto* make_hook_dispatcher_proto(lua_State* L, Proto* nameSource)
{
    const std::string& bytecode = HookDispatcherBytecode();
    if (luau_load(L, ("=hookfunction"), bytecode.data(), bytecode.size(), NULL) != LUA_OK)
    {
        lua_error(L);
    }

    Closure* loader = clvalue(index2addr(L, -1));
    Proto* proto = loader->l.p;
    task_scheduler::SetProtoCapabilities(proto, &MaxCapabilities);

    if (nameSource && nameSource->debugname)
    {
        proto->debugname = clone_tstring(L, nameSource->debugname);
        if (proto->debugname)
            luaC_objbarrier(L, proto, proto->debugname);
    }

    // loader closure stays on the stack so 'proto' is reachable;
    // caller assigns it to the target and pops afterwards
    return proto;
}

// hookmetamethod trampoline
//
// Function Environment[3] Metamethods - DIRECT does
//     debug.info(2, "f")     inside the xpcall message handler
// then getfenv of the frame that raised the error. For a function value
// getfenv is cl->env, so the erroring frame must carry a bare keyless
// table with NO metatable: no script keys in it, and no __index chain
// that could forward the probe's lookup into the script environment.

// fresh keyless table, no metatable - indexing it can only ever miss
static void set_bare_env(lua_State* L, int absIdx)
{
    lua_newtable(L);
    lua_setfenv(L, absIdx);
}

// The frames that can sit directly under the message handler when
// debug.info(2, "f") runs (the VM walks back to the protected call
// before invoking the handler, so the pcall/xpcall frame or error/assert
// itself can be what the probe resolves to). None of them read globals
// through their own env, so pinning them to an empty table costs nothing
// and stops those frames echoing the script environment back.
void HardenErrorFrameLibs(lua_State* L)
{
    static const char* const names[] = {"xpcall", "pcall", "error", "assert"};

    const int top = lua_gettop(L);

    for (const char* name : names)
    {
        lua_getglobal(L, name);

        if (lua_isfunction(L, -1))
        {
            Closure* cl = clvalue(index2addr(L, -1));
            if (cl && HardenedErrorFrames.insert(cl).second)
                set_bare_env(L, lua_gettop(L));
        }

        lua_settop(L, top);
    }

    lua_settop(L, top);
}

// Lua original metamethod: runs the real closure (its globals resolve
// through its own env, untouched) protected, then rethrows the original
// error object unchanged. The rethrow lands on THIS closure - a C frame
// whose env is the empty table we installed - so getfenv of the erroring
// frame in the handler comes back empty.
static int ProtectedMetamethodTrampoline(lua_State* L)
{
    int nargs = lua_gettop(L); // for a C closure this counts args only

    lua_pushvalue(L, lua_upvalueindex(1)); // original, real env intact
    lua_insert(L, 1);                      // [orig, a1..aN]

    if (lua_pcall(L, nargs, LUA_MULTRET, 0) != LUA_OK)
    {
        lua_error(L); // error object sits on top; this CI is now deepest
    }

    return lua_gettop(L);
}

// hands the hook a stand-in for the original metamethod instead of the
// original itself.
static int PushOldTrampoline(lua_State* L, int oldIdx)
{
    Closure* original = clvalue(index2addr(L, oldIdx));

    // a hookfunction'd C target runs HookCDispatcher, which resolves its
    // hook through HookRecords keyed by the exact closure pointer — a
    // clone would miss that lookup and error with "missing hook". those
    // go through the protected trampoline below, which calls the
    // original value as-is.
    if (original->isC && !HookRecords.contains(original))
    {
        // C metamethod (Roblox __namecall, class __index, ...): resolves
        // globals through the thread, never its own env - so a clone with
        // an empty env behaves exactly like the original while reading
        // back as a provably clean environment. The clone, never the
        // shared original, becomes the frame that raises the error.
        Closure* clone = clone_closure(L, original);
        push_closure(L, clone);
        set_bare_env(L, lua_gettop(L));
        return 1;
    }

    // Lua original: keep it as-is (a bare env would break its own
    // GETIMPORT/GETGLOBAL) and hide the error behind our C frame instead.
    lua_pushvalue(L, oldIdx); // upvalue 1 = original
    lua_pushcclosurek(L, ProtectedMetamethodTrampoline, ("hookmetamethod"), 1, DispatchContinuation);

    int trampIdx = lua_gettop(L);
    set_bare_env(L, trampIdx);

    Closure* tramp = clvalue(index2addr(L, trampIdx));
    HideClosure(L, tramp);
    {
        std::unique_lock<std::shared_mutex> lk(Shared::ExecutorClosuresMutex);
        Shared::ExecutorClosures.insert(tramp);
    }

    return 1;
}

int clonefunction(lua_State* L)
{
    Closure* source = to_closure(L, 1);
    push_clone(L, source);
    return 1;
}

// target/hook are passed as explicit stack indices so callers outside
// the plain hookfunction(a, b) shape (hookmetamethod hands us the
// metamethod it pulled out of the middle of the stack) can drive the
// exact same hook logic. nothing is skipped or dropped.

void ensure_debug_traceback_hook(lua_State* L);
inline void ensure_error_hook(lua_State* L);

int hookfunction(lua_State* L, int targetIndex, int hookIndex)
{
    std::lock_guard<std::recursive_mutex> writeLk(g_hookWriteMutex);
    Closure* target = to_closure(L, targetIndex);
    Closure* hook = to_closure(L, hookIndex);
    if (ProtectedClosures.contains(target))
        luaL_error(L, ("hookfunction: target is protected"));
    if (target == hook)
    {
        push_clone(L, target);
        return 1;
    }

    // Hooking a C builtin requires disabling safeenv fastcalls on this thread's
    // globals and active Lua frames so LOP_FASTCALL routes through the hooked
    // closure instead of the VM's inline builtin table.
    if (target->isC)
    {
        lua_setsafeenv(L, LUA_GLOBALSINDEX, false);
        if (L->global && L->global->mainthread && L->global->mainthread->gt)
            L->global->mainthread->gt->safeenv = 0;
        for (CallInfo* ci = L->ci; ci >= L->base_ci; --ci)
        {
            if (ci->func && ttisfunction(ci->func))
            {
                Closure* frameCl = clvalue(ci->func);
                if (frameCl && frameCl->env)
                    frameCl->env->safeenv = 0;
            }
        }
    }

    // Lazily install debug.info / debug.traceback wrappers in-place so game
    // scripts cannot see hook frames without changing closure identity or C-stack depth.
    ensure_debug_info_hook(L);
    ensure_debug_traceback_hook(L);
    ensure_fenv_globals(L);

    HookRecord* recordPtr = nullptr;
    {
        std::unique_lock<std::shared_mutex> lk(HookRecordsMutex);
        recordPtr = &HookRecords[target];
        SyncHookedCClosureCountLocked();
    }
    HookRecord& record = *recordPtr;
    if (target->isC && IsInstanceMetamethodFunction(target->c.f))
        record.PreserveFrameIdentity = true;
    if (record.TargetRef == LUA_NOREF)
    {
        push_closure(L, target);
        record.TargetRef = lua_ref(L, -1);
        lua_pop(L, 1);
    }
    int previousRef = LUA_NOREF;
    if (record.OriginalRef == LUA_NOREF)
    {
        push_clone(L, target);

        record.OriginalRef = lua_ref(L, -1);
        record.OriginalClosure = to_closure(L, -1);
        lua_pop(L, 1);
    }
    else
    {
        lua_getref(L, record.OriginalRef);
        Closure* original = to_closure(L, -1);

        if (hook == original)
        {
            bool activeRestore = false;
            lua_Continuation savedCont = nullptr;
            if (target->isC && original->isC)
            {
                for (CallInfo* ci = L->ci; ci >= L->base_ci; --ci)
                {
                    if (ci->func && ttisfunction(ci->func) && clvalue(ci->func) == target)
                    {
                        activeRestore = true;
                        break;
                    }
                }
            }
            if (activeRestore)
            {
                savedCont = original->c.cont;
                PendingRestoreCont[target] = savedCont;
            }

            if (target->isC != original->isC)
            {
                auto targetWrapped = NewCClosureRefs.find(target);
                if (target->isC && !original->isC && targetWrapped != NewCClosureRefs.end())
                {
                    target->stacksize = LUA_MINSTACK;
                    target->preload = 0;
                    target->nupvalues = 0;
                    target->env = original->env;
                    target->c.f = NewCClosureDispatcher;
                    target->c.cont = DispatchContinuation;
                    set_closure_debugname(L, target, ("newcclosure"));
                    if (original->env)
                        luaC_objbarrier(L, target, original->env);
                }
                else
                {
                    lua_pop(L, 1);
                    luaL_error(L, ("hookfunction: incompatible closure layout"));
                }
            }
            else
            {
                copy_closure_body(L, target, original);

                if (target->isC)
                {
                    auto originalWrapped = NewCClosureRefs.find(original);
                    auto targetWrapped = NewCClosureRefs.find(target);

                    if (originalWrapped != NewCClosureRefs.end())
                    {
                        NewCClosureRefs[target] = {originalWrapped->second.FunctionRef, true};
                        WrappedClosures.insert(target);
                    }
                    else if (targetWrapped != NewCClosureRefs.end() &&
                             (targetWrapped->second.Reusable || targetWrapped->second.TemporaryInstallation))
                    {
                        NewCClosureRefs.erase(targetWrapped);
                        WrappedClosures.erase(target);
                    }
                }
            }

            for (auto& owned : record.Layers)
            {
                if (owned.Hook)
                {
                    UnhideClosure(L, owned.Hook);
                    auto wrappedOwned = NewCClosureRefs.find(owned.Hook);
                    if (wrappedOwned != NewCClosureRefs.end() && wrappedOwned->second.FunctionRef != LUA_NOREF)
                    {
                        lua_getref(L, wrappedOwned->second.FunctionRef);
                        if (lua_isfunction(L, -1))
                            UnhideClosure(L, clvalue(index2addr(L, -1)));
                        lua_pop(L, 1);
                    }
                }
                if (owned.HandleRef != LUA_NOREF)
                    lua_unref(L, owned.HandleRef);
                if (owned.BodyRef != LUA_NOREF)
                    lua_unref(L, owned.BodyRef);
                if (owned.HookRef != LUA_NOREF)
                    lua_unref(L, owned.HookRef);
            }
            record.HookRef = LUA_NOREF;

            lua_unref(L, record.OriginalRef);
            lua_unref(L, record.TargetRef);
            {
                std::unique_lock<std::shared_mutex> lk(HookRecordsMutex);
                HookRecords.erase(target);
                SyncHookedCClosureCountLocked();
            }
            {
                std::unique_lock<std::shared_mutex> lk(Shared::ExecutorClosuresMutex);
                Shared::ExecutorClosures.erase(target);
            }

            if (activeRestore)
                target->c.cont = DeferredRestoreContinuation;

            return 1;
        }

        lua_pop(L, 1);

        // hookfunction returns the body present at the moment of this
        // hook, while restorefunction retains the first unhooked body.
        if (record.HookRef != LUA_NOREF && (!target->isC || target->c.f == HookCDispatcher))
        {
            lua_getref(L, record.HookRef);
            Closure* prevHook = to_closure(L, -1);
            lua_pop(L, 1);
            push_clone(L, prevHook);
        }
        else
        {
            push_clone(L, target);
        }
        previousRef = lua_ref(L, -1);
        Closure* previousBody = clvalue(index2addr(L, -1));
        lua_pop(L, 1);
        if (!record.Layers.empty())
            record.Layers.back().ForwardBody = previousBody;
        if (!target->isC && target->l.p)
            HookProtoRecords.erase(target->l.p);
        // The old hook stays anchored in its layer until that layer is removed.
    }

    lua_pushvalue(L, hookIndex);
    record.HookRef = lua_ref(L, -1);
    lua_pop(L, 1);

    int bodyRef = previousRef;
    if (bodyRef == LUA_NOREF)
    {
        lua_getref(L, record.OriginalRef);
        bodyRef = lua_ref(L, -1);
        lua_pop(L, 1);
    }

    HookLayer layer;
    layer.BodyRef = bodyRef;
    lua_getref(L, bodyRef);
    layer.Body = clvalue(index2addr(L, -1));
    lua_pop(L, 1);
    layer.HookRef = record.HookRef;
    layer.Hook = hook;

    const std::string guid = MakeHookGuid();
    lua_pushlstring(L, guid.data(), guid.size());
    layer.HandleRef = lua_ref(L, -1);
    lua_pop(L, 1);
    record.Layers.push_back(layer);

    if (target->isC)
    {
        // A compatible C body can run in the target's own activation.
        // Keep external wrapper bindings separate from inline upvalues;
        // a zero-upvalue native allocation cannot hold a wrapper's slot.
        {
            std::unique_lock<std::shared_mutex> ncLk(NewCClosureMutex);
            auto installed = NewCClosureRefs.find(target);
            if (installed != NewCClosureRefs.end() && installed->second.TemporaryInstallation)
            {
                NewCClosureRefs.erase(installed);
                WrappedClosures.erase(target);
            }
        }
        int wrappedHookFnRef = LUA_NOREF;
        bool nativeTarget = false;
        {
            std::shared_lock<std::shared_mutex> ncLk(NewCClosureMutex);
            auto wrappedHook = NewCClosureRefs.find(hook);
            if (wrappedHook != NewCClosureRefs.end())
                wrappedHookFnRef = wrappedHook->second.FunctionRef;
            nativeTarget = record.OriginalClosure && record.OriginalClosure->isC &&
                           !NewCClosureRefs.contains(record.OriginalClosure);
        }
        const bool directC = nativeTarget && hook->isC && !HookRecords.contains(hook);
        if (directC && wrappedHookFnRef != LUA_NOREF && hook->c.f == NewCClosureDispatcher)
        {
            target->stacksize = hook->stacksize;
            target->preload = hook->preload;
            target->nupvalues = 0;
            target->env = record.OriginalClosure->env;
            target->c.cont = static_cast<lua_Continuation>(hook->c.cont);
            target->c.debugname = clone_tstring(L, record.OriginalClosure->c.debugname);
            if (target->env)
                luaC_objbarrier(L, target, target->env);
            if (target->c.debugname)
                luaC_objbarrier(L, target, target->c.debugname);
            {
                std::unique_lock<std::shared_mutex> ncLk(NewCClosureMutex);
                NewCClosureRefs[target] = {wrappedHookFnRef, false, true};
                if (!record.PreserveFrameIdentity)
                    WrappedClosures.insert(target);
            }
            target->c.f = NewCClosureDispatcher;
        }
        else if (directC && hook->nupvalues <= record.OriginalClosure->nupvalues)
        {
            copy_closure_body(L, target, hook);
            target->env = record.OriginalClosure->env;
            target->c.debugname = clone_tstring(L, record.OriginalClosure->c.debugname);
            if (target->env)
                luaC_objbarrier(L, target, target->env);
            if (target->c.debugname)
                luaC_objbarrier(L, target, target->c.debugname);
        }
        else
        {
            target->c.f = HookCDispatcher;
            target->c.cont = DispatchContinuation;
        }
    }
    else
    {
        // own dispatcher proto per target, carrying the original proto's
        // debugname so debug.info(f, "n") matches the pre-hook name
        // natively (Function Type Conversion) with zero interception
        lua_getref(L, record.OriginalRef);
        Closure* original = to_closure(L, -1);
        Proto* nameSource = original->isC ? nullptr : original->l.p;
        lua_pop(L, 1);

        Proto* dispatcher = make_hook_dispatcher_proto(L, nameSource);
        HookProtoRecords[dispatcher] = record.HookRef;

        target->stacksize = dispatcher->maxstacksize;
        target->preload = 0;
        target->nupvalues = 0;
        target->env = L->gt;
        target->l.p = dispatcher;
        luaC_objbarrier(L, target, L->gt);
        luaC_objbarrier(L, target, dispatcher);

        lua_pop(L, 1); // loader closure
    }

    if (!record.PreserveFrameIdentity)
    {
        std::unique_lock<std::shared_mutex> lk(Shared::ExecutorClosuresMutex);
        Shared::ExecutorClosures.insert(target);
    }
    HideClosure(L, hook);
    auto wrappedHookForHide = NewCClosureRefs.find(hook);
    if (wrappedHookForHide != NewCClosureRefs.end() && wrappedHookForHide->second.FunctionRef != LUA_NOREF)
    {
        lua_getref(L, wrappedHookForHide->second.FunctionRef);
        if (lua_isfunction(L, -1))
            HideClosure(L, clvalue(index2addr(L, -1)));
        lua_pop(L, 1);
    }
    lua_getref(L, previousRef != LUA_NOREF ? previousRef : record.OriginalRef);
    lua_getref(L, record.Layers.back().HandleRef);
    return 2;
}

// plain lua_CFunction entry point for the hookfunction/hookfunc/
// replaceclosure globals — target at 1, hook at 2.
int hookfunction(lua_State* L)
{

    return hookfunction(L, 1, 2);
}
int restorefunction(lua_State* L)
{
    std::lock_guard<std::recursive_mutex> writeLk(g_hookWriteMutex);
    const int argCount = lua_gettop(L);
    HookRecord* record = nullptr;
    HookLayer* layer = nullptr;

    if (lua_type(L, 1) == LUA_TSTRING)
    {
        for (auto& entry : HookRecords)
        {
            for (auto& candidate : entry.second.Layers)
            {
                if (!candidate.Removed && LayerHasHandle(L, candidate, 1))
                {
                    record = &entry.second;
                    layer = &candidate;
                    break;
                }
            }
            if (layer)
                break;
        }

        // A handle whose layer was already removed is a successful no-op.
        if (!record)
        {
            lua_pushboolean(L, false);
            return 1;
        }

        if (argCount >= 2 && !lua_isnil(L, 2))
        {
            Closure* wanted = to_closure(L, 2);
            lua_getref(L, record->TargetRef);
            Closure* owner = clvalue(index2addr(L, -1));
            lua_pop(L, 1);
            if (owner != wanted)
                luaL_error(L, ("restorefunction: handle does not belong to this function"));
        }
    }
    else
    {
        Closure* target = to_closure(L, 1);
        auto it = HookRecords.find(target);
        if (it == HookRecords.end() || it->second.OriginalRef == LUA_NOREF)
            luaL_error(L, ("restorefunction: function is not hooked"));
        record = &it->second;

        if (argCount >= 2 && lua_type(L, 2) == LUA_TSTRING)
        {
            for (auto& candidate : record->Layers)
            {
                if (!candidate.Removed && LayerHasHandle(L, candidate, 2))
                {
                    layer = &candidate;
                    break;
                }
            }
            if (!layer)
                luaL_error(L, ("restorefunction: handle is not a live hook on this function"));
        }
    }

    if (layer)
    {
        bool wasTop = false;
        for (auto it = record->Layers.rbegin(); it != record->Layers.rend(); ++it)
        {
            if (it->Removed)
                continue;
            wasTop = (&*it == layer);
            break;
        }
        layer->Removed = true;

        if (layer->ForwardBody && layer->Body)
        {
            for (auto& later : record->Layers)
            {
                if (later.Removed)
                    continue;
                RepointHookUpvalues(L, later.Hook, layer->ForwardBody, layer->Body);
                RepointHookUpvalues(L, later.Body, layer->ForwardBody, layer->Body);
            }
        }

        if (wasTop)
        {
            HookLayer* previous = nullptr;
            for (auto it = record->Layers.rbegin(); it != record->Layers.rend(); ++it)
            {
                if (!it->Removed)
                {
                    previous = &*it;
                    break;
                }
            }

            if (previous)
            {
                record->HookRef = previous->HookRef;
                lua_getref(L, record->TargetRef);
                Closure* hooked = clvalue(index2addr(L, -1));
                lua_pop(L, 1);
                if (!hooked->isC && hooked->l.p)
                    HookProtoRecords[hooked->l.p] = previous->HookRef;
                lua_pushboolean(L, true);
                return 1;
            }

            layer = nullptr;
        }
        else
        {
            lua_pushboolean(L, true);
            return 1;
        }
    }

    lua_getref(L, record->TargetRef);
    Closure* target = clvalue(index2addr(L, -1));
    lua_pop(L, 1);

    if (!target->isC && target->l.p)
        HookProtoRecords.erase(target->l.p);

    lua_getref(L, record->OriginalRef);
    Closure* original = to_closure(L, -1);

    if (target->isC != original->isC)
    {
        auto targetWrapped = NewCClosureRefs.find(target);
        if (target->isC && !original->isC && targetWrapped != NewCClosureRefs.end())
        {
            target->stacksize = LUA_MINSTACK;
            target->preload = 0;
            target->nupvalues = 0;
            target->env = original->env;
            target->c.f = NewCClosureDispatcher;
            target->c.cont = DispatchContinuation;
            set_closure_debugname(L, target, ("newcclosure"));
            if (original->env)
                luaC_objbarrier(L, target, original->env);
            lua_pop(L, 1);
        }
        else
        {
            lua_pop(L, 1);
            luaL_error(L, ("restorefunction: incompatible closure layout"));
        }
    }
    else
    {
        copy_closure_body(L, target, original);
        if (target->isC)
        {
            auto originalWrapped = NewCClosureRefs.find(original);
            auto targetWrapped = NewCClosureRefs.find(target);

            if (originalWrapped != NewCClosureRefs.end())
            {
                NewCClosureRefs[target] = {originalWrapped->second.FunctionRef, true};
                WrappedClosures.insert(target);
            }
            else if (targetWrapped != NewCClosureRefs.end() &&
                     (targetWrapped->second.Reusable || targetWrapped->second.TemporaryInstallation))
            {
                NewCClosureRefs.erase(targetWrapped);
                WrappedClosures.erase(target);
            }
        }
        lua_pop(L, 1);
    }

    for (auto& owned : record->Layers)
    {
        if (owned.Hook)
        {
            UnhideClosure(L, owned.Hook);
            auto wrappedOwned = NewCClosureRefs.find(owned.Hook);
            if (wrappedOwned != NewCClosureRefs.end() && wrappedOwned->second.FunctionRef != LUA_NOREF)
            {
                lua_getref(L, wrappedOwned->second.FunctionRef);
                if (lua_isfunction(L, -1))
                    UnhideClosure(L, clvalue(index2addr(L, -1)));
                lua_pop(L, 1);
            }
        }
        if (owned.HandleRef != LUA_NOREF)
            lua_unref(L, owned.HandleRef);
        if (owned.BodyRef != LUA_NOREF)
            lua_unref(L, owned.BodyRef);
        if (owned.HookRef != LUA_NOREF)
            lua_unref(L, owned.HookRef);
    }
    record->HookRef = LUA_NOREF;
    lua_unref(L, record->OriginalRef);
    lua_unref(L, record->TargetRef);
    {
        std::unique_lock<std::shared_mutex> lk(HookRecordsMutex);
        HookRecords.erase(HookRecords.find(target));
        SyncHookedCClosureCountLocked();
    }

    lua_pushboolean(L, true);
    return 1;
}

int newcclosure(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TFUNCTION);

    Closure* closure = clvalue(index2addr(L, 1));

    if (closure->isC)
    {

        lua_pushvalue(L, 1);
        return 1;
    }

    ensure_debug_info_hook(L);
    ensure_debug_traceback_hook(L);
    ensure_fenv_globals(L);
    HideClosure(L, closure);

    const char* debugname = lua_isstring(L, 2) ? lua_tostring(L, 2) : ("newcclosure");

    lua_pushvalue(L, 1);

    lua_pushcclosurek(L, NewCClosureDispatcher, debugname, 1, DispatchContinuation);

    Closure* wrapper = clvalue(index2addr(L, -1));

    lua_pushvalue(L, 1);

    const int fnRef = lua_ref(L, -1);

    lua_pop(L, 1);

    {
        std::unique_lock<std::shared_mutex> lk(NewCClosureMutex);
        NewCClosureRefs[wrapper] = {fnRef, true};
        WrappedClosures.insert(wrapper);
    }

    wrapper->env = closure->env;

    {
        std::unique_lock<std::shared_mutex> lk(Shared::ExecutorClosuresMutex);
        Shared::ExecutorClosures.insert(wrapper);
    }
    return 1;
}

int isnewcclosure(lua_State* L)
{

    luaL_checktype(L, 1, LUA_TFUNCTION);
    Closure* closure = clvalue(index2addr(L, 1));
    lua_pushboolean(L, WrappedClosures.count(closure) > 0);
    return 1;
}

int getwrappedoriginal(lua_State* L)
{
    if (lua_type(L, 1) != LUA_TFUNCTION)
    {
        lua_pushnil(L);
        return 1;
    }

    Closure* closure = clvalue(index2addr(L, 1));
    int ref = LUA_NOREF;
    {
        std::shared_lock<std::shared_mutex> lk(NewCClosureMutex);
        auto it = NewCClosureRefs.find(closure);
        if (it != NewCClosureRefs.end())
            ref = it->second.FunctionRef;
    }

    if (ref == LUA_NOREF)
    {
        lua_pushnil(L);
        return 1;
    }

    lua_getref(L, ref);
    return 1;
}
int isfunctionhooked(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TFUNCTION);
    Closure* closure = clvalue(index2addr(L, 1));
    std::shared_lock<std::shared_mutex> lk(HookRecordsMutex);
    auto it = HookRecords.find(closure);
    lua_pushboolean(L, it != HookRecords.end() && it->second.OriginalRef != LUA_NOREF);
    return 1;
}

int isfunctionprotected(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TFUNCTION);
    Closure* closure = clvalue(index2addr(L, 1));
    std::lock_guard<std::recursive_mutex> lk(g_hookWriteMutex);
    lua_pushboolean(L, ProtectedClosures.contains(closure));
    return 1;
}

inline int FinishLoadstring(lua_State* L, const std::string& Bytecode, const char* ChunkName)
{
    if (luau_load(L, ChunkName, Bytecode.data(), Bytecode.size(), 0) != LUA_OK)
    {
        LOGF("Loadstring", "Load failed: %s", lua_tostring(L, -1));
        lua_pushnil(L);
        lua_insert(L, -2);
        return 2;
    }

    Closure* cls = clvalue(luaA_toobject(L, -1));
    if (cls && !cls->isC && cls->l.p)
        task_scheduler::SetProtoCapabilities(cls->l.p, &MaxCapabilities);

    LOG_TRACE("Loadstring", "Loaded %zu byte bytecode", Bytecode.size());
    return 1;
}

int LoadstringDispatchContinuation(lua_State* L, int)
{
    return lua_gettop(L);
}

bool FirstArgIsRawStack(lua_State* L)
{
    if (lua_type(L, 1) != LUA_TFUNCTION)
        return false;

    if (lua_tocfunction(L, 1) == Debug::debug_getstack)
        return true;

    lua_getfield(L, LUA_GLOBALSINDEX, ("getstack"));
    bool matches = lua_rawequal(L, -1, 1) != 0;
    lua_pop(L, 1);
    if (matches)
        return true;

    lua_getfield(L, LUA_GLOBALSINDEX, ("debug"));
    if (lua_istable(L, -1))
    {
        lua_getfield(L, -1, ("getstack"));
        matches = lua_rawequal(L, -1, 1) != 0;
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
    return matches;
}

void LoadstringRawRefDtor(lua_State* L, void* data)
{
    int* ref = static_cast<int*>(data);
    if (ref && *ref != LUA_NOREF)
    {
        lua_unref(L, *ref);
        *ref = LUA_NOREF;
    }
}

int LoadstringDispatch(lua_State* L);

int PushLoadstringWrapper(lua_State* L, const std::string& Source, const std::string& ChunkName,
                          const std::string& Bytecode)
{
    lua_pushlstring(L, Source.data(), Source.size());
    lua_pushlstring(L, ChunkName.data(), ChunkName.size());

    if (FinishLoadstring(L, Bytecode, ChunkName.c_str()) == 2)
    {
        lua_remove(L, -4); // source
        lua_remove(L, -3); // chunk name
        return 2;
    }

    int* rawRef = static_cast<int*>(lua_newuserdatadtor(L, sizeof(int), LoadstringRawRefDtor));
    *rawRef = LUA_NOREF;

    lua_pushcclosurek(L, LoadstringDispatch, ("loadstring"), 4, LoadstringDispatchContinuation);
    return 1;
}

int LoadstringDispatch(lua_State* L)
{
    const int argc = lua_gettop(L);
    const bool useRawStack = FirstArgIsRawStack(L);
    int* rawRefSlot = static_cast<int*>(lua_touserdata(L, lua_upvalueindex(4)));

    if (useRawStack && rawRefSlot && *rawRefSlot == LUA_NOREF)
    {
        size_t sourceLen = 0;
        const char* rawSource = lua_tolstring(L, lua_upvalueindex(1), &sourceLen);
        std::string Source(rawSource ? rawSource : "", rawSource ? sourceLen : 0);
        const char* rawChunkName = lua_tostring(L, lua_upvalueindex(2));
        std::string ChunkName(rawChunkName ? rawChunkName : ("@Script"));

        std::string RawBytecode = Execution::CompileScript(Source, 0);
        int pushed = FinishLoadstring(L, RawBytecode, ChunkName.c_str());
        if (pushed == 2)
        {
            const char* error = lua_tostring(L, -1);
            luaL_error(L, ("%s"), error ? error : ("raw-stack loadstring failed"));
            return 0;
        }

        *rawRefSlot = lua_ref(L, -1);
        lua_pop(L, 1);
    }

    lua_rawcheckstack(L, 1);
    if (useRawStack && rawRefSlot && *rawRefSlot != LUA_NOREF)
        lua_getref(L, *rawRefSlot);
    else
        lua_pushvalue(L, lua_upvalueindex(3));

    lua_insert(L, 1);
    return lua_callyieldable(L, argc, LUA_MULTRET);
}

Closure* loadstring_inner_closure(Closure* fn)
{
    if (!fn || !fn->isC || fn->c.f != LoadstringDispatch)
        return nullptr;

    TValue* inner = &fn->c.upvals[2];
    if (!ttisfunction(inner))
        return nullptr;

    return clvalue(inner);
}

int loadstring(lua_State* L)
{
    size_t sourceLen = 0;
    const char* rawSource = luaL_checklstring(L, 1, &sourceLen);
    std::string Source(rawSource, sourceLen);
    std::string ChunkName = luaL_optstring(L, 2, ("@Script"));

    LOG_TRACE("Loadstring", "Compiling %zu bytes (head=%.60s)", sourceLen, Source.c_str());

    std::string CachedBytecode;
    if (Execution::TryGetCachedBytecode(Source, CachedBytecode))
        return FinishLoadstring(L, CachedBytecode, ChunkName.c_str());

    if (sourceLen >= 16384 && lua_isyieldable(L))
    {
        return Yielding::YieldExecution(
            L,
            [Source = std::move(Source), ChunkName = std::move(ChunkName)]() mutable -> std::function<int(lua_State*)>
            {
                std::string Bytecode = Execution::CompileScript(Source);
                return [ChunkName = std::move(ChunkName), Bytecode = std::move(Bytecode)](lua_State* L) -> int
                { return FinishLoadstring(L, Bytecode, ChunkName.c_str()); };
            });
    }

    std::string Bytecode = Execution::CompileScript(Source);
    return FinishLoadstring(L, Bytecode, ChunkName.c_str());
}

// detection fix: Function Type Conversion
//
// hookfunction swaps the proto of a Lua target, which changes what
// debug.info(f, "n") reports. The wrapper resolves name lookups for
// hooked functions against the saved original closure instead.
//
// setstackhidden rides the same wrapper: db_info walks levels straight
// off the CallInfo chain, so the VM-side filter never sees it. The
// wrapper rewrites the level to skip frames that were marked hidden,
// which makes a hidden frame indistinguishable from one that does not
// exist to anything querying through debug.info.

static inline int frame_is_hidden_ci(lua_State* L1, CallInfo* ci)
{
    if (!ci || !ci->func || !ttisfunction(ci->func))
        return 0;
    Closure* cl = clvalue(ci->func);
    if (HiddenClosures.contains(cl))
        return 1;
    // If this frame is a hooked target trampoline AND its saved original body
    // is active higher on the same stack, hide the trampoline so callers see
    // the exact original stack depth (no extra frame).
    auto it = HookRecords.find(cl);
    if (it != HookRecords.end() && it->second.OriginalClosure && L1)
    {
        Closure* orig = it->second.OriginalClosure;
        for (CallInfo* above = ci + 1; above <= L1->ci; ++above)
        {
            if (above->func && ttisfunction(above->func) && clvalue(above->func) == orig)
                return 1;
        }
    }
    if (L1 && L1->base_ci)
    {
        for (CallInfo* below = ci - 1; below > L1->base_ci; --below)
        {
            if (!below->func || !ttisfunction(below->func))
                continue;
            auto rec = HookRecords.find(clvalue(below->func));
            if (rec != HookRecords.end() && rec->second.PreserveFrameIdentity && rec->second.OriginalClosure)
            {
                Closure* orig = rec->second.OriginalClosure;
                for (CallInfo* above = ci + 1; above <= L1->ci; ++above)
                {
                    if (above->func && ttisfunction(above->func) && clvalue(above->func) == orig)
                        return 1;
                }
            }
        }
    }
    return 0;
}

// Maps the caller's stack level onto the level the real db_info must be
// handed so it lands on the same visible frame the caller asked for.
// Returns -1 when no visible frame is left at that depth.
//
// db_info resolves level 0 as its own C frame, level 1 as the function
// that called debug.info - the dispatcher proto relies on that by using
// debug.info(1, "f") to fetch itself.
static inline int remap_debug_info_level(lua_State* L, lua_State* L1, int level)
{
    if (level < 0)
        return -1;

    // level 0 is the debug.info frame itself: no caller-visible state,
    // never hidden, and it does not shift when this wrapper appears.
    if (level == 0)
        return 0;

    const int maxLevel = int(L1->ci - L1->base_ci);
    if (maxLevel <= 0)
        return -1;

    if (L1 == L)
    {
        // OrigDebugInfoFn is invoked directly in this C frame, so frame j
        // below us is level j with zero extra C-frame shift.
        // Frame 1 is the caller itself - never skipped (the hook dispatcher
        // queries its own frame).
        for (int j = 1; j < maxLevel; ++j)
        {
            if (j > 1 && frame_is_hidden_ci(L, L->ci - j))
                continue;
            if (--level == 0)
                return j;
        }
        return -1;
    }

    // Another thread: the wrapper frame lives on L, not on L1, so the
    // caller's levels line up with L1's directly - no +1. Level 0 on a
    // foreign thread is that thread's running function.
    for (int n = 0; n < maxLevel; ++n)
    {
        if (n > 0 && frame_is_hidden_ci(L1, L1->ci - n))
            continue;
        if (level-- == 0)
            return n;
    }
    return -1;
}

static int debug_info_wrapper(lua_State* L)
{
    const int top = lua_gettop(L);
    Closure* frameIdentity = nullptr;

    // An OTH hook callback runs on an isolated hook thread, but stack-level
    // queries from that callback must observe the original calling thread.
    // Level 1 there is the intercepted C closure (the hook frame), so the
    // callback's level N maps to original-thread level N - 1. Native db_info
    // already supports inspecting another thread and restores its stack top.
    if (!lua_isthread(L, 1) && lua_isnumber(L, 1))
    {
        lua_State* OriginalThread = Oth::GetOriginalThread(L);
        const int requested = static_cast<int>(lua_tointeger(L, 1));
        if (OriginalThread && requested > 0)
        {
            std::string fakeFrameName;
            int fakeFrameLine = 0;
            int fakeFrameFuncRef = LUA_NOREF;
            const bool useFakeFrame =
                requested >= 2 && Oth::TryGetFakeFrame(L, requested, fakeFrameName, fakeFrameLine, &fakeFrameFuncRef);
            if (!useFakeFrame)
            {
                lua_rawcheckstack(L, 2);
                luaC_threadbarrier(L);
                L->top->value.gc = reinterpret_cast<GCObject*>(OriginalThread);
                L->top->tt = LUA_TTHREAD;
                ++L->top;
                lua_insert(L, 1); // [thread, level, options...]
                lua_pushinteger(L, requested - 1);
                lua_replace(L, 2);

                int results = 0;
                if (OrigDebugInfoFn)
                {
                    results = OrigDebugInfoFn(L);
                }
                else
                {
                    const int nargs = lua_gettop(L);
                    lua_rawgetfield(L, LUA_REGISTRYINDEX, ("__orion_orig_dbg_info"));
                    lua_insert(L, 1);
                    lua_call(L, nargs, LUA_MULTRET);
                    results = lua_gettop(L);
                }
                return results;
            }
        }
    }

    // ProtoProxy: inactive protos answer debug.info directly.
    if (lua_type(L, 1) == LUA_TUSERDATA && Debug::debug_is_proto_proxy(L, 1))
    {
        const char* options = lua_type(L, 2) == LUA_TSTRING ? lua_tostring(L, 2) : "";
        return Debug::push_proto_proxy_info(L, 1, options);
    }

    int fnIdx = 0;
    if (lua_isfunction(L, 1))
        fnIdx = 1;
    else if (lua_isthread(L, 1) && lua_isfunction(L, 2))
        fnIdx = 2;

    bool hasFakeFrame = false;
    std::string fakeFrameName;
    int fakeFrameLine = 0;
    int fakeFrameFuncRef = LUA_NOREF;
    const char* fakeFrameWhat = nullptr;
    if (fnIdx != 0)
    {
        Closure* fn = clvalue(index2addr(L, fnIdx));

        // a closure hidden by setstackhidden must not resolve at all;
        // answer exactly like db_info does for an out-of-range value
        if (HiddenClosures.contains(fn))
            return 0;

        // A loadstring wrapper is a C closure around the real chunk; resolve
        // info against the chunk so source/what/name describe the chunk, and
        // let frameIdentity restore the wrapper for any function result.
        if (Closure* inner = loadstring_inner_closure(fn))
        {
            frameIdentity = fn;
            push_closure(L, inner);
            lua_replace(L, fnIdx);
        }

        auto it = HookRecords.find(fn);
        if (it != HookRecords.end() && it->second.OriginalRef != LUA_NOREF && it->second.OriginalClosure &&
            fn->isC == it->second.OriginalClosure->isC)
        {
            frameIdentity = fn;
            lua_getref(L, it->second.OriginalRef);
            lua_replace(L, fnIdx);
        }
    }
    else
    {
        const int levelIdx = lua_isthread(L, 1) ? 2 : 1;
        if (lua_isnumber(L, levelIdx))
        {
            lua_State* L1 = lua_isthread(L, 1) ? lua_tothread(L, 1) : L;
            const int requested = (int)lua_tointeger(L, levelIdx);
            const int mapped = remap_debug_info_level(L, L1, requested);

            if (mapped < 0)
            {
                if (requested >= 2 &&
                    Oth::TryGetFakeFrame(L1, requested, fakeFrameName, fakeFrameLine, &fakeFrameFuncRef) &&
                    fakeFrameFuncRef != LUA_NOREF)
                {
                    hasFakeFrame = true;
                    if (lua_type(L, levelIdx + 1) == LUA_TSTRING)
                        fakeFrameWhat = lua_tostring(L, levelIdx + 1);
                    lua_getref(L, fakeFrameFuncRef);
                    lua_replace(L, levelIdx);
                }
                else if (requested >= 0)
                    return 0;
            }
            else
            {
                const int physicalLevel = mapped;
                if (Oth::TryGetFakeFrame(L1, requested, fakeFrameName, fakeFrameLine, &fakeFrameFuncRef))
                {
                    hasFakeFrame = true;
                    if (lua_type(L, levelIdx + 1) == LUA_TSTRING)
                        fakeFrameWhat = lua_tostring(L, levelIdx + 1);
                }
                if (physicalLevel >= 0 && physicalLevel < L1->ci - L1->base_ci)
                {
                    CallInfo* frame = L1->ci - physicalLevel;
                    if (frame->func && ttisfunction(frame->func))
                    {
                        Closure* body = clvalue(frame->func);
                        // Calling a metamethod's saved body from its hook is
                        // still an activation of that same shared metamethod.
                        // Resolve its identity through the active caller only;
                        // standalone calls to the saved clone keep their identity.
                        for (CallInfo* caller = frame - 1; caller > L1->base_ci; --caller)
                        {
                            if (!caller->func || !ttisfunction(caller->func))
                                continue;
                            Closure* target = clvalue(caller->func);
                            auto record = HookRecords.find(target);
                            if (record != HookRecords.end() && record->second.PreserveFrameIdentity &&
                                record->second.OriginalClosure == body)
                            {
                                frameIdentity = target;
                                break;
                            }
                        }
                    }
                }

                lua_pushinteger(L, mapped);
                lua_replace(L, levelIdx);
            }
        }
    }

    // Invoke native db_info directly in this C frame so L->nCcalls and
    // level 0 identity remain 100% identical to unhooked Roblox.
    int results = 0;
    if (OrigDebugInfoFn)
    {
        results = OrigDebugInfoFn(L);
    }
    else
    {
        const int nargs = top;
        lua_rawgetfield(L, LUA_REGISTRYINDEX, ("__orion_orig_dbg_info"));
        lua_insert(L, 1);
        lua_call(L, nargs, LUA_MULTRET);
        results = lua_gettop(L);
    }
    const int retBase = lua_gettop(L) - results + 1;
    if (frameIdentity && results > 0)
    {
        for (int i = retBase; i < retBase + results; ++i)
        {
            if (lua_isfunction(L, i))
            {
                push_closure(L, frameIdentity);
                lua_replace(L, i);
            }
        }
    }
    if (hasFakeFrame && fakeFrameWhat && results > 0)
    {
        if (fakeFrameFuncRef != LUA_NOREF)
        {
            lua_getref(L, fakeFrameFuncRef);
            lua_pushstring(L, fakeFrameWhat);
            int fakeResCount = 0;
            if (OrigDebugInfoFn)
            {
                lua_pushvalue(L, -2);
                lua_pushvalue(L, -2);
                const int before = lua_gettop(L) - 2;
                fakeResCount = OrigDebugInfoFn(L);
                const int fakeBase = before + 1;
                if (fakeResCount == results)
                {
                    for (int k = 0; k < results; ++k)
                    {
                        lua_pushvalue(L, fakeBase + k);
                        lua_replace(L, retBase + k);
                    }
                }
                lua_settop(L, retBase + results - 1);
            }
            else
            {
                lua_pop(L, 2);
            }
        }

        int resIdx = retBase;
        for (int i = 0; fakeFrameWhat[i] && resIdx < retBase + results; ++i)
        {
            if (fakeFrameWhat[i] == 'a')
                resIdx += 2;
            else if (fakeFrameWhat[i] == 'n')
            {
                if (!fakeFrameName.empty())
                {
                    lua_pushlstring(L, fakeFrameName.data(), fakeFrameName.size());
                    lua_replace(L, resIdx);
                }
                resIdx += 1;
            }
            else if (fakeFrameWhat[i] == 'l')
            {
                lua_pushinteger(L, fakeFrameLine);
                lua_replace(L, resIdx);
                resIdx += 1;
            }
            else if (fakeFrameWhat[i] == 'f' && fakeFrameFuncRef != LUA_NOREF)
            {
                lua_getref(L, fakeFrameFuncRef);
                lua_replace(L, resIdx);
                resIdx += 1;
            }
            else
                resIdx += 1;
        }
    }
    return results;
}

// setstackhidden -> debug.traceback
//
// The VM-side filter only reaches tracebacks built by the copy of Luau
// that ships in this module. Scripts run on the game's state, whose
// luaL_traceback has no such hook, so hiding has to happen on the way
// back out of the original debug.traceback.
//
// luaL_traceback emits exactly one line per non-C frame in start-level
// order, after an optional "message\n" header. The wrapper walks the same
// frames, records which of them are hidden, then drops those lines from
// the returned string - but only after every surviving frame line is
// verified against the text the original produced. If the layout does
// not match what this walk predicted, the original string is handed back
// untouched rather than mutilated.
static int debug_traceback_wrapper(lua_State* L)
{
    const int top = lua_gettop(L);

    const int threadArg = lua_isthread(L, 1) ? 1 : 0;
    lua_State* L1 = threadArg ? lua_tothread(L, 1) : L;
    const int levelIdx = threadArg + 2;
    const bool sameThread = (L1 == L);

    // level exactly as db_traceback would read it
    int requested = sameThread ? 1 : 0;
    if (levelIdx <= top && !lua_isnoneornil(L, levelIdx) && lua_isnumber(L, levelIdx))
        requested = (int)lua_tointeger(L, levelIdx);

    const int walkStart = requested;

    int results = 0;
    if (OrigDebugTracebackFn)
    {
        results = OrigDebugTracebackFn(L);
    }
    else
    {
        const int nargs = lua_gettop(L);
        lua_rawgetfield(L, LUA_REGISTRYINDEX, ("__orion_orig_dbg_traceback"));
        lua_insert(L, 1);
        lua_call(L, nargs, LUA_MULTRET);
        results = lua_gettop(L);
    }

    if (results < 1)
        return results;
    const int retIdx = lua_gettop(L) - results + 1;
    if (lua_type(L, retIdx) != LUA_TSTRING)
        return results;

    // frames the original is about to print, in output order. Only the
    // "source[:line]" part of each line is recorded - the name segment
    // depends on getfuncname, which does not have to agree between this
    // copy of the VM and the one the game runs, and it plays no part in
    // alignment anyway.
    std::vector<std::string> prefixes;
    std::vector<std::string> formattedLines;
    std::vector<bool> hidden;
    {
        lua_Debug ar;
        for (int i = walkStart; lua_getinfo(L1, i, "fsln", &ar); ++i)
        {
            bool isHidden = false;
            const char* fallbackName = nullptr;
            if (lua_isfunction(L1, -1))
            {
                Closure* cl = clvalue(index2addr(L1, -1));
                isHidden = cl && HiddenClosures.contains(cl);
                if (!isHidden && cl && !cl->isC && cl->l.p && cl->l.p->debugname)
                    fallbackName = getstr(cl->l.p->debugname);
            }
            lua_pop(L1, 1);

            if (ar.what && strcmp(ar.what, "C") == 0)
                continue;

            std::string line;
            if (ar.source)
                line += ar.short_src;
            if (ar.currentline > 0)
            {
                line += ':';
                line += std::to_string(ar.currentline);
            }

            std::string fmtLine = "Script '";
            fmtLine += (ar.short_src ? ar.short_src : "Script");
            fmtLine += "'";
            if (ar.currentline > 0)
            {
                fmtLine += ", Line ";
                fmtLine += std::to_string(ar.currentline);
            }
            const char* fnName = (ar.name && ar.name[0]) ? ar.name : fallbackName;
            if (fnName && fnName[0])
            {
                fmtLine += " - function ";
                fmtLine += fnName;
            }

            prefixes.push_back(line);
            formattedLines.push_back(std::move(fmtLine));
            hidden.push_back(isHidden);
        }
    }

    size_t len = 0;
    const char* raw = lua_tolstring(L, retIdx, &len);
    const std::string original(raw, len);

    // Roblox's native debug.traceback omits executor loadstring frames and returns
    // "Stack Begin\nStack End" with no frames in between. Fill them in from Luau
    // frame info while still filtering out any hidden closures.
    static const char EmptyStackMarker[] = "Stack Begin\nStack End";
    const size_t markerPos = original.find(EmptyStackMarker);
    if (markerPos != std::string::npos && !formattedLines.empty())
    {
        std::string rebuilt = original.substr(0, markerPos + sizeof("Stack Begin\n") - 1);
        for (size_t k = 0; k < formattedLines.size(); ++k)
        {
            if (!hidden[k])
            {
                rebuilt += formattedLines[k];
                rebuilt += '\n';
            }
        }
        rebuilt += original.substr(markerPos + sizeof("Stack Begin\n") - 1);
        lua_pushlstring(L, rebuilt.data(), rebuilt.size());
        lua_replace(L, retIdx);
        return results;
    }

    bool anyHidden = false;
    for (bool h : hidden)
        anyHidden = anyHidden || h;
    if (!anyHidden || prefixes.empty())
        return results;

    if (original.empty() || original.back() != '\n')
        return results;

    std::vector<std::string> lines;
    {
        size_t start = 0;
        while (true)
        {
            size_t nl = original.find('\n', start);
            if (nl == std::string::npos)
            {
                lines.push_back(original.substr(start));
                break;
            }
            lines.push_back(original.substr(start, nl - start));
            start = nl + 1;
        }
    }
    if (!lines.empty() && lines.back().empty())
        lines.pop_back(); // artefact of the terminating newline

    const size_t frameCount = prefixes.size();
    if (lines.size() < frameCount)
        return results;

    // every frame line has to be our prefix, optionally followed by
    // " function <name>". Anything else means the layout is not the one
    // this walk predicted, and the original string is returned untouched
    // rather than have the wrong lines deleted.
    static const char FunctionTag[] = " function ";
    const size_t firstFrameLine = lines.size() - frameCount;
    for (size_t k = 0; k < frameCount; ++k)
    {
        const std::string& actual = lines[firstFrameLine + k];
        const std::string& prefix = prefixes[k];

        if (actual == prefix)
            continue;

        if (actual.size() > prefix.size() && actual.compare(0, prefix.size(), prefix) == 0 &&
            actual.compare(prefix.size(), sizeof(FunctionTag) - 1, FunctionTag) == 0)
            continue;

        return results;
    }

    for (size_t k = frameCount; k-- > 0;)
    {
        if (hidden[k])
            lines.erase(lines.begin() + (firstFrameLine + k));
    }

    std::string rebuilt;
    for (const std::string& line : lines)
    {
        rebuilt += line;
        rebuilt += '\n';
    }

    lua_pushlstring(L, rebuilt.data(), rebuilt.size());
    lua_replace(L, retIdx);
    return results;
}

void ensure_debug_info_hook(lua_State* L)
{
    static global_State* s_patchedGlobal = nullptr;
    if (L && L->global && L->global == s_patchedGlobal && OrigDebugInfoFn)
        return;

    const int top = lua_gettop(L);

    auto patchInfoClosure = [&](Closure* cl)
    {
        if (!cl || !cl->isC || cl->c.f == debug_info_wrapper)
            return;
        if (!OrigDebugInfoFn)
            OrigDebugInfoFn = static_cast<lua_CFunction>(cl->c.f);
        cl->c.f = debug_info_wrapper;
    };

    lua_getglobal(L, "debug");
    if (lua_istable(L, -1))
    {
        lua_getfield(L, -1, "info");
        if (lua_isfunction(L, -1))
            patchInfoClosure(clvalue(index2addr(L, -1)));
    }
    lua_settop(L, top);

    if (L->global && L->global->mainthread && L->global->mainthread != L)
    {
        lua_State* ML = L->global->mainthread;
        const int mTop = lua_gettop(ML);
        lua_getglobal(ML, "debug");
        if (lua_istable(ML, -1))
        {
            lua_getfield(ML, -1, "info");
            if (lua_isfunction(ML, -1))
                patchInfoClosure(clvalue(index2addr(ML, -1)));
        }
        lua_settop(ML, mTop);
    }
    if (OrigDebugInfoFn && L)
        s_patchedGlobal = L->global;
}

void ensure_debug_traceback_hook(lua_State* L)
{
    static global_State* s_patchedGlobal = nullptr;
    if (L && L->global && L->global == s_patchedGlobal && OrigDebugTracebackFn)
        return;

    const int top = lua_gettop(L);

    auto patchTbClosure = [&](Closure* cl)
    {
        if (!cl || !cl->isC || cl->c.f == debug_traceback_wrapper)
            return;
        if (!OrigDebugTracebackFn)
            OrigDebugTracebackFn = static_cast<lua_CFunction>(cl->c.f);
        cl->c.f = debug_traceback_wrapper;
    };

    lua_getglobal(L, "debug");
    if (lua_istable(L, -1))
    {
        lua_getfield(L, -1, "traceback");
        if (lua_isfunction(L, -1))
            patchTbClosure(clvalue(index2addr(L, -1)));
    }
    lua_settop(L, top);

    if (L->global && L->global->mainthread && L->global->mainthread != L)
    {
        lua_State* ML = L->global->mainthread;
        const int mTop = lua_gettop(ML);
        lua_getglobal(ML, "debug");
        if (lua_istable(ML, -1))
        {
            lua_getfield(ML, -1, "traceback");
            if (lua_isfunction(ML, -1))
                patchTbClosure(clvalue(index2addr(ML, -1)));
        }
        lua_settop(ML, mTop);
    }
    if (OrigDebugTracebackFn && L)
        s_patchedGlobal = L->global;
}

static int error_hidden_wrapper(lua_State* L)
{
    const int nargs = lua_gettop(L);
    if (nargs >= 1 && lua_isstring(L, 1) && !HiddenClosures.empty())
    {
        const int level = (nargs >= 2 && !lua_isnil(L, 2)) ? static_cast<int>(luaL_checkinteger(L, 2)) : 1;
        if (level > 0)
        {
            lua_Debug ar;
            if (lua_getinfo(L, level, "f", &ar))
            {
                Closure* cl = lua_isfunction(L, -1) ? clvalue(index2addr(L, -1)) : nullptr;
                lua_pop(L, 1);
                if (cl && HiddenClosures.contains(cl))
                {
                    // Error raised at a hidden frame: keep the message exactly as written.
                    lua_pushvalue(L, 1);
                    lua_error(L);
                    return 0;
                }
            }
        }
    }

    // Call the original C function directly in this C frame so stack levels
    // stay identical to unhooked Roblox (no extra wrapper frame to compensate).
    if (OrigErrorFn)
        return OrigErrorFn(L);

    if (nargs >= 1)
        lua_pushvalue(L, 1);
    else
        lua_pushstring(L, "error");
    lua_error(L);
    return 0;
}

inline void ensure_error_hook(lua_State* L)
{
    const int top = lua_gettop(L);

    // Patch the native error closure in place so captured references and game
    // scripts see the hidden-frame filtering without adding a call frame.
    auto patchErrorClosure = [&](Closure* cl)
    {
        if (!cl || !cl->isC || cl->c.f == error_hidden_wrapper)
            return;
        if (!OrigErrorFn)
            OrigErrorFn = static_cast<lua_CFunction>(cl->c.f);
        cl->c.f = error_hidden_wrapper;
    };

    lua_getglobal(L, "error");
    if (lua_isfunction(L, -1))
        patchErrorClosure(clvalue(index2addr(L, -1)));
    lua_settop(L, top);

    if (L->global && L->global->mainthread && L->global->mainthread != L)
    {
        lua_State* ML = L->global->mainthread;
        const int mTop = lua_gettop(ML);
        lua_getglobal(ML, "error");
        if (lua_isfunction(ML, -1))
            patchErrorClosure(clvalue(index2addr(ML, -1)));
        lua_settop(ML, mTop);
    }
}

// Resolves argument 1 onto the top of the stack as a function value,
// the way the base library's getfunc does. 'opt' makes the level
// argument optional and defaults it to 1 - the frame that called us.
static void resolve_fenv_target(lua_State* L, bool opt)
{
    if (lua_isfunction(L, 1))
    {
        lua_pushvalue(L, 1);
        return;
    }

    lua_Debug ar;
    const int level = opt ? luaL_optinteger(L, 1, 1) : luaL_checkinteger(L, 1);
    luaL_argcheck(L, level >= 0, 1, ("level must be non-negative"));

    const int mapped = (level > 0) ? remap_debug_info_level(L, L, level) : 0;
    if (mapped < 0 || lua_getinfo(L, mapped, "f", &ar) == 0)
        luaL_argerror(L, 1, ("invalid level"));

    if (lua_isnil(L, -1))
        luaL_error(L, ("no function environment for tail call at level %d"), level);
}

inline int getfenv(lua_State* L)
{
    const bool directArg = lua_isfunction(L, 1);
    const int level = directArg ? -1 : luaL_optinteger(L, 1, 1);
    resolve_fenv_target(L, true); // [.., fn]

    // Level zero explicitly names the thread's globals. Every other
    // query names a function/frame and returns that function's actual
    // environment, including native C frames.
    if (level == 0)
    {
        lua_pushvalue(L, LUA_GLOBALSINDEX);
    }
    else if (lua_iscfunction(L, -1))
    {
        Closure* fn = clvalue(index2addr(L, -1));
        if (Closure* inner = loadstring_inner_closure(fn))
        {
            push_closure(L, inner);
            lua_getfenv(L, -1);
            lua_remove(L, -3);
            lua_remove(L, -2);
            lua_setsafeenv(L, -1, false);
            return 1;
        }
        bool useClosureEnv =
            fn && ((!directArg && HardenedErrorFrames.contains(fn)) || IsInstanceMetamethodFunction(fn->c.f));
        if (!useClosureEnv && fn)
        {
            std::shared_lock<std::shared_mutex> lk(HookRecordsMutex);
            auto it = HookRecords.find(fn);
            useClosureEnv = (it != HookRecords.end() && it->second.PreserveFrameIdentity);
        }
        if (useClosureEnv)
            lua_getfenv(L, -1);
        else
            lua_pushvalue(L, LUA_GLOBALSINDEX);
    }
    else
    {
        lua_getfenv(L, -1);
    }

    lua_setsafeenv(L, -1, false);
    return 1;
}

inline int setfenv(lua_State* L)
{
    luaL_checktype(L, 2, LUA_TTABLE);
    resolve_fenv_target(L, false); // [.., fn] - level required, no default

    lua_pushvalue(L, 2);          // [.., fn, env]
    lua_setsafeenv(L, -1, false); // env leaves here uncacheable

    if (lua_isnumber(L, 1) && lua_tonumber(L, 1) == 0)
    {
        // level 0 retargets the running thread's globals
        lua_pushthread(L);
        lua_insert(L, -2);
        lua_setfenv(L, -2);
        return 0;
    }

    // A loadstring wrapper is a C closure around a Lua chunk; set the env on
    // the chunk it calls so the wrapper runs with the new environment.
    if (lua_isfunction(L, -2))
    {
        if (Closure* inner = loadstring_inner_closure(clvalue(index2addr(L, -2))))
        {
            push_closure(L, inner);
            lua_replace(L, -3);
        }
    }

    if (lua_iscfunction(L, -2) || lua_setfenv(L, -2) == 0)
        luaL_error(L, ("'setfenv' cannot change environment of given object"));

    return 1;
}

// Installs our getfenv / setfenv pair over the base-library pair.
// Idempotent: re-registration runs it again on the same state, and
// re-pushing every time would hand every live script a new closure
// identity for the same global.
void ensure_fenv_globals(lua_State* L)
{
    const int top = lua_gettop(L);

    // Retain Roblox's getfenv closure and its native frame semantics.
    // Native exports keep separate environments; scripts inherit the
    // shared executor globals through their own sandbox tables.

    lua_getglobal(L, "getfenv");
    if (lua_isfunction(L, -1))
    {
        Closure* cl = clvalue(index2addr(L, -1));
        if (cl && cl->isC && cl->c.f != getfenv)
            cl->c.f = getfenv;
    }
    lua_pop(L, 1);

    lua_getglobal(L, "setfenv");
    const bool oursSet = lua_isfunction(L, -1) && lua_iscfunction(L, -1) && clvalue(index2addr(L, -1))->c.f == setfenv;
    lua_pop(L, 1);

    if (!oursSet)
        Environment->make_global(L, "setfenv", setfenv, funcnameinc++);

    lua_settop(L, top);
}

inline lua_CFunction OriginalInvokeFn = nullptr;

inline int InvokeSecurityFilter(lua_State* L)
{
    int n = lua_gettop(L);
    for (int i = 1; i <= 2 && i <= n; ++i)
    {
        if (lua_type(L, i) == LUA_TSTRING)
        {
            const char* key = lua_tostring(L, i);
            if (key && strcmp(key, "META_SECURITY") == 0)
            {
                lua_pushboolean(L, false);
                return 1;
            }
        }
    }

    if (!OriginalInvokeFn)
        luaL_error(L, ("Invoke: original function missing"));

    return OriginalInvokeFn(L);
}

void EnsureInvokeSecurityHook(lua_State* L)
{
    int top = lua_gettop(L);

    // Instance is a library table, never a callable: resolve Instance.new
    // and build a throwaway BindableFunction to reach the class's shared
    // Invoke closure. Every BindableFunction — including the game's own
    // probe object — dispatches through that one closure, so swapping its
    // C function in place intercepts the probe with no extra frame, no
    // identity change and no debugname change.
    lua_getglobal(L, "Instance");
    if (lua_istable(L, -1))
    {
        lua_getfield(L, -1, "new");
        if (lua_isfunction(L, -1))
        {
            lua_pushliteral(L, "BindableFunction");
            if (lua_pcall(L, 1, 1, 0) == LUA_OK)
            {
                const int inst = lua_gettop(L);

                lua_getfield(L, inst, "Invoke");
                if (lua_isfunction(L, -1))
                {
                    Closure* invoke = clvalue(index2addr(L, -1));
                    if (invoke->isC && invoke->c.f != InvokeSecurityFilter)
                    {
                        if (!OriginalInvokeFn)
                            OriginalInvokeFn = invoke->c.f;
                        invoke->c.f = InvokeSecurityFilter;
                        InvokeHookInstalled = true;
                    }
                }
                lua_pop(L, 1); // Invoke

                // discard the probe instance
                lua_getfield(L, inst, "Destroy");
                if (lua_isfunction(L, -1))
                {
                    lua_pushvalue(L, inst);
                    if (lua_pcall(L, 1, 0, 0) != LUA_OK)
                        lua_pop(L, 1);
                }
                else
                {
                    lua_pop(L, 1);
                }
            }
        }
    }

    lua_settop(L, top);
}
inline void* SignalKey(lua_State* L, int index)
{
    void* payload = lua_touserdata(L, index);
    if (!payload)
        return nullptr;

    uintptr_t inner = 0;
    __try
    {
        inner = *reinterpret_cast<uintptr_t*>(reinterpret_cast<uintptr_t>(payload) + 16);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        inner = 0;
    }

    if (inner)
        return reinterpret_cast<void*>(inner);
    return payload;
}

// upvalue 1: SignalRecords key (light userdata)
// upvalue 2: table of the arguments the signal fired with
inline int SignalCallOriginal(lua_State* L)
{
    int nargs = lua_gettop(L);

    // called with no arguments -> replay what the signal fired with
    if (nargs == 0)
    {
        lua_pushvalue(L, lua_upvalueindex(2));
        const int tableIdx = lua_gettop(L);
        const int n = (int)lua_objlen(L, tableIdx);
        for (int i = 1; i <= n; ++i)
            lua_rawgeti(L, tableIdx, i);
        lua_remove(L, tableIdx);
        nargs = n;
    }

    lua_pushvalue(L, lua_upvalueindex(1));
    void* key = lua_touserdata(L, -1);
    lua_pop(L, 1);

    auto it = key ? SignalRecords.find(key) : SignalRecords.end();
    if (it == SignalRecords.end() || it->second.FunctionsRef == LUA_NOREF)
    {
        lua_settop(L, 0);
        return 0;
    }

    lua_getref(L, it->second.FunctionsRef);
    const int funcsIdx = lua_gettop(L);
    const int count = (int)lua_objlen(L, funcsIdx);

    // run every saved handler; remember the first error but let the
    // rest of them run, exactly like the engine would have
    char firstError[1024] = {};
    for (int i = 1; i <= count; ++i)
    {
        lua_rawgeti(L, funcsIdx, i);
        if (!lua_isfunction(L, -1))
        {
            lua_pop(L, 1);
            continue;
        }
        for (int a = 1; a <= nargs; ++a)
            lua_pushvalue(L, a);
        if (lua_pcall(L, nargs, 0, 0) != LUA_OK)
        {
            const char* err = lua_tostring(L, -1);
            if (!firstError[0])
                strncpy_s(firstError, err ? err : "original handler error", _TRUNCATE);
            lua_pop(L, 1);
        }
    }

    lua_settop(L, 0);

    if (firstError[0])
        luaL_error(L, ("hooksignal: %s"), firstError);

    return 0;
}

// upvalue 1: SignalRecords key (light userdata)
inline int SignalDispatcher(lua_State* L)
{
    const int nargs = lua_gettop(L);
    lua_rawcheckstack(L, nargs + 24);

    lua_pushvalue(L, lua_upvalueindex(1));
    void* key = lua_touserdata(L, -1);
    lua_pop(L, 1);

    auto it = key ? SignalRecords.find(key) : SignalRecords.end();
    if (it == SignalRecords.end() || it->second.CallbackRef == LUA_NOREF || it->second.FunctionsRef == LUA_NOREF)
    {
        lua_settop(L, 0);
        return 0;
    }

    // Snapshot the fired arguments: the protected calls below must not be
    // able to disturb the engine's own stack slots.
    lua_createtable(L, nargs, 0);
    const int argsIdx = lua_gettop(L);
    for (int i = 1; i <= nargs; ++i)
    {
        lua_pushvalue(L, i);
        lua_rawseti(L, argsIdx, i);
    }

    lua_getref(L, it->second.FunctionsRef);
    const int funcsIdx = lua_gettop(L);
    const int count = (int)lua_objlen(L, funcsIdx);

    for (int i = 1; i <= count; ++i)
    {
        lua_rawgeti(L, funcsIdx, i);
        if (!lua_isfunction(L, -1))
        {
            lua_pop(L, 1);
            continue;
        }
        const int fnIdx = lua_gettop(L);

        // info = { Function = <the connected handler>, Index = <fire order> }
        lua_createtable(L, 0, 2);
        const int infoIdx = lua_gettop(L);
        lua_pushvalue(L, fnIdx);
        lua_setfield(L, infoIdx, "Function");
        lua_pushnumber(L, (double)(i - 1));
        lua_setfield(L, infoIdx, "Index");

        // hook(info, firedArgs...) -> truthy lets the handler run
        lua_getref(L, it->second.CallbackRef);
        if (!lua_isfunction(L, -1))
        {
            lua_pop(L, 1);
            lua_settop(L, funcsIdx);
            continue;
        }
        lua_pushvalue(L, infoIdx);
        for (int a = 1; a <= nargs; ++a)
            lua_rawgeti(L, argsIdx, a);

        // A callback that errors must not silently swallow the handler:
        // fall through to running the original, as the engine would.
        bool allow = true;
        if (lua_pcall(L, 1 + nargs, LUA_MULTRET, 0) != LUA_OK)
        {
            lua_pop(L, 1);
        }
        else
        {
            allow = lua_gettop(L) > infoIdx && lua_toboolean(L, -1) != 0;
            lua_settop(L, infoIdx);
        }

        if (allow)
        {
            lua_pushvalue(L, fnIdx);
            for (int a = 1; a <= nargs; ++a)
                lua_rawgeti(L, argsIdx, a);
            if (lua_pcall(L, nargs, 0, 0) != LUA_OK)
                lua_pop(L, 1);
        }

        lua_settop(L, funcsIdx);
    }

    lua_settop(L, 0);
    return 0;
}

// hooksignal / restoresignal
//
// hooksignal snapshots every live connection on the signal, disconnects
// them and connects the callback in their place. restoresignal drops the
// callback and reconnects the original handlers.
// issignalhooked(signal) -> boolean. Hooked signals live in
// SignalRecords, keyed exactly as hooksignal/restoresignal key them.
int issignalhooked(lua_State* L)
{
    luaL_checkany(L, 1);

    void* key = SignalKey(L, 1);
    lua_pushboolean(L, (key && SignalRecords.find(key) != SignalRecords.end()) ? 1 : 0);
    return 1;
}

int restoresignal(lua_State* L)
{

    luaL_checkany(L, 1);

    void* key = SignalKey(L, 1);
    auto it = key ? SignalRecords.find(key) : SignalRecords.end();
    if (it == SignalRecords.end())
    {
        lua_pushboolean(L, false);
        return 1;
    }

    SignalRecord rec = it->second;
    SignalRecords.erase(it);

    int top = lua_gettop(L);

    // reconnect the original handlers
    if (rec.FunctionsRef != LUA_NOREF)
    {
        lua_getref(L, rec.FunctionsRef);
        int funcsIdx = lua_gettop(L);
        int n = (int)lua_objlen(L, funcsIdx);
        for (int i = 1; i <= n; ++i)
        {
            lua_rawgeti(L, funcsIdx, i); // [funcs][fn]
            if (lua_isfunction(L, -1))
            {
                lua_getfield(L, 1, "Connect"); // [funcs][fn][Connect]
                if (lua_isfunction(L, -1))
                {
                    lua_pushvalue(L, 1);            // [funcs][fn][Connect][self]
                    lua_pushvalue(L, funcsIdx + 1); // [funcs][fn][Connect][self][fn]
                    if (lua_pcall(L, 2, 0, 0) != LUA_OK)
                        lua_pop(L, 1);
                }
                else
                {
                    lua_pop(L, 1);
                }
            }
            lua_pop(L, 1); // fn
        }
        lua_pop(L, 1); // funcs
    }

    // disconnect the hook callback
    if (rec.HookRef != LUA_NOREF)
    {
        lua_getref(L, rec.HookRef);
        lua_getfield(L, -1, "Disconnect");
        if (lua_isfunction(L, -1))
        {
            lua_pushvalue(L, -2);
            if (lua_pcall(L, 1, 0, 0) != LUA_OK)
                lua_pop(L, 1);
        }
        else
        {
            lua_pop(L, 1);
        }
        lua_pop(L, 1); // connection
    }

    if (rec.ConnectionsRef != LUA_NOREF)
        lua_unref(L, rec.ConnectionsRef);
    if (rec.FunctionsRef != LUA_NOREF)
        lua_unref(L, rec.FunctionsRef);
    if (rec.CallbackRef != LUA_NOREF)
        lua_unref(L, rec.CallbackRef);
    if (rec.HookRef != LUA_NOREF)
        lua_unref(L, rec.HookRef);
    if (rec.SignalRef != LUA_NOREF)
        lua_unref(L, rec.SignalRef);

    lua_settop(L, top);
    lua_pushboolean(L, true);
    return 1;
}
inline void xq7lp(lua_State* s, int p2)
{
    lua_settop(s, -p2 - 1);
}

static bool kv3wz(lua_State* s, int p1)
{
    if (!lua_istable(s, p1))
        return false;
    lua_getfield(s, p1, "Connections");
    const bool r9 = lua_istable(s, -1);
    xq7lp(s, 1);
    return r9;
}

inline void mt9cd(lua_State* s, Closure* p3)
{
    (void)p3;
    lua_clonefunction(s, -1);
}

inline void rn5bf(lua_State* s, int p4, int p5)
{
    (void)s;
    (void)p4;
    (void)p5;
}

static int ty8hs(lua_State* s)
{
    const int va1 = lua_gettop(s);
    lua_rawcheckstack(s, va1 + 12);

    lua_pushcclosure(s, Signals::getconnectionsV2, ("getconnections"), 0);
    lua_pushvalue(s, lua_upvalueindex(2));

    int vb2 = LUA_NOREF;
    int vc3 = LUA_NOREF;
    int vd4 = -1;
    bool ve5 = false;

    if (lua_pcall(s, 1, 1, 0) == LUA_OK && lua_type(s, -1) == LUA_TTABLE)
    {
        const int vf6 = lua_gettop(s);
        const int vg7 = static_cast<int>(lua_objlen(s, vf6));

        for (int n1 = 1; n1 <= vg7 && !ve5; ++n1)
        {
            lua_rawcheckstack(s, 4);
            lua_rawgeti(s, vf6, n1);
            const int vh8 = lua_gettop(s);

            if (lua_type(s, vh8) == LUA_TTABLE)
            {
                lua_getfield(s, vh8, ("Function"));

                if (lua_type(s, -1) == LUA_TFUNCTION && lua_rawequal(s, -1, lua_upvalueindex(4)))
                {
                    vc3 = lua_ref(s, -1);
                    xq7lp(s, 1);

                    lua_pushvalue(s, vh8);
                    vb2 = lua_ref(s, -1);
                    xq7lp(s, 1);

                    vd4 = n1 - 1;
                    ve5 = true;
                }
                else
                {
                    xq7lp(s, 1);
                }
            }

            lua_settop(s, vh8 - 1);
        }

        lua_settop(s, vf6 - 1);
    }
    else
    {
        xq7lp(s, 1);
    }

    lua_createtable(s, 0, 3);
    const int vi9 = lua_gettop(s);

    if (ve5)
    {
        lua_getref(s, vb2);
        lua_setfield(s, vi9, ("Connection"));

        lua_getref(s, vc3);
        lua_setfield(s, vi9, ("Function"));

        lua_pushnumber(s, static_cast<double>(vd4));
        lua_setfield(s, vi9, ("Index"));

        lua_unref(s, vb2);
        lua_unref(s, vc3);
    }

    const int vj0 = lua_gettop(s);

    lua_rawcheckstack(s, va1 + 4);
    lua_pushvalue(s, lua_upvalueindex(1));
    lua_pushvalue(s, vi9);
    for (int n2 = 1; n2 <= va1; ++n2)
        lua_pushvalue(s, n2);

    if (lua_pcall(s, va1 + 1, LUA_MULTRET, 0) != LUA_OK)
    {
        lua_settop(s, 0);
        return 0;
    }

    const int vk1 = lua_gettop(s) - vj0;
    const bool vl2 = vk1 >= 1 && lua_toboolean(s, vj0 + 1) != 0;

    if (vl2)
    {
        lua_rawcheckstack(s, vk1 + 2);
        lua_pushvalue(s, lua_upvalueindex(3));
        for (int n3 = 2; n3 <= vk1; ++n3)
            lua_pushvalue(s, vj0 + n3);

        lua_pcall(s, vk1 - 1, 0, 0);
    }

    lua_settop(s, 0);
    return 0;
}

// True when the value at 'index' is an RBXScriptSignal userdata. The old
// gate wanted a table with a "Connections" field, which no caller ever
// passes, so hooksignal raised on every valid signal.
static bool IsSignalValue(lua_State* L, int index)
{
    if (lua_type(L, index) != LUA_TUSERDATA)
        return false;

    const char* typeName = luaL_typename(L, index);
    return typeName && strcmp(typeName, "RBXScriptSignal") == 0;
}

// hooksignal(signal, callback)
//
// Snapshots the signal's live handlers, disconnects them and installs one
// dispatcher in their place. Each fire calls callback(info, ...args) once
// per saved handler; a truthy return lets that handler run. The record is
// what issignalhooked and restoresignal read.
int hooksignal(lua_State* L)
{
    if (!IsSignalValue(L, 1))
        luaL_argerrorL(L, 1, ("RBXScriptSignal is required sir"));

    luaL_checktype(L, 2, LUA_TFUNCTION);

    void* key = SignalKey(L, 1);
    if (!key || SignalRecords.find(key) != SignalRecords.end())
    {
        // No stable key, or already hooked: do not stack a second hook.
        lua_pushboolean(L, false);
        return 1;
    }

    const int top = lua_gettop(L);

    lua_pushcclosure(L, Signals::getconnectionsV2, ("getconnections"), 0);
    lua_pushvalue(L, 1);
    if (lua_pcall(L, 1, 1, 0) != LUA_OK || !lua_istable(L, -1))
    {
        lua_settop(L, top);
        lua_pushboolean(L, false);
        return 1;
    }

    const int connsIdx = lua_gettop(L);
    const int connCount = (int)lua_objlen(L, connsIdx);

    lua_createtable(L, connCount, 0);
    const int funcsIdx = lua_gettop(L);
    int saved = 0;

    for (int i = 1; i <= connCount; ++i)
    {
        lua_rawcheckstack(L, 8);
        lua_rawgeti(L, connsIdx, i);
        if (!lua_istable(L, -1))
        {
            lua_pop(L, 1);
            continue;
        }
        const int eIdx = lua_gettop(L);

        // A connection belonging to another Lua state cannot be replayed
        // from here, so leave it alone.
        lua_getfield(L, eIdx, "ForeignState");
        const bool foreign = lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);
        if (foreign)
        {
            lua_pop(L, 1);
            continue;
        }

        lua_getfield(L, eIdx, "Function");
        if (!lua_isfunction(L, -1))
        {
            lua_pop(L, 2);
            continue;
        }

        ++saved;
        lua_rawseti(L, funcsIdx, saved); // pops the handler

        // getconnections entries expose the connection's methods on the
        // entry itself (there is no "Connection" field), so the entry is
        // the receiver.
        lua_getfield(L, eIdx, "Disconnect");
        if (lua_isfunction(L, -1))
        {
            lua_pushvalue(L, eIdx);
            if (lua_pcall(L, 1, 0, 0) != LUA_OK)
                lua_pop(L, 1);
        }
        else
        {
            lua_pop(L, 1);
        }
        lua_pop(L, 1); // entry
    }

    lua_pushlightuserdata(L, key);
    lua_pushcclosure(L, SignalDispatcher, ("SignalDispatcher"), 1);
    const int dispIdx = lua_gettop(L);

    lua_getfield(L, 1, "Connect");
    if (!lua_isfunction(L, -1))
    {
        lua_settop(L, top);
        lua_pushboolean(L, false);
        return 1;
    }
    lua_pushvalue(L, 1);
    lua_pushvalue(L, dispIdx);
    if (lua_pcall(L, 2, 1, 0) != LUA_OK || lua_isnil(L, -1))
    {
        lua_settop(L, top);
        lua_pushboolean(L, false);
        return 1;
    }

    SignalRecord rec;
    lua_pushvalue(L, 1);
    rec.SignalRef = lua_ref(L, -1);
    lua_pop(L, 1);

    lua_pushvalue(L, funcsIdx);
    rec.FunctionsRef = lua_ref(L, -1);
    lua_pop(L, 1);

    lua_pushvalue(L, 2);
    rec.CallbackRef = lua_ref(L, -1);
    lua_pop(L, 1);

    rec.HookRef = lua_ref(L, -1); // the connection Connect just returned
    lua_pop(L, 1);

    SignalRecords[key] = rec;

    lua_settop(L, top);
    lua_pushboolean(L, true);
    return 1;
}

int iscclosure(lua_State* L)
{
    static int _c = 0;
    if (!lua_isfunction(L, 1))
    {
        lua_pushboolean(L, false);
        return 1;
    }
    lua_pushboolean(L, lua_iscfunction(L, 1));
    return 1;
}

int islclosure(lua_State* L)
{
    static int _c = 0;
    if (!lua_isfunction(L, 1))
    {
        lua_pushboolean(L, false);
        return 1;
    }
    lua_pushboolean(L, !lua_iscfunction(L, 1));
    return 1;
}

inline bool IsExecutorProto(Proto* proto)
{
    if (!proto)
        return false;

    if (proto->userdata)
    {
        void* raw = proto->userdata.Get();
        if (raw && *static_cast<uintptr_t*>(raw) == MaxCapabilities)
            return true;
    }

    for (int i = 0; proto->p && i < proto->sizep; ++i)
    {
        if (IsExecutorProto(proto->p[i]))
            return true;
    }

    return false;
}

bool IsExecutorClosure(Closure* closure)
{
    if (!closure)
        return false;

    {
        std::shared_lock<std::shared_mutex> lk(Shared::ExecutorClosuresMutex);
        if (Shared::ExecutorClosures.contains(closure))
            return true;
    }

    {
        std::shared_lock<std::shared_mutex> ncLk(NewCClosureMutex);
        if (WrappedClosures.contains(closure) || NewCClosureRefs.contains(closure))
            return true;
    }
    {
        std::shared_lock<std::shared_mutex> hrLk(HookRecordsMutex);
        if (HookRecords.contains(closure))
            return true;
    }

    if (!closure->isC)
        return IsExecutorProto(closure->l.p);

    if (closure->c.f == NewCClosureDispatcher || closure->c.f == HookCDispatcher || closure->c.f == HookLuaDispatcher ||
        closure->c.f == LoadstringDispatch)
    {
        return true;
    }

    if (Environment->IsTrackedCFunction(closure->c.f))
        return true;

    return false;
}

auto is_executor_closure(lua_State* rl) -> int
{
    static int _c = 0;
    if (lua_type(rl, 1) != LUA_TFUNCTION)
    {
        lua_pushboolean(rl, false);
        return 1;
    }

    Closure* closure = clvalue(index2addr(rl, 1));
    lua_pushboolean(rl, IsExecutorClosure(closure));
    return 1;
}

int gettenv(lua_State* L)
{
    // With no argument the calling thread's environment is returned, which is
    // what getfenv(0) gives. A finished thread still reports its environment.
    lua_State* thread = L;
    if (lua_isthread(L, 1))
    {
        thread = lua_tothread(L, 1);
    }
    else if (!lua_isnoneornil(L, 1))
    {
        lua_pushnil(L);
        return 1;
    }

    if (!thread)
    {
        lua_pushnil(L);
        return 1;
    }

    if (thread == L)
    {
        lua_pushvalue(L, LUA_GLOBALSINDEX);
        return 1;
    }

    lua_pushvalue(thread, LUA_GLOBALSINDEX);
    lua_xmove(thread, L, 1);
    return 1;
}

int compareclosures(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TFUNCTION);
    luaL_checktype(L, 2, LUA_TFUNCTION);

    Closure* a = clvalue(index2addr(L, 1));
    Closure* b = clvalue(index2addr(L, 2));

    if (!a || !b)
    {
        lua_pushboolean(L, false);
        return 1;
    }

    bool same = false;
    if (a->isC && b->isC)
    {
        same = (a->c.f == b->c.f);
    }
    else if (!a->isC && !b->isC)
    {
        same = (a->l.p == b->l.p);
    }

    lua_pushboolean(L, same);
    return 1;
}

int setstackhidden(lua_State* L)
{
    luaL_checkany(L, 1);
    const bool hidden = luaL_checkboolean(L, 2) != 0;

    if (lua_isnumber(L, 1))
    {
        const int level = (int)lua_tointeger(L, 1);
        if (level < 0)
            luaL_argerror(L, 1, "level must be non-negative");

        lua_Debug ar;
        if (!lua_getinfo(L, level, "f", &ar))
            luaL_argerror(L, 1, "level out of range");

        Closure* cl = nullptr;
        if (lua_isfunction(L, -1))
            cl = clvalue(index2addr(L, -1));
        lua_pop(L, 1);

        if (!cl)
            return 0;

        if (hidden)
        {
            ensure_debug_info_hook(L);
            ensure_debug_traceback_hook(L);
            ensure_error_hook(L);
            // No library wrappers: lua_getinfo / luaL_traceback /
            // luaL_where consult the frame filter inside the VM, so a
            // captured reference to debug.info is filtered too.
            HideClosure(L, cl);
            HiddenLevels.push_back({L, level, cl});
        }
        else
        {
            UnhideClosure(L, cl);
            HiddenLevels.erase(std::remove_if(HiddenLevels.begin(), HiddenLevels.end(),
                                              [&](const HiddenLevel& hl) { return hl.L == L && hl.cl == cl; }),
                               HiddenLevels.end());
        }
        return 0;
    }

    luaL_checktype(L, 1, LUA_TFUNCTION);
    Closure* cl = clvalue(index2addr(L, 1));

    if (hidden)
    {
        ensure_debug_info_hook(L);
        ensure_debug_traceback_hook(L);
        ensure_error_hook(L);
        HideClosure(L, cl);
    }
    else
        UnhideClosure(L, cl);

    return 0;
}

int ishiddenstack(lua_State* L)
{
    if (lua_isfunction(L, 1))
    {
        Closure* cl = clvalue(index2addr(L, 1));
        lua_pushboolean(L, HiddenClosures.contains(cl) ? 1 : 0);
        return 1;
    }

    if (lua_isnumber(L, 1))
    {
        int level = luaL_checkinteger(L, 1);
        if (level < 0 || level >= int(L->ci - L->base_ci))
        {
            lua_pushboolean(L, 0);
            return 1;
        }

        CallInfo* ci = L->ci - level;
        if (ci && ci->func && ttisfunction(ci->func))
        {
            Closure* cl = clvalue(ci->func);
            lua_pushboolean(L, HiddenClosures.contains(cl) ? 1 : 0);
            return 1;
        }

        lua_pushboolean(L, 0);
        return 1;
    }

    luaL_argerror(L, 1, "expected function or stack level");
    return 0;
}

int setname(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TFUNCTION);
    size_t len = 0;
    const char* name = luaL_checklstring(L, 2, &len);

    Closure* cl = clvalue(index2addr(L, 1));
    TString* ts = luaS_newlstr(L, name, len);

    if (cl->isC)
    {
        cl->c.debugname = ts;
        luaC_objbarrier(L, cl, ts);
    }
    else if (cl->l.p)
    {
        cl->l.p->debugname = ts;
        luaC_objbarrier(L, cl->l.p, ts);
    }

    return 0;
}

int newlclosure(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TFUNCTION);

    static std::string cachedBytecode;
    if (cachedBytecode.empty())
        cachedBytecode = Execution::CompileScript("local fn = ... return function(...) return fn(...) end");

    if (luau_load(L, "=newlclosure", cachedBytecode.data(), cachedBytecode.size(), 0) != LUA_OK)
        lua_error(L);

    Closure* loader = clvalue(index2addr(L, -1));
    if (loader && !loader->isC && loader->l.p)
    {
        task_scheduler::SetProtoCapabilities(loader->l.p, &MaxCapabilities);
        for (int i = 0; i < loader->l.p->sizep; ++i)
            task_scheduler::SetProtoCapabilities(loader->l.p->p[i], &MaxCapabilities);
    }

    lua_pushvalue(L, 1);
    lua_call(L, 1, 1);
    return 1;
}
} // namespace Closures
