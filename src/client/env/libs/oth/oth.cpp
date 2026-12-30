#include "client/env/libs/oth/oth.hpp"

#include "client/env/env.hpp"
#include "client/env/libs/closures/closures.hpp"
#include "core/diagnostics/log.hpp"
#include "core/embed/embedded_scripts.hpp"
#include "core/execution/execution.hpp"
#include "core/globals.hpp"
#include "core/roblox/offsets/update.hpp"
#include "utils/utils.hpp"

#include <lapi.h>
#include <ldo.h>
#include <lfunc.h>
#include <lgc.h>
#include <lmem.h>
#include <lobject.h>
#include <lstate.h>
#include <lstring.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>
namespace Oth
{
// Counter, not a flag: nested/concurrent trampoline calls on different
// threads must not clear another call's in-trampoline state.
std::atomic<int> g_inTrampoline{0};
std::atomic<uint64_t> g_dispatches{0};
std::atomic<uint64_t> g_deliveries{0};
std::atomic<uint64_t> g_othGeneration{1};

// Guards the per-state maps below; they are touched from the VM threads, the
// debug hooks and reset, which do not share a thread.
std::recursive_mutex g_othStateMutex;

// Counter, not a flag: concurrent/nested trampoline calls must not clear
// an outer call's game-thread state before checkcaller observes it.
std::atomic<int> g_trampolineGameThread{0};
struct FakeFrameInfo
{
    std::string name;
    int line = 0;
    int funcRef = LUA_NOREF;
};
std::unordered_map<lua_State*, std::vector<FakeFrameInfo>> g_activeFakeFrames;

struct TrampolineCallState
{
    lua_State* execThread = nullptr;
    lua_State* identityThread = nullptr;
    Closure* callback = nullptr;
    LuaTable* savedCallbackEnv = nullptr;
    bool restoreCallbackEnv = false;
    LuaTable* savedThreadGt = nullptr;
    bool restoreThreadGt = false;
    bool clearEnvMetatable = false;
    int customEnvRef = LUA_NOREF;
    int scriptEnvRef = LUA_NOREF;
    bool changedIdentity = false;
    int oldIdentity = 0;
    uint64_t oldIdentityCaps = 0;
    bool changedTls = false;
    uint64_t oldTlsIdentity = 0;
    uint64_t oldTlsCaps = 0;
    bool requestedGameThread = false;
    bool hasFakeFrames = false;
};
std::unordered_map<lua_State*, TrampolineCallState> g_trampolineCallStates;

bool TryGetFakeFrame(lua_State* L, int level, std::string& outName, int& outLine, int* outFuncRef)
{
    if (level < 2)
        return false;
    std::lock_guard<std::recursive_mutex> lock(g_othStateMutex);
    auto it = g_activeFakeFrames.find(L);
    if (it == g_activeFakeFrames.end())
        return false;
    const size_t idx = static_cast<size_t>(level - 2);
    if (idx >= it->second.size())
        return false;
    outName = it->second[idx].name;
    outLine = it->second[idx].line;
    if (outFuncRef)
        *outFuncRef = it->second[idx].funcRef;
    return true;
}

static void CleanupTrampolineCallState(lua_State* L, TrampolineCallState& st)
{
    std::lock_guard<std::recursive_mutex> lock(g_othStateMutex);
    if (st.hasFakeFrames)
    {
        auto it = g_activeFakeFrames.find(st.execThread);
        if (it != g_activeFakeFrames.end())
        {
            for (const auto& f : it->second)
            {
                if (f.funcRef != LUA_NOREF)
                    lua_unref(L, f.funcRef);
            }
            g_activeFakeFrames.erase(it);
        }
    }
    if (st.requestedGameThread)
        g_trampolineGameThread.fetch_sub(1, std::memory_order_acq_rel);
    if (g_inTrampoline.load(std::memory_order_acquire) > 0)
        g_inTrampoline.fetch_sub(1, std::memory_order_acq_rel);
    if (st.scriptEnvRef != LUA_NOREF)
        lua_unref(L, st.scriptEnvRef);
    if (st.callback && st.restoreCallbackEnv)
    {
        st.callback->env = st.savedCallbackEnv;
        if (st.savedCallbackEnv)
            luaC_objbarrier(L, st.callback, st.savedCallbackEnv);
    }
    if (st.clearEnvMetatable && st.customEnvRef != LUA_NOREF)
    {
        lua_getref(L, st.customEnvRef);
        if (lua_istable(L, -1))
        {
            lua_pushnil(L);
            lua_setmetatable(L, -2);
        }
        lua_pop(L, 1);
        lua_unref(L, st.customEnvRef);
    }
    if (st.restoreThreadGt && st.execThread)
    {
        st.execThread->gt = st.savedThreadGt;
        if (st.savedThreadGt)
            luaC_objbarrier(st.execThread, st.execThread, st.savedThreadGt);
    }
    if (st.changedIdentity && st.identityThread && st.identityThread->userdata)
    {
        st.identityThread->userdata->Identity = st.oldIdentity;
        st.identityThread->userdata->Capabilities = st.oldIdentityCaps;
    }
    if (st.changedTls && Offsets::RobloxThread::IdentityPtr != 0)
    {
        const uintptr_t identityPtr =
            Roblox::GetIdentityStruct(*reinterpret_cast<uintptr_t*>(Offsets::RobloxThread::IdentityPtr));
        if (identityPtr)
        {
            *reinterpret_cast<uint64_t*>(identityPtr) = st.oldTlsIdentity;
            *reinterpret_cast<uint64_t*>(identityPtr + Offsets::Capabilities::Capabilities) = st.oldTlsCaps;
        }
    }
}

static int tc_cont(lua_State* L, int status)
{
    {
        std::lock_guard<std::recursive_mutex> lock(g_othStateMutex);
        auto stIt = g_trampolineCallStates.find(L);
        if (stIt != g_trampolineCallStates.end())
        {
            TrampolineCallState st = stIt->second;
            g_trampolineCallStates.erase(stIt);
            CleanupTrampolineCallState(L, st);
        }
    }

    if (status != LUA_OK)
    {
        lua_pushboolean(L, false);
        lua_pushvalue(L, -2);
        return 2;
    }

    lua_pushboolean(L, true);
    lua_insert(L, 1);
    return lua_gettop(L);
}

template <typename T> __forceinline static bool IsPtrValid(T value)
{
    const void* ptr = reinterpret_cast<const void*>(value);
    MEMORY_BASIC_INFORMATION buffer{};
    SIZE_T read = VirtualQuery(ptr, &buffer, sizeof(buffer));
    if (read == 0 || read != sizeof(buffer))
        return false;
    if (buffer.RegionSize < sizeof(T))
        return false;
    if ((buffer.State & MEM_FREE) == MEM_FREE)
        return false;
    const DWORD valid_prot = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                             PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    if ((buffer.Protect & valid_prot) != 0)
        return true;
    if ((buffer.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0)
        return false;
    return true;
}

struct alignas(64) OPG
{
    static constexpr size_t K = 2048;
    struct E
    {
        uintptr_t p;
        uint8_t f;
    };
    E t[K]{};
    uint8_t g(uintptr_t a) noexcept
    {
        uintptr_t pg = a >> 12;
        E& e = t[pg & (K - 1)];
        if (e.p == pg)
            return e.f;
        MEMORY_BASIC_INFORMATION m{};
        uint8_t f = 4;
        if (VirtualQuery((void*)a, &m, sizeof(m)) && m.State == MEM_COMMIT &&
            !(m.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
        {
            if (m.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                             PAGE_WRITECOPY | PAGE_EXECUTE_WRITECOPY))
                f |= 1;
        }
        e = {pg, f};
        return f;
    }
    bool r(const void* p) noexcept
    {
        return p && (g((uintptr_t)p) & 1);
    }
    void inv() noexcept
    {
        std::memset(t, 0, sizeof(t));
    }

} static s_pg;
static bool alive(const Closure* c) noexcept
{
    if (!c)
        return false;
    __try
    {
        if (!s_pg.r(c))
            return false;
        if (c->tt != LUA_TFUNCTION || c->nupvalues > 128 || c->stacksize > 250)
            return false;
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

struct GCR
{
    std::unordered_map<Closure*, std::pair<int, int>> refs;
    void prot(lua_State* L, Closure* c)
    {
        if (!c || !L)
            return;
        auto [i, n] = refs.try_emplace(c, 0, 0);
        if (i->second.second == 0)
        {
            lua_rawcheckstack(L, 1);
            luaC_threadbarrier(L);
            setclvalue(L, L->top, c);
            L->top++;
            i->second.first = lua_ref(L, -1);
            lua_pop(L, 1);
        }
        ++i->second.second;
    }
    void unprot(lua_State* L, Closure* c)
    {
        if (!c || !L)
            return;
        auto i = refs.find(c);
        if (i == refs.end())
            return;
        if (--i->second.second <= 0)
        {
            lua_unref(L, i->second.first);
            refs.erase(i);
        }
    }
    void drop()
    {
        refs.clear();
    }

} static s_gc;
static void opush(lua_State* L, Closure* c)
{
    lua_rawcheckstack(L, 1);
    luaC_threadbarrier(L);
    setclvalue(L, L->top++, c);
}
static void oclone(lua_State* L, int i)
{
    auto* s = clvalue(luaA_toobject(L, i));
    auto* d = luaF_newCclosure(L, s->nupvalues, s->env);
    d->c.f = s->c.f;
    d->c.cont = s->c.cont;
    d->c.debugname = s->c.debugname;
    for (int j = 0; j < s->nupvalues; ++j)
        setobj(L, &d->c.upvals[j], &s->c.upvals[j]);
    setclvalue(L, L->top, d);
    L->top++;
}
static std::string serr(const char* r)
{
    if (!r)
        return ("unknown error");
    const char *p = r, *l = nullptr;
    while (*p)
    {
        if (*p == '"' && p[1] == ']' && p[2] == ':')
        {
            const char* d = p + 3;
            while (*d >= '0' && *d <= '9')
                ++d;
            if (*d == ':' && d[1] == ' ')
                l = d + 2;
        }
        ++p;
    }
    return l ? std::string(l) : std::string(r);
}

static std::unordered_map<Closure*, Closure*> s_wm;
static int _wp(lua_State* L);
static int _wc(lua_State* L, int st);
static int _wp(lua_State* L)
{
    if (!L->ci || !L->ci->func || L->ci->func->tt != LUA_TFUNCTION)
        return 0;
    auto it = s_wm.find(clvalue(L->ci->func));
    if (it == s_wm.end() || !it->second)
        return 0;
    Closure* t = it->second;
    if (t->isC && t->c.f != _wp)
    {
        luaC_threadbarrier(L);
        L->ci->func->value.p = t;
        L->ci->flags &= ~LUA_CALLINFO_HANDLE;
        return t->c.f(L);
    }
    int n = lua_gettop(L);
    lua_rawcheckstack(L, 2);
    luaC_threadbarrier(L);
    setclvalue(L, L->top++, t);
    lua_insert(L, 1);
    L->ci->flags |= LUA_CALLINFO_HANDLE;
    ++L->baseCcalls;
    bool rb = false;
    if (L->nCcalls >= LUAI_MAXCCALLS - 2)
    {
        L->nCcalls -= 2;
        rb = true;
    }
    int st = lua_pcall(L, n, LUA_MULTRET, 0);
    if (rb)
        L->nCcalls += 2;
    --L->baseCcalls;
    if (st == LUA_YIELD || st == 1 || st == 6 || st == 127)
        return -1;
    if (st != LUA_OK)
    {
        const char* r = lua_tostring(L, -1);
        if (r && std::strcmp(r, ("attempt to yield across metamethod/C-call boundary")) == 0)
            return lua_yield(L, 0);
        auto e = serr(r);
        lua_pop(L, 1);
        lua_pushlstring(L, e.c_str(), e.size());
        lua_error(L);
    }
    expandstacklimit(L, L->top);
    if (L->status == LUA_YIELD || L->status == LUA_BREAK || L->status == SCHEDULED_REENTRY)
        return -1;
    return lua_gettop(L);
}
static int _wc(lua_State* L, int st)
{
    if (st == 1 || st == 6 || st == 127)
        return lua_gettop(L);
    if (st != LUA_OK)
    {
        const char* r = lua_tostring(L, -1);
        if (r && std::strcmp(r, ("error in error handling")) == 0)
        {
            lua_pop(L, 1);
            lua_pushstring(L, ("C stack overflow"));
            lua_error(L);
        }
        if (r && std::strcmp(r, ("attempt to yield across metamethod/C-call boundary")) == 0)
            return lua_yield(L, 0);
        auto e = serr(r);
        lua_pop(L, 1);
        lua_pushlstring(L, e.c_str(), e.size());
        lua_error(L);
    }
    return lua_gettop(L);
}
static Closure* owrap(lua_State* L, int i)
{
    Closure* inner = clvalue(luaA_toobject(L, i));
    lua_pushcclosurek(L, _wp, nullptr, 0, _wc);
    Closure* px = clvalue(luaA_toobject(L, -1));
    lua_State* rL = Shared::RobloxState;
    if (rL && rL->gt && IsPtrValid((uintptr_t)rL->gt))
        px->env = rL->gt;
    s_wm[px] = inner;
    s_gc.prot(L, px);
    s_gc.prot(L, inner);
    lua_pop(L, 1);
    return px;
}

struct OReq
{
    Closure* orig = nullptr;
    int argsRef = LUA_NOREF;
    int argCount = 0;
    bool hasNc = false;
};
static lua_CFunction g_hf = nullptr;
static std::unordered_map<Closure*, Closure*> g_oc;
static std::unordered_map<Closure*, std::vector<Closure*>> g_hk;
static std::unordered_map<lua_State*, lua_State*> g_hp, g_ph;
static std::unordered_map<lua_State*, Closure*> g_cb;
static std::unordered_map<lua_State*, int> g_cbRef;
static Closure* make_chain_closure(lua_State* L, Closure* target, int idx);
static std::unordered_map<lua_State*, int> g_pr;
static void set_pr_ref(lua_State* L)
{
    std::lock_guard<std::recursive_mutex> oth_lock(g_othStateMutex);
    auto it = g_pr.find(L);
    if (it != g_pr.end() && it->second > LUA_REFNIL)
        lua_unref(L, it->second);
    g_pr[L] = lua_ref(L, -1);
}
static std::unordered_map<lua_State*, OReq> g_rq;
static std::unordered_set<lua_State*> g_pn;
static std::unordered_map<Closure*, Closure*> g_orig;
static std::unordered_map<Closure*, Closure*> g_fwd;
static int H(lua_State* L);
static int HC(lua_State* L, int st);

lua_State* GetOriginalThread(lua_State* L)
{
    if (!L)
        return nullptr;
    auto it = g_hp.find(L);
    if (it == g_hp.end() || !it->second)
        return nullptr;
    lua_State* Current = it->second;
    for (int depth = 0; depth < 32; ++depth)
    {
        auto parent = g_hp.find(Current);
        if (parent == g_hp.end() || !parent->second || parent->second == Current)
            break;
        Current = parent->second;
    }
    return Current;
}

static bool ihk(Closure* c)
{
    return c && g_oc.count(c) > 0;
}
static void drest(Closure* o)
{
    if (!o)
        return;
    auto i = g_oc.find(o);
    if (i != g_oc.end() && i->second)
    {
        o->c.f = i->second->c.f;
        o->c.cont = i->second->c.cont;
    }
}
static void dclean(lua_State* L, Closure* o)
{
    if (!o)
        return;
    drest(o);
    auto oi = g_oc.find(o);
    if (oi != g_oc.end())
    {
        s_gc.unprot(L, oi->second);

        // api_hook marked the clone hidden; drop the mark and release the
        // registry anchor so the clone can be collected instead of leaving
        // a stale pointer in Closures::HiddenClosures
        Closures::UnhideClosure(L, oi->second);
        g_oc.erase(oi);
    }
    auto hi = g_hk.find(o);
    if (hi != g_hk.end())
    {
        for (Closure* h : hi->second)
        {
            s_gc.unprot(L, h);
            s_wm.erase(h);
        }
        g_hk.erase(hi);
    }
    auto gi = g_orig.find(o);
    if (gi != g_orig.end())
        g_orig.erase(gi);
    auto fi = g_fwd.find(o);
    if (fi != g_fwd.end())
        g_fwd.erase(fi);
}
static std::unordered_set<lua_State*> g_borrowedUd;

struct BaseCcallsGuard
{
    lua_State* t;
    explicit BaseCcallsGuard(lua_State* s) : t(s)
    {
        ++t->baseCcalls;
    }
    ~BaseCcallsGuard()
    {
        --t->baseCcalls;
    }
};

static void hlclean(lua_State* L, lua_State* hl)
{
    if (!L || !hl)
        return;
    std::lock_guard<std::recursive_mutex> oth_lock(g_othStateMutex);
    if (g_borrowedUd.erase(hl) > 0 && hl->userdata == L->userdata && hl->status != LUA_YIELD)
        hl->userdata = nullptr;
    auto ri = g_pr.find(L);
    if (ri != g_pr.end())
    {
        lua_unref(L, ri->second);
        g_pr.erase(ri);
    }
    g_hp.erase(hl);
    auto cri = g_cbRef.find(hl);
    if (cri != g_cbRef.end())
    {
        lua_unref(L, cri->second);
        g_cbRef.erase(cri);
    }
    g_cb.erase(hl);
    g_ph.erase(L);
    auto rqi = g_rq.find(hl);
    if (rqi != g_rq.end())
    {
        if (rqi->second.argsRef > LUA_REFNIL)
            lua_unref(L, rqi->second.argsRef);
        g_rq.erase(rqi);
    }
}

static int oproxy_impl(lua_State* L)
{
    Closure* self = clvalue(L->ci->func);
    if (self->nupvalues < 1 || self->c.upvals[0].tt != LUA_TFUNCTION)
        luaL_error(L, ("oth: bad proxy"));
    Closure* orig = clvalue(&self->c.upvals[0]);
    if (!alive(orig))
        luaL_error(L, ("oth: collected"));
    if (!g_hp.count(L) || !lua_isyieldable(L))
    {
        int n = lua_gettop(L);
        lua_rawcheckstack(L, 2);
        luaC_threadbarrier(L);
        setclvalue(L, L->top++, orig);
        lua_insert(L, 1);
        luaD_callint(L, L->top - n - 1, LUA_MULTRET, lua_isyieldable(L) != 0);
        if (L->status == LUA_YIELD || L->status == LUA_BREAK || L->status == SCHEDULED_REENTRY)
            return -1;
        return lua_gettop(L);
    }
    OReq rq;
    rq.orig = orig;
    int n = lua_gettop(L);
    rq.argCount = n;
    rq.hasNc = (L->namecall != nullptr);
    lua_rawcheckstack(L, 3);
    lua_createtable(L, n, rq.hasNc ? 1 : 0);
    const int tblIdx = lua_gettop(L);
    for (int i = 1; i <= n; ++i)
    {
        lua_pushvalue(L, i);
        lua_rawseti(L, tblIdx, i);
    }
    if (rq.hasNc)
    {
        lua_pushlstring(L, L->namecall->data, L->namecall->len);
        lua_rawseti(L, tblIdx, 0);
    }
    rq.argsRef = lua_ref(L, -1);
    lua_pop(L, 1);
    g_rq[L] = std::move(rq);
    lua_settop(L, 0);
    return lua_yield(L, 0);
}
static int oproxy(lua_State* L)
{
    return oproxy_impl(L);
}

static int preq_impl(lua_State* L, lua_State* hl)
{
    auto it = g_rq.find(hl);
    if (it == g_rq.end())
        return -1;
    OReq rq = std::move(it->second);
    g_rq.erase(it);
    if (!alive(rq.orig))
    {
        if (rq.argsRef > LUA_REFNIL)
            lua_unref(L, rq.argsRef);
        lua_rawcheckstack(hl, 1);
        lua_pushstring(hl, ("oth: collected"));
        int s = 0;
        {
            BaseCcallsGuard cc(hl);
            s = lua_resume(hl, L, 0);
        }
        return s;
    }
    lua_settop(L, 0);
    lua_rawcheckstack(L, rq.argCount + 4);
    luaC_threadbarrier(L);
    setclvalue(L, L->top++, rq.orig);
    if (rq.argsRef > LUA_REFNIL)
    {
        lua_getref(L, rq.argsRef);
        const int tblIdx = lua_gettop(L);
        if (rq.hasNc)
        {
            lua_rawgeti(L, tblIdx, 0);
            if (lua_type(L, -1) == LUA_TSTRING)
                L->namecall = tsvalue(luaA_toobject(L, -1));
            lua_pop(L, 1);
        }
        for (int i = 1; i <= rq.argCount; ++i)
            lua_rawgeti(L, tblIdx, i);
        lua_remove(L, tblIdx);
        lua_unref(L, rq.argsRef);
        rq.argsRef = LUA_NOREF;
    }
    struct PnGuard
    {
        lua_State* L;
        bool active = true;
        ~PnGuard()
        {
            if (active)
                g_pn.erase(L);
        }
    } pnGuard{L};
    g_pn.insert(L);
    try
    {
        luaD_call(L, L->top - rq.argCount - 1, LUA_MULTRET);
    }
    catch (...)
    {
        pnGuard.active = false;
        g_pn.erase(L);
        std::string errMsg = "oth: call error";
        if (lua_gettop(L) > 0)
        {
            const char* s = lua_tostring(L, -1);
            if (s && *s)
                errMsg = s;
        }
        hlclean(L, hl);
        lua_rawcheckstack(L, 2);
        lua_pushlstring(L, errMsg.data(), errMsg.size());
        lua_error(L);
        return -1;
    }
    if (L->status == LUA_YIELD || L->status == LUA_BREAK || L->status == SCHEDULED_REENTRY)
    {
        pnGuard.active = false;
        return -1;
    }
    pnGuard.active = false;
    g_pn.erase(L);
    if (hl->status != LUA_YIELD)
        return -1;
    expandstacklimit(L, L->top);
    int nr = lua_gettop(L);
    if (nr > 0)
    {
        lua_rawcheckstack(hl, nr);
        lua_xmove(L, hl, nr);
    }
    int s = 0;
    {
        BaseCcallsGuard cc(hl);
        s = lua_resume(hl, L, nr);
    }
    if (hl->ci && hl->ci->top < hl->top)
        hl->ci->top = hl->top;
    return s;
}
static int preq(lua_State* L, lua_State* hl)
{
    return preq_impl(L, hl);
}

static int H_impl(lua_State* L)
{
    std::lock_guard<std::recursive_mutex> oth_lock(g_othStateMutex);
    g_dispatches.fetch_add(1, std::memory_order_relaxed);
    if (!L->ci || !L->ci->func || L->ci->func->tt != LUA_TFUNCTION)
        return 0;
    Closure* self = clvalue(L->ci->func);
    int na = lua_gettop(L);
    if (g_hp.count(L))
    {
        auto oi = g_oc.find(self);
        if (oi == g_oc.end() || !oi->second || !alive(oi->second))
            return 0;
        if (!lua_isyieldable(L))
        {
            lua_rawcheckstack(L, na + 2);
            luaC_threadbarrier(L);
            setclvalue(L, L->top++, oi->second);
            lua_insert(L, 1);
            luaD_callint(L, L->top - na - 1, LUA_MULTRET, 0);
            return lua_gettop(L);
        }
        OReq rq;
        rq.orig = oi->second;
        rq.argCount = na;
        rq.hasNc = (L->namecall != nullptr);
        lua_rawcheckstack(L, 3);
        lua_createtable(L, na, rq.hasNc ? 1 : 0);
        const int tblIdx = lua_gettop(L);
        for (int i = 1; i <= na; ++i)
        {
            lua_pushvalue(L, i);
            lua_rawseti(L, tblIdx, i);
        }
        if (rq.hasNc)
        {
            lua_pushlstring(L, L->namecall->data, L->namecall->len);
            lua_rawseti(L, tblIdx, 0);
        }
        rq.argsRef = lua_ref(L, -1);
        lua_pop(L, 1);
        g_rq[L] = std::move(rq);
        lua_settop(L, 0);
        return lua_yield(L, 0);
    }
    auto hi = g_hk.find(self);
    if (hi == g_hk.end() || hi->second.empty())
        return 0;
    auto oi = g_oc.find(self);
    if (oi == g_oc.end() || !oi->second)
        return 0;
    Closure *hp = hi->second.back(), *oc = oi->second;
    if (!alive(hp) || !alive(oc))
        return 0;
    TString* snc = L->namecall;
    if (g_ph.count(L) || L->nCcalls >= 150 || L->baseCcalls >= 150)
    {
        int n = lua_gettop(L);
        lua_rawcheckstack(L, n + 1);
        luaC_threadbarrier(L);
        setclvalue(L, L->top++, oc);
        lua_insert(L, 1);
        luaD_callint(L, L->top - n - 1, LUA_MULTRET, lua_isyieldable(L) != 0);
        if (L->status == LUA_YIELD || L->status == LUA_BREAK || L->status == SCHEDULED_REENTRY)
            return -1;
        return lua_gettop(L);
    }
    lua_rawcheckstack(L, 2);
    lua_State* hl = lua_newthread(L);
    set_pr_ref(L);
    lua_pop(L, 1);
    if (L->userdata && !hl->userdata)
    {
        hl->userdata = L->userdata;
        g_borrowedUd.insert(hl);
    }
    if (snc)
        hl->namecall = snc;
    g_hp[hl] = L;
    if (hi->second.size() > 1)
    {
        g_cb[hl] = make_chain_closure(hl, self, static_cast<int>(hi->second.size()) - 1);
        g_cbRef[hl] = lua_ref(hl, -1);
        lua_pop(hl, 1);
    }
    else
    {
        g_cb[hl] = oc;
    }
    g_ph[L] = hl;
    struct HlGuard
    {
        lua_State* L;
        lua_State* hl;
        bool active = true;
        ~HlGuard()
        {
            if (active)
                hlclean(L, hl);
        }
    } hlGuard{L, hl};
    lua_settop(L, na);
    lua_rawcheckstack(hl, na + 2);
    opush(hl, hp);
    if (na > 0 && L->top - na >= L->base)
        lua_xmove(L, hl, na);
    int st = 0;
    try
    {
        BaseCcallsGuard cc(hl);
        st = lua_resume(hl, nullptr, na);
    }
    catch (...)
    {
        // The hook thread threw the client's own exception type. Keep the
        // original message if it made it onto the thread stack.
        std::string emsg = "oth: hook error";
        if (lua_gettop(hl) > 0)
        {
            const char* s = lua_tostring(hl, -1);
            if (s && *s)
                emsg = s;
        }
        hlGuard.active = false;
        hlclean(L, hl);
        lua_rawcheckstack(L, 3);
        lua_getglobal(L, "error");
        if (lua_isfunction(L, -1))
        {
            lua_pushstring(L, emsg.c_str());
            lua_call(L, 1, 0);
        }
        else
        {
            lua_pop(L, 1);
            lua_pushstring(L, emsg.c_str());
            lua_error(L);
        }
        return 0;
    }
    if (hl->ci && hl->ci->top < hl->top)
        hl->ci->top = hl->top;
    while (st == LUA_YIELD && g_rq.count(hl))
    {
        L->namecall = snc;
        st = preq(L, hl);
        if (st == -1)
            break;
        if (hl->ci && hl->ci->top < hl->top)
            hl->ci->top = hl->top;
    }
    L->namecall = snc;
    if (L->status == LUA_YIELD || L->status == LUA_BREAK || L->status == SCHEDULED_REENTRY)
    {
        hlGuard.active = false;
        return -1;
    }
    if (st == LUA_YIELD)
    {
        hlGuard.active = false;
        hlclean(L, hl);
        return 0;
    }
    hlGuard.active = false;
    if (st != LUA_OK && st != -1)
    {
        int ne = lua_gettop(hl);
        if (ne > 0)
        {
            lua_rawcheckstack(L, ne);
            lua_xmove(hl, L, ne);
        }
        else
            lua_pushstring(L, ("oth: err"));
        hlclean(L, hl);
        lua_error(L);
        return 0;
    }
    int nr = lua_gettop(hl);
    if (nr > 0)
    {
        lua_rawcheckstack(L, nr);
        lua_xmove(hl, L, nr);
    }
    hlclean(L, hl);
    expandstacklimit(L, L->top);
    return nr;
}
static int H(lua_State* L)
{
    try
    {
        return H_impl(L);
    }
    catch (...)
    {
        // The hook thread threw the client's own exception type. Re-raise it
        // through the client's Lua error function so its pcall handler, not
        // ours, unwinds the call.
        LOGF("Oth", "H caught exception");
        lua_rawcheckstack(L, 3);
        lua_getglobal(L, "error");
        if (lua_isfunction(L, -1))
        {
            lua_pushstring(L, "oth: hook error");
            lua_call(L, 1, 0);
        }
        else
        {
            lua_pop(L, 1);
            lua_pushstring(L, "oth: hook error");
            lua_error(L);
        }
        return 0;
    }
}

static int HC_impl(lua_State* L, int status)
{
    std::lock_guard<std::recursive_mutex> oth_lock(g_othStateMutex);
    if (g_hp.count(L))
        return lua_gettop(L);
    auto pi = g_ph.find(L);
    if (pi == g_ph.end())
        return 0;
    lua_State* hl = pi->second;
    struct HlGuard
    {
        lua_State* L;
        lua_State* hl;
        bool active = true;
        ~HlGuard()
        {
            if (active)
                hlclean(L, hl);
        }
    } hlGuard{L, hl};
    TString* snc = L->namecall;
    if (g_pn.count(L))
    {
        g_pn.erase(L);
        expandstacklimit(L, L->top);
        int nr = lua_gettop(L);
        if (nr > 0)
        {
            lua_rawcheckstack(hl, nr);
            lua_xmove(L, hl, nr);
        }
        int hs = 0;
        {
            BaseCcallsGuard cc(hl);
            hs = lua_resume(hl, L, nr);
        }
        if (hl->ci && hl->ci->top < hl->top)
            hl->ci->top = hl->top;
        while (hs == LUA_YIELD && g_rq.count(hl))
        {
            L->namecall = snc;
            hs = preq(L, hl);
            if (hs == -1)
                break;
            if (hl->ci && hl->ci->top < hl->top)
                hl->ci->top = hl->top;
        }
        L->namecall = snc;
        if (L->status == LUA_YIELD || L->status == LUA_BREAK || L->status == SCHEDULED_REENTRY)
        {
            hlGuard.active = false;
            return -1;
        }
        if (hs == LUA_YIELD)
        {
            hlGuard.active = false;
            hlclean(L, hl);
            return 0;
        }
        hlGuard.active = false;
        hlclean(L, hl);
        if (hs != LUA_OK && hs != -1)
        {
            int ne = lua_gettop(hl);
            if (ne > 0)
            {
                lua_rawcheckstack(L, ne);
                lua_xmove(hl, L, ne);
            }
            else
                lua_pushstring(L, ("oth: aerr"));
            lua_error(L);
            return 0;
        }
        int n = lua_gettop(hl);
        if (n > 0)
        {
            lua_rawcheckstack(L, n);
            lua_xmove(hl, L, n);
        }
        return n;
    }
    int na = lua_gettop(L);
    if (na > 0)
    {
        lua_rawcheckstack(hl, na);
        lua_xmove(L, hl, na);
    }
    int hs = 0;
    {
        BaseCcallsGuard cc(hl);
        hs = lua_resume(hl, L, na);
    }
    if (hl->ci && hl->ci->top < hl->top)
        hl->ci->top = hl->top;
    if (L->status == LUA_YIELD || L->status == LUA_BREAK || L->status == SCHEDULED_REENTRY)
    {
        if (g_rq.count(hl))
            preq(L, hl);
        lua_rawcheckstack(L, 1);
        luaC_threadbarrier(L);
        L->top->value.gc = reinterpret_cast<GCObject*>(hl);
        L->top->tt = LUA_TTHREAD;
        ++L->top;
        set_pr_ref(L);
        lua_pop(L, 1);
        g_ph[L] = hl;
        hlGuard.active = false;
        return lua_yield(L, 0);
    }
    hlGuard.active = false;
    hlclean(L, hl);
    if (hs != LUA_OK)
    {
        int ne = lua_gettop(hl);
        if (ne > 0)
        {
            lua_rawcheckstack(L, ne);
            lua_xmove(hl, L, ne);
        }
        else
            lua_pushstring(L, ("oth: cerr"));
        lua_error(L);
        return 0;
    }
    int n = lua_gettop(hl);
    if (n > 0)
    {
        lua_rawcheckstack(L, n);
        lua_xmove(hl, L, n);
    }
    return n;
}
static int HC(lua_State* L, int status)
{
    return HC_impl(L, status);
}

int api_hook(lua_State* L)
{
    std::lock_guard<std::recursive_mutex> oth_lock(g_othStateMutex);
    luaL_checktype(L, 1, LUA_TFUNCTION);
    luaL_checktype(L, 2, LUA_TFUNCTION);
    Closure* original = clvalue(luaA_toobject(L, 1));
    Closure* hook = clvalue(luaA_toobject(L, 2));
    if (!original->isC)
        luaL_error(L, ("oth.hook: C closure expected"));
    if (original == hook)
        luaL_error(L, ("oth.hook: target and hook must be different functions"));
    if (ihk(original))
    {
        // Multiple hooks on one target stack LIFO; the newest hook runs first.
        Closure* hp = owrap(L, 2);
        s_gc.prot(L, hp);
        g_hk[original].push_back(hp);
        opush(L, original);
        return 1;
    }
    oclone(L, 1);
    Closure* oc = clvalue(luaA_toobject(L, -1));
    s_gc.prot(L, oc);
    lua_pop(L, 1);
    Closure* hp = owrap(L, 2);
    s_gc.prot(L, hp);
    g_oc[original] = oc;
    g_hk[original].push_back(hp);
    if (!g_hf)
        g_hf = H;
    Closures::HideClosure(L, oc, original);
    original->c.f = H;
    original->c.cont = HC;
    opush(L, original);
    return 1;
}

int api_unhook(lua_State* L)
{
    std::lock_guard<std::recursive_mutex> oth_lock(g_othStateMutex);
    luaL_checktype(L, 1, LUA_TFUNCTION);
    if (!lua_isnoneornil(L, 2))
        luaL_checktype(L, 2, LUA_TFUNCTION);
    Closure* c = clvalue(luaA_toobject(L, 1));
    if (!ihk(c))
    {
        lua_pushboolean(L, false);
        return 1;
    }
    auto hi = g_hk.find(c);
    if (hi == g_hk.end() || hi->second.empty())
    {
        lua_pushboolean(L, false);
        return 1;
    }
    if (!lua_isnoneornil(L, 2))
    {
        Closure* wanted = clvalue(luaA_toobject(L, 2));
        auto matches = [wanted](Closure* h)
        {
            if (h == wanted)
                return true;
            auto wi = s_wm.find(h);
            return wi != s_wm.end() && wi->second == wanted;
        };
        auto it = std::find_if(hi->second.begin(), hi->second.end(), matches);
        if (it == hi->second.end())
        {
            lua_pushboolean(L, false);
            return 1;
        }
        Closure* removed = *it;
        hi->second.erase(it);
        s_gc.unprot(L, removed);
        s_wm.erase(removed);
        if (!hi->second.empty())
        {
            lua_pushboolean(L, true);
            return 1;
        }
    }
    else if (hi->second.size() != 1)
    {
        lua_pushboolean(L, false);
        return 1;
    }
    dclean(L, c);
    lua_pushboolean(L, true);
    return 1;
}

int api_iht(lua_State* L)
{
    std::lock_guard<std::recursive_mutex> oth_lock(g_othStateMutex);
    lua_pushboolean(L, g_hp.count(L) > 0);
    return 1;
}

int api_got(lua_State* L)
{
    std::lock_guard<std::recursive_mutex> oth_lock(g_othStateMutex);
    lua_State* Original = GetOriginalThread(L);
    if (!Original)
    {
        lua_pushnil(L);
        return 1;
    }
    lua_rawcheckstack(L, 1);
    luaC_threadbarrier(L);
    L->top->value.gc = reinterpret_cast<GCObject*>(Original);
    L->top->tt = LUA_TTHREAD;
    ++L->top;
    return 1;
}

static Closure* make_chain_closure(lua_State* L, Closure* target, int idx);

// Calls hook `idx` (1-based) of the target's chain; get_root_callback inside
// that hook resolves to the next hook below it, or the original closure.
static int chain_dispatch(lua_State* L)
{
    std::lock_guard<std::recursive_mutex> oth_lock(g_othStateMutex);
    Closure* self = clvalue(L->ci->func);
    if (self->nupvalues < 2 || self->c.upvals[0].tt != LUA_TFUNCTION)
        luaL_error(L, ("oth: bad hook chain"));
    Closure* target = clvalue(&self->c.upvals[0]);
    const int idx = static_cast<int>(self->c.upvals[1].value.n);
    auto hi = g_hk.find(target);
    auto oi = g_oc.find(target);
    if (hi == g_hk.end() || oi == g_oc.end() || idx < 1 || idx > static_cast<int>(hi->second.size()) ||
        !alive(hi->second[idx - 1]) || !alive(oi->second))
        luaL_error(L, ("oth: stale hook chain"));
    Closure* hook = hi->second[idx - 1];
    Closure* oc = oi->second;

    auto prevCb = g_cb.find(L);
    Closure* saved = prevCb != g_cb.end() ? prevCb->second : nullptr;
    bool hadCb = prevCb != g_cb.end();
    auto prevRef = g_cbRef.find(L);
    int savedRef = prevRef != g_cbRef.end() ? prevRef->second : LUA_NOREF;
    bool hadRef = prevRef != g_cbRef.end();

    if (idx > 1)
    {
        Closure* next = make_chain_closure(L, target, idx - 1);
        g_cb[L] = next;
        g_cbRef[L] = lua_ref(L, -1);
        lua_pop(L, 1);
    }
    else
    {
        g_cb[L] = oc;
        if (hadRef)
        {
            lua_unref(L, g_cbRef[L]);
            g_cbRef.erase(L);
        }
    }

    struct ChainGuard
    {
        lua_State* L;
        Closure* saved;
        bool hadCb;
        int savedRef;
        bool hadRef;
        bool active = true;
        ~ChainGuard()
        {
            if (!active)
                return;
            auto r = g_cbRef.find(L);
            if (r != g_cbRef.end())
            {
                lua_unref(L, r->second);
                g_cbRef.erase(r);
            }
            if (hadCb)
                g_cb[L] = saved;
            else
                g_cb.erase(L);
            if (hadRef)
                g_cbRef[L] = savedRef;
        }
    } guard{L, saved, hadCb, savedRef, hadRef};

    const int n = lua_gettop(L);
    lua_rawcheckstack(L, n + 2);
    luaC_threadbarrier(L);
    opush(L, hook);
    lua_insert(L, 1);
    luaD_callint(L, L->top - n - 1, LUA_MULTRET, lua_isyieldable(L) != 0);
    if (L->status == LUA_YIELD || L->status == LUA_BREAK || L->status == SCHEDULED_REENTRY)
    {
        guard.active = false;
        return -1;
    }
    return lua_gettop(L);
}

static Closure* make_chain_closure(lua_State* L, Closure* target, int idx)
{
    lua_rawcheckstack(L, 4);
    luaC_threadbarrier(L);
    setclvalue(L, L->top++, target);
    L->top->value.n = static_cast<double>(idx);
    L->top->tt = LUA_TNUMBER;
    L->top++;
    lua_pushcclosure(L, chain_dispatch, nullptr, 2);
    return clvalue(luaA_toobject(L, -1));
}

int api_grc(lua_State* L)
{
    std::lock_guard<std::recursive_mutex> oth_lock(g_othStateMutex);
    auto i = g_cb.find(L);
    if (i == g_cb.end() || !i->second || !alive(i->second))
    {
        if (!g_hp.count(L))
            luaL_error(L, ("not running on a hook thread"));
        lua_pushnil(L);
        return 1;
    }
    lua_rawcheckstack(L, 2);
    luaC_threadbarrier(L);
    setclvalue(L, L->top++, i->second);
    lua_pushcclosure(L, oproxy, nullptr, 1);
    return 1;
}

int api_ih(lua_State* L)
{
    std::lock_guard<std::recursive_mutex> oth_lock(g_othStateMutex);
    luaL_checktype(L, 1, LUA_TFUNCTION);
    Closure* c = clvalue(luaA_toobject(L, 1));
    lua_pushboolean(L, g_oc.count(c) > 0);
    return 1;
}

int api_gh(lua_State* L)
{
    std::lock_guard<std::recursive_mutex> oth_lock(g_othStateMutex);
    luaL_checktype(L, 1, LUA_TFUNCTION);
    Closure* c = clvalue(luaA_toobject(L, 1));
    auto hi = g_hk.find(c);
    if (hi == g_hk.end() || hi->second.empty() || !alive(hi->second.back()))
    {
        lua_pushnil(L);
        return 1;
    }
    opush(L, hi->second.back());
    return 1;
}

int api_rh(lua_State* L)
{
    std::lock_guard<std::recursive_mutex> oth_lock(g_othStateMutex);
    luaL_checktype(L, 1, LUA_TFUNCTION);
    luaL_checktype(L, 2, LUA_TFUNCTION);
    Closure* o = clvalue(luaA_toobject(L, 1));
    Closure* h = clvalue(luaA_toobject(L, 2));
    if (h->isC)
        luaL_error(L, ("Lua closure expected"));
    if (g_oc.find(o) == g_oc.end())
        luaL_error(L, ("not hooked"));
    auto hi = g_hk.find(o);
    if (hi != g_hk.end() && !hi->second.empty())
    {
        Closure* prev = hi->second.back();
        s_gc.unprot(L, prev);
        s_wm.erase(prev);
        Closure* np = owrap(L, 2);
        s_gc.prot(L, np);
        hi->second.back() = np;
    }
    else
    {
        Closure* np = owrap(L, 2);
        s_gc.prot(L, np);
        g_hk[o].push_back(np);
    }
    lua_pushboolean(L, true);
    return 1;
}

// A target thread is usable only when it is a live thread of this global state
// and lua_costatus reports it suspended: driving lua_pcall onto a running
// thread or a finished coroutine would corrupt frames still owned by the VM.
static bool is_suspended_target_thread(lua_State* L, lua_State* co)
{
    if (!L || !co || co == L)
        return false;
    if (!IsPtrValid((uintptr_t)co))
        return false;
    if (!co->global || co->global != L->global)
        return false;
    return lua_costatus(L, co) == LUA_COSUS;
}

static void unref_fake_frames(lua_State* L, std::vector<FakeFrameInfo>& frames)
{
    for (auto& frame : frames)
    {
        if (frame.funcRef > LUA_REFNIL)
            lua_unref(L, frame.funcRef);
        frame.funcRef = LUA_NOREF;
    }
    frames.clear();
}

// trampoline_call(fn, fakeStack, options, ...): protected call returning
// (success, results...). options.env/identity/thread are honoured; the first
int tc(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TFUNCTION);
    luaL_checktype(L, 2, LUA_TTABLE);
    if (lua_gettop(L) >= 3)
        luaL_checktype(L, 3, LUA_TTABLE);
    const int top = lua_gettop(L);

    std::vector<FakeFrameInfo> fakeFrames;
    {
        const int nFrames = static_cast<int>(lua_objlen(L, 2));
        for (int idx = 1; idx <= nFrames; ++idx)
        {
            lua_rawgeti(L, 2, idx);
            if (!lua_istable(L, -1))
            {
                unref_fake_frames(L, fakeFrames);
                luaL_argerror(L, 2, ("fakeStack entries must be tables"));
            }

            FakeFrameInfo info;
            lua_getfield(L, -1, "currentline");
            if (!lua_isnumber(L, -1))
            {
                unref_fake_frames(L, fakeFrames);
                luaL_argerror(L, 2, ("fakeStack frame missing 'currentline' number"));
            }
            info.line = static_cast<int>(lua_tointeger(L, -1));
            lua_pop(L, 1);
            if (info.line < 2)
                info.line = 2;

            lua_getfield(L, -1, "name");
            if (lua_isstring(L, -1))
                info.name = lua_tostring(L, -1);
            lua_pop(L, 1);

            lua_getfield(L, -1, "func");
            if (!lua_isfunction(L, -1))
            {
                unref_fake_frames(L, fakeFrames);
                luaL_argerror(L, 2, ("fakeStack frame missing 'func' function"));
            }
            lua_pushvalue(L, -1);
            info.funcRef = lua_ref(L, -1);
            lua_pop(L, 1);

            if (info.name.empty() && info.funcRef != LUA_NOREF)
            {
                lua_Debug frameInfo;
                lua_getref(L, info.funcRef);
                if (lua_getinfo(L, -1, "n", &frameInfo) != 0 && frameInfo.name != nullptr)
                    info.name = frameInfo.name;
                lua_pop(L, 1);
            }
            if (info.name.empty())
                info.name = "FakeCaller";

            fakeFrames.push_back(std::move(info));
            lua_pop(L, 1);
        }
    }

    TrampolineCallState st{};
    lua_State* targetThread = nullptr;
    // Registry anchor for the target thread, held across the lua_pcall.
    int targetThreadRef = LUA_NOREF;
    st.identityThread = L;
    bool hasCustomEnv = false;
    int scriptOptRef = LUA_NOREF;
    bool hasIdentityOpt = false;
    int requestedIdentity = 0;

    if (top >= 3 && lua_istable(L, 3))
    {
        lua_rawgetfield(L, 3, "env");
        if (lua_istable(L, -1))
            hasCustomEnv = true;
        lua_pop(L, 1);

        lua_rawgetfield(L, 3, "script");
        if (!lua_isnil(L, -1))
        {
            if (!lua_isuserdata(L, -1))
            {
                unref_fake_frames(L, fakeFrames);
                luaL_argerror(L, 3, ("options.script must be a LuaSourceContainer"));
            }
            lua_getfield(L, -1, "IsA");
            if (lua_isfunction(L, -1))
            {
                lua_pushvalue(L, -2);
                lua_pushstring(L, "LuaSourceContainer");
                const bool isScript = (lua_pcall(L, 2, 1, 0) == LUA_OK && lua_toboolean(L, -1) != 0);
                lua_pop(L, 1);
                if (!isScript)
                {
                    unref_fake_frames(L, fakeFrames);
                    luaL_argerror(L, 3, ("options.script must be a LuaSourceContainer"));
                }
            }
            else
                lua_pop(L, 1);
            lua_pushvalue(L, -1);
            scriptOptRef = lua_ref(L, -1);
        }
        lua_pop(L, 1);

        lua_rawgetfield(L, 3, "identity");
        if (lua_isnumber(L, -1))
        {
            hasIdentityOpt = true;
            requestedIdentity = static_cast<int>(lua_tointeger(L, -1));
        }
        lua_pop(L, 1);

        // The thread option is read last: every other option can raise through
        // luaL_argerror above, and the registry anchor taken here would leak
        // across that longjmp. Running or finished threads fall back to L.
        lua_rawgetfield(L, 3, "thread");
        if (lua_isthread(L, -1))
        {
            lua_State* candidate = lua_tothread(L, -1);
            if (is_suspended_target_thread(L, candidate))
            {
                // Anchor the thread in the registry: the option value leaves
                // L's stack before lua_pcall runs on it, so GC would otherwise
                // be free to collect the thread mid-call.
                lua_pushvalue(L, -1);
                const int ref = lua_ref(L, -1);
                lua_pop(L, 1);
                if (ref != LUA_NOREF && ref != LUA_REFNIL)
                {
                    targetThreadRef = ref;
                    targetThread = candidate;
                    st.requestedGameThread = true;
                }
            }
        }
        lua_pop(L, 1);
    }

    st.identityThread = targetThread ? targetThread : L;
    if (hasIdentityOpt && !targetThread && st.identityThread->userdata)
    {
        st.oldIdentity = st.identityThread->userdata->Identity;
        st.oldIdentityCaps = st.identityThread->userdata->Capabilities;
        st.identityThread->userdata->Identity = requestedIdentity;
        st.identityThread->userdata->Capabilities =
            requestedIdentity >= 7 ? MaxCapabilities
                                   : (0xFFFFFFFFFFFFFF00ULL | Roblox::GetCapabilities(&requestedIdentity));
        st.changedIdentity = true;

        const uintptr_t identityPtr =
            Roblox::GetIdentityStruct(*reinterpret_cast<uintptr_t*>(Offsets::RobloxThread::IdentityPtr));
        if (identityPtr)
        {
            st.oldTlsIdentity = *reinterpret_cast<uint64_t*>(identityPtr);
            st.oldTlsCaps = *reinterpret_cast<uint64_t*>(identityPtr + Offsets::Capabilities::Capabilities);
            *reinterpret_cast<uint64_t*>(identityPtr) = static_cast<uint64_t>(requestedIdentity);
            *reinterpret_cast<uint64_t*>(identityPtr + Offsets::Capabilities::Capabilities) =
                st.identityThread->userdata->Capabilities;
            st.changedTls = true;
        }
    }

    st.execThread = targetThread ? targetThread : L;
    st.callback = clvalue(luaA_toobject(L, 1));
    st.savedCallbackEnv = st.callback ? st.callback->env : nullptr;
    if (hasCustomEnv && top >= 3 && lua_istable(L, 3))
    {
        lua_rawgetfield(L, 3, "env");
        if (lua_istable(L, -1))
        {
            LuaTable* customEnvTbl = hvalue(luaA_toobject(L, -1));
            const int envIdx = lua_gettop(L);
            if (!lua_getmetatable(L, envIdx))
            {
                lua_newtable(L);
                if (st.savedCallbackEnv)
                {
                    luaC_threadbarrier(L);
                    sethvalue(L, L->top, st.savedCallbackEnv);
                    incr_top(L);
                    lua_setfield(L, -2, ("__index"));
                }
                else if (st.execThread && st.execThread->gt)
                {
                    luaC_threadbarrier(L);
                    sethvalue(L, L->top, st.execThread->gt);
                    incr_top(L);
                    lua_setfield(L, -2, ("__index"));
                }
                lua_setmetatable(L, envIdx);
                lua_pushvalue(L, envIdx);
                st.customEnvRef = lua_ref(L, -1);
                lua_pop(L, 1);
                st.clearEnvMetatable = true;
            }
            else
            {
                lua_pop(L, 1);
            }
            lua_setfenv(L, 1);
            st.restoreCallbackEnv = true;
            if (st.execThread && customEnvTbl)
            {
                st.savedThreadGt = st.execThread->gt;
                st.execThread->gt = customEnvTbl;
                luaC_objbarrier(st.execThread, st.execThread, customEnvTbl);
                st.restoreThreadGt = true;
            }
        }
        else
            lua_pop(L, 1);
    }

    if (!hasCustomEnv && st.callback &&
        ((!targetThread && scriptOptRef != LUA_NOREF) ||
         (targetThread && targetThread->userdata && !targetThread->userdata->Script.expired())))
    {
        lua_rawcheckstack(L, 5);
        lua_newtable(L);
        const int scriptEnvIdx = lua_gettop(L);
        lua_newtable(L);
        if (st.savedCallbackEnv)
        {
            luaC_threadbarrier(L);
            sethvalue(L, L->top, st.savedCallbackEnv);
            incr_top(L);
            lua_setfield(L, -2, ("__index"));
        }
        lua_setmetatable(L, scriptEnvIdx);
        if (scriptOptRef != LUA_NOREF)
            lua_getref(L, scriptOptRef);
        else
        {
            if (auto lockedScript = targetThread->userdata->Script.lock())
                Roblox::InstanceBridge::SharedInstance(L, std::reinterpret_pointer_cast<std::uintptr_t*>(lockedScript));
            else
                lua_pushnil(L);
        }
        lua_setfield(L, scriptEnvIdx, ("script"));
        lua_pushvalue(L, scriptEnvIdx);
        st.scriptEnvRef = lua_ref(L, -1);
        lua_pop(L, 1);

        st.callback->env = hvalue(luaA_toobject(L, scriptEnvIdx));
        luaC_objbarrier(L, st.callback, st.callback->env);
        st.restoreCallbackEnv = true;
        lua_pop(L, 1);
    }
    if (scriptOptRef != LUA_NOREF)
        lua_unref(L, scriptOptRef);

    uint64_t savedTargetCapabilities =
        targetThread && targetThread->userdata ? targetThread->userdata->Capabilities : 0;
    if (targetThread && targetThread->userdata && !hasIdentityOpt)
        targetThread->userdata->Capabilities = 0x3FFFFFFFFFFF00ULL;

    g_inTrampoline.fetch_add(1, std::memory_order_acq_rel);
    if (st.requestedGameThread)
        g_trampolineGameThread.fetch_add(1, std::memory_order_acq_rel);

    if (top >= 3)
        lua_remove(L, 3);
    if (top >= 2)
        lua_remove(L, 2);
    const int callArgs = lua_gettop(L) - 1;
    st.execThread = targetThread ? targetThread : L;
    st.hasFakeFrames = !fakeFrames.empty();
    if (st.hasFakeFrames)
    {
        std::lock_guard<std::recursive_mutex> lock(g_othStateMutex);
        auto existing = g_activeFakeFrames.find(st.execThread);
        if (existing != g_activeFakeFrames.end())
            unref_fake_frames(L, existing->second);
        g_activeFakeFrames[st.execThread] = std::move(fakeFrames);
    }

    if (targetThread)
    {
        const uint8_t oldStatus = targetThread->status;
        // Save stack offsets (not raw StkId pointers) because lua_rawcheckstack
        // and lua_pcall may reallocate targetThread->stack.
        const ptrdiff_t oldTopOff = savestack(targetThread, targetThread->top);
        const ptrdiff_t oldBaseOff = savestack(targetThread, targetThread->base);

        targetThread->status = 0;
        lua_rawcheckstack(targetThread, callArgs + 1);
        luaC_threadbarrier(targetThread);
        lua_pushvalue(L, 1);
        lua_xmove(L, targetThread, 1);
        for (int i = 2; i <= callArgs + 1; ++i)
        {
            lua_pushvalue(L, i);
            lua_xmove(L, targetThread, 1);
        }

        for (int i = 0; i <= callArgs; ++i)
            lua_remove(L, 1);
        const int status = lua_pcall(targetThread, callArgs, LUA_MULTRET, 0);

        const StkId oldTopPtr = restorestack(targetThread, oldTopOff);
        const int produced = static_cast<int>(targetThread->top - oldTopPtr);
        if (produced > 0)
        {
            lua_rawcheckstack(L, produced);
            lua_xmove(targetThread, L, produced);
        }
        targetThread->top = restorestack(targetThread, oldTopOff);
        targetThread->base = restorestack(targetThread, oldBaseOff);
        targetThread->status = oldStatus;
        if (targetThread->userdata && !hasIdentityOpt)
            targetThread->userdata->Capabilities = savedTargetCapabilities;
        if (targetThreadRef != LUA_NOREF)
        {
            lua_unref(L, targetThreadRef);
            targetThreadRef = LUA_NOREF;
        }
        CleanupTrampolineCallState(L, st);
        if (status != LUA_OK)
        {
            lua_pushboolean(L, false);
            lua_pushvalue(L, -2);
            return 2;
        }
        lua_pushboolean(L, true);
        lua_insert(L, 1);
        return lua_gettop(L);
    }

    {
        std::lock_guard<std::recursive_mutex> lock(g_othStateMutex);
        g_trampolineCallStates[L] = st;
    }
    return lua_pcallyieldable(L, callArgs, LUA_MULTRET, 0);
}

bool IsHookedClosure(Closure* c)
{
    std::lock_guard<std::recursive_mutex> oth_lock(g_othStateMutex);
    return c && g_oc.count(c) > 0;
}
lua_CFunction GetOriginalCF(Closure* c)
{
    std::lock_guard<std::recursive_mutex> oth_lock(g_othStateMutex);
    if (!c)
        return nullptr;
    auto it = g_oc.find(c);
    if (it != g_oc.end() && it->second)
        return it->second->c.f;
    return nullptr;
}

int checkcallstack(lua_State* L)
{
    lua_State* state = L;
    {
        std::lock_guard<std::recursive_mutex> oth_lock(g_othStateMutex);
        auto hp = g_hp.find(L);
        if (hp != g_hp.end() && hp->second)
            state = hp->second;
    }

    const char* filter = luaL_optstring(L, 1, "b");
    int level = static_cast<int>(luaL_optinteger(L, 2, 0));

    bool wantExecutor = false;
    bool wantGame = false;
    for (const char* p = filter; *p; ++p)
    {
        if (*p == 'e')
            wantExecutor = true;
        else if (*p == 'g')
            wantGame = true;
        else if (*p == 'b')
            wantExecutor = wantGame = true;
        else
            luaL_argerror(L, 1, "invalid filter");
    }
    if (!wantExecutor && !wantGame)
        luaL_argerror(L, 1, "invalid filter");
    if (level < 0)
    {
        lua_pushboolean(L, false);
        return 1;
    }

    if (!lua_isnoneornil(L, 2))
    {
        CallInfo* frame = state->ci - level;
        if (frame <= state->base_ci || !frame->func || !ttisfunction(frame->func))
        {
            lua_pushboolean(L, false);
            return 1;
        }
        Closure* cl = clvalue(frame->func);
        const bool ours = Closures::IsExecutorClosure(cl);
        lua_pushboolean(L, (ours && wantExecutor) || (!ours && wantGame));
        return 1;
    }

    for (CallInfo* frame = state->ci - 1; frame > state->base_ci; --frame)
    {
        if (!frame->func || !ttisfunction(frame->func))
            continue;
        Closure* cl = clvalue(frame->func);
        const bool ours = Closures::IsExecutorClosure(cl);
        if ((ours && wantExecutor) || (!ours && wantGame))
        {
            lua_pushboolean(L, true);
            return 1;
        }
    }
    lua_pushboolean(L, false);
    return 1;
}

int trampoline_hook(lua_State* L)
{
    // Docs-only API (no reference implementation in supQ / Real sources).
    lua_pushvalue(L, 1);
    return 1;
}

int api_stats(lua_State* L)
{
    lua_createtable(L, 0, 5);
    lua_pushinteger(L, static_cast<int>(g_dispatches.load(std::memory_order_relaxed)));
    lua_setfield(L, -2, ("dispatches"));
    lua_pushinteger(L, static_cast<int>(g_deliveries.load(std::memory_order_relaxed)));
    lua_setfield(L, -2, ("deliveries"));
    lua_pushinteger(L, 0);
    lua_setfield(L, -2, ("syncCompletions"));
    lua_pushinteger(L, 0);
    lua_setfield(L, -2, ("deliveredResults"));
    lua_pushinteger(L, 0);
    lua_setfield(L, -2, ("deliveredErrors"));
    return 1;
}

void register_lib(lua_State* L)
{
    const int entryTop = lua_gettop(L);
    lua_newtable(L);
    Environment->make_table_function(L, ("hook"), api_hook, Oth::funcnameinc++);
    Environment->make_table_function(L, ("unhook"), api_unhook, Oth::funcnameinc++);
    Environment->make_table_function(L, ("un_hook"), api_unhook, Oth::funcnameinc++);
    Environment->make_table_function(L, ("get_root_callback"), api_grc, Oth::funcnameinc++);
    Environment->make_table_function(L, ("getrootcallback"), api_grc, Oth::funcnameinc++);
    Environment->make_table_function(L, ("is_hook_thread"), api_iht, Oth::funcnameinc++);
    Environment->make_table_function(L, ("ishookthread"), api_iht, Oth::funcnameinc++);
    Environment->make_table_function(L, ("get_original_thread"), api_got, Oth::funcnameinc++);
    Environment->make_table_function(L, ("getoriginalthread"), api_got, Oth::funcnameinc++);
    Environment->make_table_function(L, ("_stats"), api_stats, Oth::funcnameinc++);
    Environment->make_table_function(L, ("is_hooked"), api_ih, Oth::funcnameinc++);
    Environment->make_table_function(L, ("get_hook"), api_gh, Oth::funcnameinc++);
    Environment->make_table_function(L, ("gethook"), api_gh, Oth::funcnameinc++);
    Environment->make_table_function(L, ("replace_hook"), api_rh, Oth::funcnameinc++);
    lua_setglobal(L, ("oth"));
    Environment->make_global(L, ("checkcallstack"), checkcallstack, Oth::funcnameinc++);
    {
        const std::string& source = EmbeddedScripts::Get(EmbeddedScripts::Id::TrampolineHook);
        if (!source.empty())
        {
            std::string bytecode = Execution::CompileScript(source);
            if (luau_load(L, "=trampoline_hook", bytecode.data(), bytecode.size(), 0) == LUA_OK)
            {
                if (lua_pcall(L, 0, 0, 0) != LUA_OK)
                    lua_pop(L, 1);
                else
                    lua_pop(L, 1);
            }
        }
    }
    lua_pushcclosurek(L, tc, ("trampoline_call"), 0, tc_cont);
    Environment->TrackClosure(clvalue(index2addr(L, -1)));
    lua_setglobal(L, ("trampoline_call"));
    lua_pushcclosurek(L, tc, ("trampolinecall"), 0, tc_cont);
    Environment->TrackClosure(clvalue(index2addr(L, -1)));
    lua_setglobal(L, ("trampolinecall"));
    lua_settop(L, entryTop);
}

void ResetLibrary()
{
    std::lock_guard<std::recursive_mutex> lock(g_othStateMutex);
    g_othGeneration.fetch_add(1, std::memory_order_acq_rel);
    g_inTrampoline.store(0, std::memory_order_release);
    g_trampolineGameThread.store(0, std::memory_order_release);
    s_pg.inv();
    g_hf = nullptr;
    g_oc.clear();
    g_hk.clear();
    g_hp.clear();
    g_cb.clear();
    g_cbRef.clear();
    g_ph.clear();
    g_pr.clear();
    g_rq.clear();
    g_pn.clear();
    g_orig.clear();
    g_fwd.clear();
    s_wm.clear();
    s_gc.drop();
    g_borrowedUd.clear();
    g_activeFakeFrames.clear();
    g_trampolineCallStates.clear();
}
} // namespace Oth
