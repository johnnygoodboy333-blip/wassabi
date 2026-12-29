#include "client/env/libs/debug/Debug.hpp"

#include "client/env/env.hpp"
#include "client/env/hooks/hooks.hpp"
#include "client/env/libs/cache/cache.hpp"
#include "client/env/libs/closures/closures.hpp"
#include "client/env/libs/script/script.hpp"
#include "core/execution/execution.hpp"
#include "utils/utils.hpp"

#include <lapi.h>

#include <mutex>
#include <unordered_map>
namespace Debug
{

// ============================================================================
// ProtoProxy: inactive nested protos as userdata (no clone, no callable body)
// ============================================================================

struct ProtoProxyData
{
    Proto* proto = nullptr;
    int keepRef = LUA_NOREF; // registry ref keeping whatever owns `proto` alive
};

static constexpr const char* kProtoProxyMtName = "Orion.ProtoProxy";
static constexpr const char* kProtoProxyType = "ProtoProxy";

static int32_t proto_instruction_hash(const Proto* p)
{
    uint32_t h = 2166136261u; // FNV-1a over raw instruction bytes
    if (p && p->code && p->sizecode > 0)
    {
        const unsigned char* data = reinterpret_cast<const unsigned char*>(p->code);
        const size_t n = static_cast<size_t>(p->sizecode) * sizeof(Instruction);
        for (size_t i = 0; i < n; ++i)
        {
            h ^= data[i];
            h *= 16777619u;
        }
    }
    return static_cast<int32_t>(h);
}

static bool is_proto_proxy(lua_State* L, int idx)
{
    if (lua_type(L, idx) != LUA_TUSERDATA)
        return false;
    if (!lua_getmetatable(L, idx))
        return false;
    lua_getfield(L, LUA_REGISTRYINDEX, kProtoProxyMtName);
    const bool match = lua_rawequal(L, -1, -2) != 0;
    lua_pop(L, 2);
    return match;
}

static ProtoProxyData* check_proto_proxy(lua_State* L, int idx)
{
    return static_cast<ProtoProxyData*>(luaL_checkudata(L, idx, kProtoProxyMtName));
}

static const char* proto_debug_name(const Proto* p)
{
    if (p && p->debugname)
        return getstr(p->debugname);
    return "";
}

// ============================================================================
// Source spoofing (getspoofsource / setspoofsource)
//
// Overrides the chunk source that debug.info / debug.getinfo / debug.getcallstack
// report, without touching Proto::source, so the chunk keeps decompiling to its
// real text. Entries are keyed by Proto and fingerprinted (code pointer, size,
// linedefined) so a Proto freed and a new one allocated at the same address
// cannot inherit a dead spoof.
// ============================================================================

struct SpoofedSourceEntry
{
    const Instruction* code = nullptr;
    int sizecode = 0;
    int linedefined = 0;
    std::string source;
};

static constexpr size_t kMaxSpoofedSourceLen = 1u << 20; // 1 MiB
static constexpr size_t kMaxSpoofedSourceEntries = 4096;

static std::unordered_map<const Proto*, SpoofedSourceEntry> g_SpoofedSources;
static std::mutex g_SpoofedSourcesMutex;

bool spoofed_source_for(const Proto* p, std::string& out)
{
    if (!p)
        return false;
    std::lock_guard<std::mutex> guard(g_SpoofedSourcesMutex);
    auto it = g_SpoofedSources.find(p);
    if (it == g_SpoofedSources.end())
        return false;
    const SpoofedSourceEntry& entry = it->second;
    if (entry.code != p->code || entry.sizecode != p->sizecode || entry.linedefined != p->linedefined)
    {
        g_SpoofedSources.erase(it); // address reused by a different Proto
        return false;
    }
    out = entry.source;
    return true;
}

// Resolves a spoof target: Lua function, stack level number, or ProtoProxy.
static Proto* spoof_target_proto(lua_State* L, int idx)
{
    if (is_proto_proxy(L, idx))
        return check_proto_proxy(L, idx)->proto;
    if (lua_isfunction(L, idx))
    {
        Closure* cl = clvalue(luaA_toobject(L, idx));
        if (Closure* inner = Closures::loadstring_inner_closure(cl))
            cl = inner;
        if (!cl || cl->isC)
            luaL_argerror(L, idx, ("Lua function expected"));
        return cl->l.p;
    }
    if (lua_isnumber(L, idx))
    {
        const int level = static_cast<int>(lua_tointeger(L, idx));
        if (level <= 0)
            luaL_argerror(L, idx, ("level out of range"));
        lua_Debug ar{};
        if (!lua_getinfo(L, level, ("f"), &ar) || !lua_isfunction(L, -1))
            luaL_argerror(L, idx, ("invalid level"));
        Closure* cl = clvalue(luaA_toobject(L, -1));
        lua_pop(L, 1);
        if (Closure* inner = Closures::loadstring_inner_closure(cl))
            cl = inner;
        if (!cl || cl->isC)
            luaL_argerror(L, idx, ("level points to c function"));
        return cl->l.p;
    }
    luaL_argerror(L, idx, ("function, level, or ProtoProxy expected"));
    return nullptr;
}

static int proto_proxy_index(lua_State* L)
{
    ProtoProxyData* ud = check_proto_proxy(L, 1);
    if (lua_type(L, 2) == LUA_TSTRING)
    {
        const char* key = lua_tostring(L, 2);
        if (key && strcmp(key, "CodeHash") == 0)
        {
            lua_pushinteger(L, proto_instruction_hash(ud->proto));
            return 1;
        }
    }
    lua_pushnil(L);
    return 1;
}

static int proto_proxy_call(lua_State*)
{
    return 0; // inactive protos run nothing, nested functions don't run
}

static int proto_proxy_tostring(lua_State* L)
{
    lua_pushstring(L, kProtoProxyType);
    return 1;
}

static std::vector<std::pair<lua_State*, int>> g_PendingProtoUnrefs;
static std::mutex g_PendingProtoUnrefsMutex;

static void drain_proto_unrefs(lua_State* L)
{
    if (!L)
        return;
    std::vector<int> refs;
    {
        std::lock_guard<std::mutex> guard(g_PendingProtoUnrefsMutex);
        if (g_PendingProtoUnrefs.empty())
            return;
        auto it = g_PendingProtoUnrefs.begin();
        while (it != g_PendingProtoUnrefs.end())
        {
            if (it->first == L)
            {
                if (it->second > LUA_REFNIL)
                    refs.push_back(it->second);
                it = g_PendingProtoUnrefs.erase(it);
            }
            else
                ++it;
        }
    }
    for (int ref : refs)
        lua_unref(L, ref);
}

static void proto_proxy_dtor(lua_State* L, void* userdata)
{
    auto* ud = static_cast<ProtoProxyData*>(userdata);
    // Removing refs inside GC teardown is unsafe; queue them for the next
    // debug call on the same state so repeated getproto/getprotos stops
    // pinning every owning closure forever.
    if (L && ud && ud->keepRef > LUA_REFNIL)
    {
        std::lock_guard<std::mutex> guard(g_PendingProtoUnrefsMutex);
        if (g_PendingProtoUnrefs.size() < 4096)
            g_PendingProtoUnrefs.emplace_back(L, ud->keepRef);
    }
    if (ud)
        ud->keepRef = LUA_NOREF;
}

static void ensure_proto_proxy_mt(lua_State* L)
{
    if (luaL_newmetatable(L, kProtoProxyMtName))
    {
        lua_pushstring(L, kProtoProxyType);
        lua_setfield(L, -2, "__type");

        lua_pushcfunction(L, proto_proxy_index, "ProtoProxy.__index");
        lua_setfield(L, -2, "__index");

        lua_pushcfunction(L, proto_proxy_call, "ProtoProxy.__call");
        lua_setfield(L, -2, "__call");

        lua_pushcfunction(L, proto_proxy_tostring, "ProtoProxy.__tostring");
        lua_setfield(L, -2, "__tostring");

        lua_pushstring(L, kProtoProxyType);
        lua_setfield(L, -2, "__metatable");

        lua_setreadonly(L, -1, true); // shared metatable is immutable
    }
    lua_pop(L, 1);
}

// ownerIdx: absolute stack index of the value that owns `proto`, or 0.
static void push_proto_proxy(lua_State* L, Proto* proto, int ownerIdx)
{
    drain_proto_unrefs(L);
    lua_rawcheckstack(L, 1);

    auto* ud = static_cast<ProtoProxyData*>(lua_newuserdatadtor(L, sizeof(ProtoProxyData), proto_proxy_dtor));
    ud->proto = proto;
    ud->keepRef = LUA_NOREF;

    if (ownerIdx != 0)
    {
        lua_pushvalue(L, ownerIdx); // ownerIdx refers to the stack before our push
        ud->keepRef = lua_ref(L, -1);
        lua_pop(L, 1);
    }

    ensure_proto_proxy_mt(L); // pushes + pops mt
    lua_getfield(L, LUA_REGISTRYINDEX, kProtoProxyMtName);
    lua_setmetatable(L, -2);
}

// debug.info(proxy, options) -> values in option order (matches db_info forms)
int push_proto_proxy_info(lua_State* L, int proxyIdx, const char* options)
{
    ProtoProxyData* ud = check_proto_proxy(L, proxyIdx);
    Proto* p = ud->proto;

    const char* it = options ? options : "";
    bool occurs[26] = {};
    int results = 0;

    for (; *it; ++it)
    {
        const unsigned char c = static_cast<unsigned char>(*it);
        if (unsigned(c - 'a') < 26)
        {
            if (occurs[c - 'a'])
                luaL_argerror(L, 2, "duplicate option");
            occurs[c - 'a'] = true;
        }

        switch (*it)
        {
        case 's':
        {
            std::string spoofed;
            const bool isSpoofed = spoofed_source_for(p, spoofed);
            const char* source = isSpoofed ? spoofed.c_str() : (p && p->source ? getstr(p->source) : "");
            if (source[0] == '@' || source[0] == '=')
                source++;
            lua_pushstring(L, source);
            results++;
            break;
        }
        case 'l':
            lua_pushinteger(L, p ? p->linedefined : -1);
            results++;
            break;
        case 'n':
            lua_pushstring(L, proto_debug_name(p));
            results++;
            break;
        case 'f':
            lua_pushvalue(L, proxyIdx); // identity for inactive protos
            results++;
            break;
        case 'a':
            lua_pushinteger(L, p ? p->numparams : 0);
            lua_pushboolean(L, p ? p->is_vararg != 0 : false);
            results += 2;
            break;
        default:
            luaL_argerror(L, 2, "invalid option");
        }
    }
    return results;
}

bool debug_is_proto_proxy(lua_State* L, int idx)
{
    return is_proto_proxy(L, idx);
}

Proto* debug_proto_proxy_proto(lua_State* L, int idx)
{
    if (!is_proto_proxy(L, idx))
        return nullptr;
    return check_proto_proxy(L, idx)->proto;
}

static Closure* header_get_function(lua_State* L, bool allowCclosure = false, bool popcl = true)

{
    luaL_checkany(L, 1);
    if (!(lua_isfunction(L, 1) || lua_isnumber(L, 1)))
    {
        luaL_argerror(L, 1, ("function or number"));
    }
    int level = 0;
    if (lua_isnumber(L, 1))
    {
        level = lua_tointeger(L, 1);
        if (level <= 0)
        {
            luaL_argerror(L, 1, ("level out of range"));
        }
    }
    else if (lua_isfunction(L, 1))
    {
        level = -lua_gettop(L);
    }
    lua_Debug ar;
    if (!lua_getinfo(L, level, ("f"), &ar))
    {
        luaL_argerror(L, 1, ("invalid level"));
    }
    if (!lua_isfunction(L, -1))
        luaL_argerror(L, 1, ("level does not point to a function"));
    auto function = clvalue(luaA_toobject(L, -1));
    // A loadstring wrapper is a C closure around a Lua chunk; proto queries
    // on it resolve against the chunk it would call.
    if (Closure* inner = Closures::loadstring_inner_closure(function))
    {
        function = inner;
        if (!popcl)
        {
            Closures::push_closure(L, inner);
            lua_remove(L, -2);
        }
    }
    if (function->isC && !allowCclosure)
        luaL_argerror(L, 1, ("level points to c function"));
    if (popcl)
        lua_pop(L, 1);
    return function;
}
static const char* aux_upvalue_2(Closure* f, int n, TValue** val)
{
    if (f->isC)
    {
        if (!(1 <= n && n <= f->nupvalues))
            return NULL;
        *val = &f->c.upvals[n - 1];
        return ("");
    }
    else
    {
        Proto* p = f->l.p;
        if (!(1 <= n && n <= p->nups))
            return NULL;
        TValue* r = &f->l.uprefs[n - 1];
        *val = ttisupval(r) ? upvalue(r)->v : r;
        if (!(1 <= n && n <= p->sizeupvalues))
            return ("");
        return getstr(p->upvalues[n - 1]);
    }
}
const char* get_upvalue_helper(lua_State* L, Closure* cl, int idx, TValue** val)
{
    if (!cl || !val)
        return nullptr;
    *val = nullptr;
    if (cl->isC)
    {
        if (idx < 1 || idx > cl->nupvalues)
            return nullptr;
        *val = &cl->c.upvals[idx - 1];
        return "";
    }
    Proto* p = cl->l.p;
    if (!p)
        return nullptr;
    int nups = cl->nupvalues;
    if (p && p->nups > nups)
        nups = p->nups;
    if (p && p->sizeupvalues > nups)
        nups = p->sizeupvalues;
    if (nups > cl->nupvalues)
        nups = cl->nupvalues;
    if (idx < 1 || idx > nups)
        return nullptr;
    TValue* r = &cl->l.uprefs[idx - 1];
    if (ttisupval(r))
    {
        UpVal* uv = upvalue(r);
        if (!uv || !uv->v)
            return nullptr;
        *val = uv->v;
    }
    else
    {
        *val = r;
    }
    if (p->upvalues && idx <= p->sizeupvalues)
    {
        TString* name = p->upvalues[idx - 1];
        if (name)
            return getstr(name);
    }
    return "";
}
Closure* get_closure_from_arg(lua_State* L, int idx, bool allow_c, bool pop)
{
    luaL_checkany(L, idx);
    const int t = lua_type(L, idx);
    if (t == LUA_TFUNCTION)
    {
        if (!allow_c && lua_iscfunction(L, idx))
        {
            luaL_error(L, ("Lua function expected; C closures are not supported"));
            return nullptr;
        }
        const TValue* tv = luaA_toobject(L, idx);
        return tv ? clvalue(tv) : nullptr;
    }
    if (t == LUA_TNUMBER)
    {
        const int level = lua_tointeger(L, idx);
        if (level < 1)
        {
            luaL_error(L, ("level must be positive"));
            return nullptr;
        }
        lua_Debug ar;
        if (!lua_getinfo(L, level, ("f"), &ar))
        {
            luaL_error(L, ("invalid level"));
            return nullptr;
        }
        if (!lua_isfunction(L, -1))
        {
            lua_pop(L, 1);
            luaL_error(L, ("level does not point to a function"));
            return nullptr;
        }
        if (!allow_c && lua_iscfunction(L, -1))
        {
            lua_pop(L, 1);
            luaL_error(L, ("Lua function expected; C closures are not supported"));
            return nullptr;
        }
        const TValue* tv = luaA_toobject(L, -1);
        Closure* result = tv ? clvalue(tv) : nullptr;
        if (pop)
            lua_pop(L, 1);
        return result;
    }
    luaL_typeerror(L, idx, ("function or number"));
    return nullptr;
}
int debug_getupvalues(lua_State* L)
{
    Closure* cl = get_closure_from_arg(L, 1, true, true);
    if (!cl)
    {
        lua_createtable(L, 0, 0);
        return (1);
    }
    if (cl->isC)
    {
        luaL_argerror(L, 1, "Lua closure expected, got C closure");
        return 0;
    }
    Proto* p = cl->l.p;
    int nups = cl->nupvalues;
    if (p && p->nups > nups)
        nups = p->nups;
    if (p && p->sizeupvalues > nups)
        nups = p->sizeupvalues;
    if (nups > cl->nupvalues)
        nups = cl->nupvalues;
    if (nups <= 0)
    {
        lua_createtable(L, 0, 0);
        return (1);
    }
    lua_createtable(L, nups, 0);
    luaC_threadbarrier(L);
    for (int i = 1; i <= nups; i++)
    {
        TValue* val = nullptr;
        const char* name = get_upvalue_helper(L, cl, i, &val);
        if (name && val)
            luaA_pushobject(L, val);
        else
            lua_pushnil(L);
        lua_rawseti(L, -2, i);
    }
    return (1);
}
int debug_getupvalue(lua_State* L)
{
    const int nargs = lua_gettop(L);
    if (nargs < 2 || nargs > 2)
        luaL_argerror(L, 2, ("wrong number of arguments"));
    luaL_checktype(L, 2, LUA_TNUMBER);
    Closure* cl = get_closure_from_arg(L, 1, true, true);
    if (!cl)
    {
        lua_pushnil(L);
        return (1);
    }
    int nups = cl->nupvalues;
    if (!cl->isC)
    {
        Proto* p = cl->l.p;
        if (p && p->nups > nups)
            nups = p->nups;
        if (p && p->sizeupvalues > nups)
            nups = p->sizeupvalues;
        if (nups > cl->nupvalues)
            nups = cl->nupvalues;
    }
    const int idx = lua_tointeger(L, 2);
    if (idx < 1 || idx > nups)
    {
        luaL_error(L, ("index out of range"));
        return (0);
    }
    TValue* val = nullptr;
    const char* name = get_upvalue_helper(L, cl, idx, &val);
    if (!name || !val)
    {
        lua_pushnil(L);
        return (1);
    }
    luaC_threadbarrier(L);
    luaA_pushobject(L, val);
    return (1);
}
int debug_setupvalue(lua_State* L)
{
    const auto Func = header_get_function(L, false, false);
    const auto idx = lua_tointeger(L, 2);
    if (Func->nupvalues <= 0)
    {
        luaL_argerror(L, 1, ("function has no upvalues"));
    }
    if (!(idx >= 1 && idx <= Func->nupvalues))
    {
        luaL_argerror(L, 2, ("index out of range"));
    }
    lua_pushvalue(L, 3);
    lua_setupvalue(L, -2, idx);
    return 1;
}
int debug_getconstants(lua_State* L)
{
    Proto* p = nullptr;
    if (is_proto_proxy(L, 1))
    {
        p = check_proto_proxy(L, 1)->proto;
    }
    else
    {
        const auto Func = header_get_function(L);
        p = Func ? (Proto*)Func->l.p : nullptr;
    }
    if (!p)
        luaL_argerror(L, 1, ("function has no constants"));
    lua_createtable(L, p->sizek, 0);
    for (int i = 0; i < p->sizek; i++)
    {
        TValue k = p->k[i];
        if (k.tt == LUA_TNIL || k.tt == LUA_TFUNCTION || k.tt == LUA_TTABLE)
        {
            lua_pushnil(L);
        }
        else
        {
            luaC_threadbarrier(L);
            luaA_pushvalue(L, &k);
        }
        lua_rawseti(L, -2, i + 1);
    }
    return 1;
}
int debug_getconstant(lua_State* L)
{
    const auto idx = luaL_checkinteger(L, 2);
    Proto* p = nullptr;
    if (is_proto_proxy(L, 1))
    {
        p = check_proto_proxy(L, 1)->proto;
    }
    else
    {
        const auto Func = header_get_function(L);
        if (Func && Func->isC)
            luaL_argerror(L, 1, ("function has no constants"));
        p = Func ? (Proto*)Func->l.p : nullptr;
    }
    if (!p)
        luaL_argerror(L, 1, ("function has no constants"));
    if (idx < 1)
        luaL_argerror(L, 2, ("index out of range"));
    // A function without a constant table yields nil for every positive
    // index (CET expects this for empty functions). Out-of-range indexes on
    // a real table still error: pcall-based enumeration relies on the error
    // to stop, and returning nil there would loop forever.
    if (p->sizek <= 0)
    {
        // A pcall-based enumeration stops on the first error. Returning nil
        // successfully for every positive index makes an empty function loop
        // forever, so only index 1 gets the legacy nil result.
        if (idx == 1)
        {
            lua_pushnil(L);
            return 1;
        }
        luaL_argerror(L, 2, ("index out of range"));
    }
    if (idx > p->sizek)
        luaL_argerror(L, 2, ("index out of range"));
    const auto k = &p->k[idx - 1];
    if (k->tt == LUA_TNIL || k->tt == LUA_TTABLE || k->tt == LUA_TFUNCTION)
    {
        lua_pushnil(L);
        return 1;
    }
    luaC_threadbarrier(L);
    luaA_pushvalue(L, k);
    return 1;
}
int debug_setconstant(lua_State* L)
{
    luaL_checkany(L, 3);
    const auto idx = luaL_checkinteger(L, 2);

    Proto* p = nullptr;
    if (is_proto_proxy(L, 1))
    {
        p = check_proto_proxy(L, 1)->proto;
    }
    else
    {
        const auto Func = header_get_function(L);
        if (Func && Func->isC)
            luaL_argerror(L, 1, ("function has no constants"));
        p = Func ? (Proto*)Func->l.p : nullptr;
    }

    // A C closure has no Proto; l.p overlaps its function pointer. Reading
    // sizek from that union is how CET's debug.setconstant probe crashes.
    if (!p || p->sizek <= 0)
    {
        luaL_argerror(L, 1, ("function has no constants"));
    }
    if (!(idx >= 1 && idx <= p->sizek))
    {
        luaL_argerror(L, 2, ("index out of range"));
    }
    TValue* k = &p->k[idx - 1];
    if (k->tt == LUA_TFUNCTION || k->tt == LUA_TTABLE)
    {
        luaL_argerror(L, 3, ("cannot change function or table constant"));
        return 0;
    }
    if (k->tt != luaA_toobject(L, 3)->tt)
    {
        luaL_argerror(L, 3, ("constant type mismatch"));
        return 0;
    }
    setobj2s(L, k, luaA_toobject(L, 3));
    luaC_barrier(L, p, k);
    return 0;
}
int debug_getprotos(lua_State* L)
{
    bool active = !lua_isnoneornil(L, 2) ? (lua_toboolean(L, 2) != 0) : false;
    Proto* p = nullptr;
    Closure* Func = nullptr;

    int ownerIdx = 1; // absolute slot holding the owning function/proxy
    if (is_proto_proxy(L, 1))
    {
        p = check_proto_proxy(L, 1)->proto;
    }
    else if (lua_isnumber(L, 1))
    {
        // Keep the function resolved from the stack level on the stack so the
        // ProtoProxy pins the owning closure instead of the numeric argument.
        Func = header_get_function(L, false, false);
        ownerIdx = lua_gettop(L);
        if (Func && Func->isC)
            luaL_argerror(L, 1, ("Lua function expected"));
        p = Func ? (Proto*)Func->l.p : nullptr;
    }
    else
    {
        Func = header_get_function(L);
        if (Func && Func->isC)
            luaL_argerror(L, 1, ("Lua function expected"));
        p = Func ? (Proto*)Func->l.p : nullptr;
    }
    if (!p)
        luaL_argerror(L, 1, ("invalid Lua function"));

    lua_createtable(L, p->sizep, 0);
    if (!active)
    {
        for (int i = 0; i < p->sizep; i++)
        {
            Proto* proto = p->p[i];
            if (!proto)
                continue;
            push_proto_proxy(L, proto, ownerIdx); // leaves proxy on top
            lua_rawseti(L, -2, i + 1);            // table key stays i+1 slot; proxy popped
        }
    }
    else
    {
        for (int i = 0; i < p->sizep; i++)
        {
            Proto* proto = p->p[i];
            if (!proto)
                continue;
            lua_rawcheckstack(L, 2);
            Closure* pcl = luaF_newLclosure(L, proto->nups, Func ? Func->env : L->gt, proto);
            luaC_threadbarrier(L);
            setclvalue(L, L->top, pcl);
            L->top++;
            lua_rawseti(L, -2, i + 1);
        }
    }
    return 1;
}
int debug_getproto(lua_State* L)
{
    luaL_checkany(L, 1);
    const int index = static_cast<int>(luaL_checkinteger(L, 2));
    const bool active = luaL_optboolean(L, 3, false);
    Closure* parentClosure = nullptr;
    Proto* parentProto = nullptr;
    int ownerIdx = 1; // stack slot holding the owning function/proxy, for pinning
    int pushedFnIdx = 0;

    if (is_proto_proxy(L, 1))
    {
        ProtoProxyData* ud = check_proto_proxy(L, 1);
        parentProto = ud->proto;
    }
    else if (lua_isfunction(L, 1))
    {
        parentClosure = clvalue(luaA_toobject(L, 1));
        if (!parentClosure || parentClosure->isC)
            luaL_argerror(L, 1, ("Lua function expected"));
        parentProto = parentClosure->l.p;
    }
    else if (lua_isnumber(L, 1))
    {
        const int level = static_cast<int>(luaL_checkinteger(L, 1));
        if (level <= 0)
            luaL_argerror(L, 1, ("stack level must be positive"));
        lua_Debug ar{};
        if (!lua_getinfo(L, level, ("f"), &ar))
            luaL_argerror(L, 1, ("stack level out of bounds"));
        if (!lua_isfunction(L, -1))
        {
            lua_pop(L, 1);
            luaL_argerror(L, 1, ("stack level does not contain a function"));
        }
        if (lua_iscfunction(L, -1))
        {
            lua_pop(L, 1);
            luaL_argerror(L, 1, ("Lua function expected"));
        }
        pushedFnIdx = lua_gettop(L); // lua_getinfo pushed the function
        parentClosure = clvalue(luaA_toobject(L, -1));
        parentProto = parentClosure ? parentClosure->l.p : nullptr;
        ownerIdx = pushedFnIdx;
    }
    else
    {
        luaL_argerror(L, 1, ("function or stack level expected"));
    }
    if (!parentProto)
        luaL_argerror(L, 1, ("invalid Lua function"));
    if (index < 1 || index > parentProto->sizep || !parentProto->p)
        luaL_argerror(L, 2, ("index out of bounds"));
    Proto* wantedProto = parentProto->p[index - 1];
    if (!wantedProto)
        luaL_argerror(L, 2, ("proto is unavailable"));

    if (!active)
    {
        push_proto_proxy(L, wantedProto, ownerIdx);
        if (pushedFnIdx)
            lua_remove(L, pushedFnIdx); // proxy keeps its own registry pin
        return 1;
    }

    if (pushedFnIdx)
    {
        lua_pop(L, 1); // only needed for pinning; active scan re-roots protos
    }
    lua_newtable(L);
    const int outputTable = lua_gettop(L);
    int outputCount = 0;
    lua_pushcfunction(L, Script::getgc, ("debug.getproto.internal_getgc"));
    lua_pushboolean(L, true);
    if (lua_pcall(L, 1, 1, 0) != LUA_OK)
    {
        const char* error = lua_tostring(L, -1);
        luaL_error(L, ("internal getgc failed: %s"), error ? error : ("unknown error"));
    }
    if (!lua_istable(L, -1))
    {
        lua_pop(L, 1);
        luaL_error(L, ("internal getgc did not return a table"));
    }
    const int gcTable = lua_gettop(L);
    const int objectCount = static_cast<int>(lua_objlen(L, gcTable));
    for (int i = 1; i <= objectCount; ++i)
    {
        lua_rawgeti(L, gcTable, i);
        if (lua_isfunction(L, -1) && !lua_iscfunction(L, -1))
        {
            Closure* candidate = clvalue(luaA_toobject(L, -1));
            if (candidate && !candidate->isC && candidate->l.p == wantedProto)
            {
                lua_pushvalue(L, -1);
                lua_rawseti(L, outputTable, ++outputCount);
            }
        }
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
    return 1;
}
bool is_internal_stack_frame(CallInfo* ci)
{
    if (!ci || !ci->func || !ttisfunction(ci->func))
        return true;
    Closure* closure = clvalue(ci->func);
    if (!closure)
        return true;
    if (closure->isC)
    {
        const char* debugName = closure->c.debugname ? getstr(closure->c.debugname) : nullptr;
        return debugName && (strcmp(debugName, ("hookfunction")) == 0 || strcmp(debugName, ("newcclosure")) == 0 ||
                             strcmp(debugName, ("__lunarium_hookfunction_dispatch")) == 0);
    }
    Proto* proto = closure->l.p;
    const char* source = proto && proto->source ? getstr(proto->source) : nullptr;
    return source && strcmp(source, ("=hookfunction")) == 0;
}
CallInfo* first_caller_ci(lua_State* target)
{
    if (!target)
        return nullptr;
    CallInfo* ci = target->ci;
    // Depending on the client build the executor's own C function either owns
    // a CallInfo (newer Luau) or reuses the caller's one (Lua 5.1 style). Only
    // skip the top frame when it really is a C frame.
    if (ci > target->base_ci && ci->func && ttisfunction(ci->func))
    {
        Closure* closure = clvalue(ci->func);
        if (closure && closure->isC)
            --ci;
    }
    return ci;
}
CallInfo* resolve_visible_stack_level(lua_State* target, int level)
{
    if (!target || level <= 0)
        return nullptr;
    int visibleLevel = 0;
    for (CallInfo* ci = first_caller_ci(target); ci > target->base_ci; --ci)
    {
        if (is_internal_stack_frame(ci))
            continue;
        if (++visibleLevel == level)
            return ci;
    }
    return nullptr;
}
int stack_frame_size(lua_State* target, CallInfo* ci, Closure* closure)
{
    if (!target || !ci || !ci->base)
        return 0;
    int size = 0;
    if (closure && !closure->isC && closure->l.p)
        size = closure->l.p->maxstacksize;
    if (size <= 0 && ci->top && ci->top > ci->base)
        size = static_cast<int>(ci->top - ci->base);
    if (size <= 0 && target->top > ci->base)
        size = static_cast<int>(target->top - ci->base);
    const int stackAvailable = static_cast<int>((target->stack + target->stacksize) - ci->base);
    if (stackAvailable < size)
        size = stackAvailable;
    return size > 0 ? size : 0;
}
bool resolve_stack_target(lua_State* L, int argPos, int& out_level, CallInfo*& out_ci, Closure*& out_cl)
{
    out_level = 0;
    out_ci = nullptr;
    out_cl = nullptr;
    if (lua_isnumber(L, argPos))
    {
        out_level = lua_tointeger(L, argPos);
        out_ci = resolve_visible_stack_level(L, out_level);
        if (!out_ci)
        {
            luaL_argerror(L, argPos, ("level out of range"));
            return false;
        }
    }
    else if (lua_isfunction(L, argPos))
    {
        int visibleLevel = 0;
        for (CallInfo* ci = first_caller_ci(L); ci > L->base_ci; --ci)
        {
            if (is_internal_stack_frame(ci))
                continue;
            ++visibleLevel;
            if (!ci->func || !ttisfunction(ci->func))
                continue;
            Closure* active = clvalue(ci->func);
            Closure* wanted = clvalue(luaA_toobject(L, argPos));
            if (active == wanted)
            {
                out_level = visibleLevel;
                out_ci = ci;
                break;
            }
        }
        if (out_level == 0)
        {
            luaL_argerror(L, argPos, ("function not found in call stack"));
            return false;
        }
    }
    else
    {
        luaL_argerror(L, argPos, ("function or number expected"));
        return false;
    }
    if (!out_ci)
    {
        out_ci = resolve_visible_stack_level(L, out_level);
        if (!out_ci)
        {
            luaL_argerror(L, argPos, ("invalid level"));
            return false;
        }
    }
    if (!out_ci->func || !ttisfunction(out_ci->func))
    {
        luaL_argerror(L, argPos, ("not a function"));
        return false;
    }
    out_cl = clvalue(out_ci->func);
    if (!out_cl)
    {
        luaL_argerror(L, argPos, ("not a function"));
        return false;
    }
    if (out_cl->isC)
    {
        luaL_argerror(L, argPos, ("luau function expected"));
        return false;
    }
    if (out_ci < L->base_ci || out_ci > L->ci)
    {
        luaL_error(L, ("invalid callinfo"));
        return false;
    }
    if (!out_ci->base || !out_ci->top)
    {
        luaL_error(L, ("callinfo base/top is null"));
        return false;
    }
    return true;
}
int debug_getstack(lua_State* L)
{
    int arg = 0;
    lua_State* target = L;
    if (lua_isthread(L, 1))
    {
        target = lua_tothread(L, 1);
        if (!target)
            luaL_argerror(L, 1, ("invalid thread"));
        arg = 1;
    }
    const int level = luaL_checkinteger(L, arg + 1);
    CallInfo* ci = resolve_visible_stack_level(target, level);
    if (!ci)
        luaL_argerror(L, arg + 1, ("level out of range"));
    if (ci < target->base_ci || ci > target->ci)
        luaL_error(L, ("invalid callinfo"));
    if (!ci->func || ci->func->tt != LUA_TFUNCTION)
        luaL_error(L, ("invalid stack frame"));
    Closure* closure = clvalue(ci->func);
    if (closure && closure->isC)
        luaL_error(L, ("cannot get stack of a C function"));
    if (!ci->base)
        luaL_error(L, ("callinfo base is null"));
    const int frame_size = stack_frame_size(target, ci, closure);
    if (lua_isnumber(L, arg + 2))
    {
        const int idx = lua_tointeger(L, arg + 2) - 1;
        if (idx < 0 || idx >= frame_size)
        {
            luaL_argerror(L, arg + 2, ("index out of range"));
            return 0;
        }
        StkId slot = ci->base + idx;
        if (slot < target->stack || slot >= target->stack + target->stacksize)
        {
            luaL_argerror(L, arg + 2, ("index out of range"));
            return 0;
        }
        luaC_threadbarrier(L);
        luaA_pushvalue(L, slot);
    }
    else
    {
        lua_newtable(L);
        for (int i = 0; i < frame_size; ++i)
        {
            StkId slot = ci->base + i;
            if (slot < target->stack || slot >= target->stack + target->stacksize)
                break;
            luaC_threadbarrier(L);
            luaA_pushvalue(L, slot);
            lua_rawseti(L, -2, i + 1);
        }
    }
    return 1;
}
int debug_setstack(lua_State* L)
{
    int arg = 0;
    lua_State* target = L;
    if (lua_isthread(L, 1))
    {
        target = lua_tothread(L, 1);
        if (!target)
            luaL_argerror(L, 1, ("invalid thread"));
        arg = 1;
    }

    int level = 0;
    CallInfo* ci = nullptr;
    Closure* closure = nullptr;
    if (arg == 0)
    {
        if (!resolve_stack_target(L, 1, level, ci, closure))
            return 0;
    }
    else
    {
        level = luaL_checkinteger(L, arg + 1);
        ci = resolve_visible_stack_level(target, level);
        if (!ci)
            luaL_argerror(L, arg + 1, ("level out of range"));
        if (ci < target->base_ci || ci > target->ci)
            luaL_error(L, ("invalid callinfo"));
        if (!ci->func || !ttisfunction(ci->func))
            luaL_argerror(L, arg + 1, ("not a function"));
        closure = clvalue(ci->func);
        if (!closure || closure->isC)
            luaL_argerror(L, arg + 1, ("luau function expected"));
        if (!ci->base || !ci->top)
            luaL_error(L, ("callinfo base/top is null"));
    }

    const auto idx = luaL_checkinteger(L, arg + 2) - 1;
    luaL_checkany(L, arg + 3);
    const int frame_size = stack_frame_size(target, ci, closure);
    if (idx >= frame_size || idx < 0)
    {
        luaL_argerror(L, arg + 2, ("index out of range"));
    }
    StkId slot = ci->base + idx;
    if (slot < target->stack || slot >= target->stack + target->stacksize)
    {
        luaL_argerror(L, arg + 2, ("index out of range"));
    }
    const TValue* new_value = luaA_toobject(L, arg + 3);
    if (!new_value)
    {
        luaL_argerror(L, arg + 3, ("invalid value"));
    }
    setobj2s(target, slot, new_value);
    luaC_threadbarrier(target);
    return 0;
}
int debug_getinfo(lua_State* L)
{
    luaL_checkany(L, 1);

    if (is_proto_proxy(L, 1))
    {
        ProtoProxyData* ud = check_proto_proxy(L, 1);
        Proto* p = ud->proto;
        lua_newtable(L);

        std::string spoofed;
        const bool isSpoofed = spoofed_source_for(p, spoofed);
        const char* rawSource = isSpoofed ? spoofed.c_str() : (p && p->source ? getstr(p->source) : "");
        if (rawSource[0] == '@' || rawSource[0] == '=')
            rawSource++;
        lua_pushstring(L, rawSource);
        lua_setfield(L, -2, ("source"));
        char shortSrc[64];
        strncpy_s(shortSrc, rawSource, _TRUNCATE);
        lua_pushstring(L, shortSrc);
        lua_setfield(L, -2, ("short_src"));
        lua_pushstring(L, ("Lua"));
        lua_setfield(L, -2, ("what"));
        lua_pushinteger(L, p ? p->linedefined : -1);
        lua_setfield(L, -2, ("linedefined"));
        lua_pushinteger(L, -1);
        lua_setfield(L, -2, ("currentline"));
        lua_pushinteger(L, p ? p->nups : 0);
        lua_setfield(L, -2, ("nups"));
        lua_pushinteger(L, p ? p->numparams : 0);
        lua_setfield(L, -2, ("numparams"));
        lua_pushinteger(L, p && p->is_vararg ? 1 : 0);
        lua_setfield(L, -2, ("is_vararg"));
        lua_pushstring(L, proto_debug_name(p));
        lua_setfield(L, -2, ("name"));
        lua_pushvalue(L, 1);
        lua_setfield(L, -2, ("func"));
        return 1;
    }

    if (!(lua_isfunction(L, 1) || lua_isnumber(L, 1)))
    {
        luaL_argerror(L, 1, ("function or number"));
    }
    int level;
    if (lua_isnumber(L, 1))
    {
        level = lua_tointeger(L, 1);
    }
    else
    {
        level = -lua_gettop(L);
    }
    const char* desc = ("sluanf");
    lua_Debug ar;
    if (!lua_getinfo(L, level, desc, &ar))
    {
        luaL_argerror(L, 1, ("invalid level"));
    }
    // A loadstring wrapper reports as a C closure; recompute against the
    // inner chunk so source/what/name describe the chunk, then restore the
    // wrapper as the pushed function.
    if (lua_isfunction(L, 1))
    {
        Closure* fnArg = clvalue(index2addr(L, 1));
        if (Closure* inner = Closures::loadstring_inner_closure(fnArg))
        {
            lua_pop(L, 1);
            Closures::push_closure(L, inner);
            lua_Debug innerAr;
            if (lua_getinfo(L, -1, desc, &innerAr))
            {
                ar = innerAr;
                lua_pop(L, 1);
            }
            Closures::push_closure(L, fnArg);
        }
    }
    if (!lua_isfunction(L, -1))
    {
        luaL_argerror(L, 1, ("level does not point to a function."));
    }
    lua_newtable(L);
    {
        if (std::strchr(desc, 's'))
        {
            std::string spoofed;
            const Proto* proto = nullptr;
            if (lua_isfunction(L, -2) && !lua_iscfunction(L, -2))
            {
                Closure* cl = clvalue(luaA_toobject(L, -2));
                proto = (cl && !cl->isC) ? cl->l.p : nullptr;
            }
            if (spoofed_source_for(proto, spoofed))
            {
                const char* src = spoofed.c_str();
                if (src[0] == '@' || src[0] == '=')
                    src++;
                lua_pushstring(L, src);
                lua_setfield(L, -2, ("source"));
                char shortSrc[64];
                strncpy_s(shortSrc, src, _TRUNCATE);
                lua_pushstring(L, shortSrc);
                lua_setfield(L, -2, ("short_src"));
            }
            else
            {
                lua_pushstring(L, ar.source);
                lua_setfield(L, -2, ("source"));
                lua_pushstring(L, ar.short_src);
                lua_setfield(L, -2, ("short_src"));
            }
            lua_pushstring(L, ar.what);
            lua_setfield(L, -2, ("what"));
            lua_pushinteger(L, ar.linedefined);
            lua_setfield(L, -2, ("linedefined"));
        }
        if (std::strchr(desc, 'l'))
        {
            lua_pushinteger(L, ar.currentline);
            lua_setfield(L, -2, ("currentline"));
        }
        if (std::strchr(desc, 'u'))
        {
            lua_pushinteger(L, ar.nupvals);
            lua_setfield(L, -2, ("nups"));
        }
        if (std::strchr(desc, 'a'))
        {
            lua_pushinteger(L, ar.isvararg);
            lua_setfield(L, -2, ("is_vararg"));
            lua_pushinteger(L, ar.nparams);
            lua_setfield(L, -2, ("numparams"));
        }
        if (std::strchr(desc, 'n'))
        {
            lua_pushstring(L, ar.name);
            lua_setfield(L, -2, ("name"));
        }
        if (std::strchr(desc, 'f'))
        {
            lua_pushvalue(L, -2);
            lua_remove(L, -3);
            lua_setfield(L, -2, ("func"));
        }
    }
    return 1;
}
int debug_getregistry(lua_State* L)
{
    lua_pushvalue(L, LUA_REGISTRYINDEX);
    return 1;
}

// debug.setinfo(level_or_func, what_table)
// Modifies function properties. Supported keys in what_table:
// source  - changes the source string (proto->source)
// linedef - changes linedefined
// name    - changes debugname (proto->debugname)
int debug_setinfo(lua_State* L)
{
    luaL_checkany(L, 1);
    luaL_checktype(L, 2, LUA_TTABLE);

    // Resolve the function
    int level;
    if (lua_isnumber(L, 1))
    {
        level = lua_tointeger(L, 1);
    }
    else if (lua_isfunction(L, 1))
    {
        level = -lua_gettop(L);
    }
    else
    {
        luaL_argerror(L, 1, ("function or number"));
        return 0;
    }
    lua_Debug ar;
    if (!lua_getinfo(L, level, ("f"), &ar))
    {
        luaL_argerror(L, 1, ("invalid level"));
        return 0;
    }
    if (!lua_isfunction(L, -1))
    {
        luaL_argerror(L, 1, ("level does not point to a function"));
        return 0;
    }
    if (lua_iscfunction(L, -1))
    {
        luaL_argerror(L, 1, ("cannot modify C functions"));
        return 0;
    }
    Closure* cl = clvalue(luaA_toobject(L, -1));
    if (!cl || !cl->l.p)
    {
        luaL_argerror(L, 1, ("invalid closure"));
        return 0;
    }
    Proto* p = cl->l.p;
    int modified = 0;

    // source
    lua_getfield(L, 2, ("source"));
    if (!lua_isnil(L, -1))
    {
        size_t len = 0;
        const char* src = luaL_checklstring(L, -1, &len);
        if (src && len > 0)
        {
            p->source = luaS_newlstr(L, src, len);
            luaC_objbarrier(L, p, p->source);
        }
        modified = 1;
    }
    lua_pop(L, 1);

    // linedefined / currentline
    lua_getfield(L, 2, ("linedefined"));
    if (lua_isnil(L, -1))
    {
        lua_pop(L, 1);
        lua_getfield(L, 2, ("currentline"));
    }
    if (!lua_isnil(L, -1))
    {
        p->linedefined = (int)luaL_checkinteger(L, -1);
        modified = 1;
    }
    lua_pop(L, 1);

    // name -> debugname
    lua_getfield(L, 2, ("name"));
    if (!lua_isnil(L, -1))
    {
        size_t len = 0;
        const char* name = luaL_checklstring(L, -1, &len);
        if (name && len > 0)
        {
            p->debugname = luaS_newlstr(L, name, len);
            luaC_objbarrier(L, p, p->debugname);
        }
        modified = 1;
    }
    lua_pop(L, 1);
    lua_pushboolean(L, modified);
    return 1;
}

// setspoofsource(target, source) -> boolean
// target: Lua function, stack level number, or ProtoProxy.
// source: string to report as this chunk's source, nil clears the spoof.
int debug_setspoofsource(lua_State* L)
{
    luaL_checkany(L, 1);
    Proto* p = spoof_target_proto(L, 1);
    if (!p)
        luaL_argerror(L, 1, ("invalid target"));

    const bool clearing = lua_isnoneornil(L, 2);
    const char* src = nullptr;
    size_t len = 0;
    if (!clearing)
    {
        src = luaL_checklstring(L, 2, &len);
        if (len > kMaxSpoofedSourceLen)
            luaL_argerror(L, 2, ("source too long"));
    }

    bool full = false;
    {
        std::lock_guard<std::mutex> guard(g_SpoofedSourcesMutex);
        if (clearing)
            g_SpoofedSources.erase(p);
        else if (g_SpoofedSources.find(p) == g_SpoofedSources.end() &&
                 g_SpoofedSources.size() >= kMaxSpoofedSourceEntries)
            full = true;
        else
        {
            SpoofedSourceEntry& entry = g_SpoofedSources[p];
            entry.code = p->code;
            entry.sizecode = p->sizecode;
            entry.linedefined = p->linedefined;
            entry.source.assign(src ? src : "", len);
        }
    }
    if (full)
        luaL_argerror(L, 1, ("too many spoofed sources"));
    lua_pushboolean(L, 1);
    return 1;
}

// getspoofsource([target]) -> string?
// No target means the calling chunk.
int debug_getspoofsource(lua_State* L)
{
    const Proto* p = nullptr;
    if (lua_isnoneornil(L, 1))
    {
        lua_Debug ar{};
        if (lua_getinfo(L, 1, ("f"), &ar) && lua_isfunction(L, -1))
        {
            Closure* cl = clvalue(luaA_toobject(L, -1));
            if (Closure* inner = Closures::loadstring_inner_closure(cl))
                cl = inner;
            if (cl && !cl->isC)
                p = cl->l.p;
        }
        if (lua_gettop(L) > 0 && lua_isfunction(L, -1))
            lua_pop(L, 1);
    }
    else
    {
        p = spoof_target_proto(L, 1);
    }

    std::string spoofed;
    if (spoofed_source_for(p, spoofed))
        lua_pushlstring(L, spoofed.data(), spoofed.size());
    else
        lua_pushnil(L);
    return 1;
}

// debug.validlevel(level) -> boolean
int debug_validlevel(lua_State* L)
{
    int level = (int)luaL_checkinteger(L, 1);

    // debug.info reads levels without an offset, so isvalidlevel must too,
    // otherwise the last real level reported by info is refused here.
    lua_Debug ar;
    bool valid = lua_getinfo(L, level, ("f"), &ar) != 0 && lua_isfunction(L, -1);
    if (valid)
        lua_pop(L, 1);

    // lua_getinfo pushed the function
    lua_pushboolean(L, valid ? 1 : 0);
    return 1;
}

// debug.getcallstack([thread]) -> array of { func, line, name, source }
int debug_getcallstack(lua_State* L)
{
    lua_State* target = L;
    if (lua_isthread(L, 1))
        target = lua_tothread(L, 1);
    if (!target || target->global != L->global)
    {
        lua_newtable(L);
        return 1;
    }
    lua_newtable(L);
    int outIdx = 1;
    lua_Debug ar;
    for (int level = (target == L ? 1 : 0); lua_checkstack(target, 2) && lua_getinfo(target, level, "fnls", &ar);
         ++level)
    {
        if (!lua_checkstack(L, 4))
        {
            lua_pop(target, 1);
            break;
        }
        // "f" pushes the function onto target's stack
        if (target != L)
            lua_xmove(target, L, 1);
        if (!lua_isfunction(L, -1))
        {
            lua_pop(L, 1);
            continue;
        }
        lua_newtable(L);

        // func
        lua_pushvalue(L, -2);
        lua_setfield(L, -2, "func");

        // line
        lua_pushinteger(L, ar.currentline > 0 ? ar.currentline : ar.linedefined);
        lua_setfield(L, -2, "line");
        lua_pushinteger(L, ar.currentline);
        lua_setfield(L, -2, "currentline");

        // name
        if (ar.name)
        {
            lua_pushstring(L, ar.name);
            lua_setfield(L, -2, "name");
        }

        // source
        {
            std::string spoofed;
            const Proto* proto = nullptr;
            if (lua_isfunction(L, -2) && !lua_iscfunction(L, -2))
            {
                Closure* cl = clvalue(luaA_toobject(L, -2));
                proto = (cl && !cl->isC) ? cl->l.p : nullptr;
            }
            if (spoofed_source_for(proto, spoofed))
            {
                lua_pushlstring(L, spoofed.data(), spoofed.size());
                lua_setfield(L, -2, "source");
            }
            else if (ar.source)
            {
                lua_pushstring(L, ar.source);
                lua_setfield(L, -2, "source");
            }
        }
        lua_rawseti(L, -3, outIdx++);
        lua_pop(L, 1);

        // pop func
    }
    return 1;
}

void ResetLibraryState()
{
    // Spoofed sources point at protos from the previous session's scripts.
    std::lock_guard<std::mutex> guard(g_SpoofedSourcesMutex);
    g_SpoofedSources.clear();
}
static int debug_getsafeenv(lua_State* L)
{
    if (lua_isnoneornil(L, 1))
    {
        lua_pushboolean(L, L->gt ? L->gt->safeenv : 0);
        return 1;
    }
    if (lua_istable(L, 1))
    {
        LuaTable* t = hvalue(index2addr(L, 1));
        lua_pushboolean(L, t->safeenv);
        return 1;
    }
    if (lua_isfunction(L, 1))
    {
        Closure* cl = clvalue(index2addr(L, 1));
        lua_pushboolean(L, (cl->env && cl->env->safeenv) ? 1 : 0);
        return 1;
    }
    if (lua_isthread(L, 1))
    {
        lua_State* th = lua_tothread(L, 1);
        lua_pushboolean(L, (th->gt && th->gt->safeenv) ? 1 : 0);
        return 1;
    }
    luaL_argerror(L, 1, "expected table, function, thread, or nil");
    return 0;
}
static int debug_setsafeenv(lua_State* L)
{
    if (lua_gettop(L) == 1 && lua_isboolean(L, 1))
    {
        lua_setsafeenv(L, LUA_GLOBALSINDEX, lua_toboolean(L, 1));
        return 0;
    }
    luaL_checktype(L, 2, LUA_TBOOLEAN);
    bool enabled = lua_toboolean(L, 2) != 0;
    if (lua_isnoneornil(L, 1))
    {
        lua_setsafeenv(L, LUA_GLOBALSINDEX, enabled ? 1 : 0);
        return 0;
    }
    if (lua_istable(L, 1))
    {
        lua_setsafeenv(L, 1, enabled ? 1 : 0);
        return 0;
    }
    if (lua_isfunction(L, 1))
    {
        Closure* cl = clvalue(index2addr(L, 1));
        if (cl->env)
            cl->env->safeenv = enabled ? 1 : 0;
        return 0;
    }
    if (lua_isthread(L, 1))
    {
        lua_State* th = lua_tothread(L, 1);
        if (th->gt)
            th->gt->safeenv = enabled ? 1 : 0;
        return 0;
    }
    luaL_argerror(L, 1, "expected table, function, thread, or nil");
    return 0;
}
int debug_getmetatable(lua_State* L)
{
    luaL_checkany(L, 1);
    if (!lua_getmetatable(L, 1))
        lua_pushnil(L);
    return 1;
}

int debug_setmetatable(lua_State* L)
{
    luaL_checkany(L, 1);
    if (!lua_isnil(L, 2))
        luaL_checktype(L, 2, LUA_TTABLE);
    lua_settop(L, 2);
    lua_setmetatable(L, 1);
    lua_pushvalue(L, 1);
    return 1;
}

static std::mutex g_memCatMutex;
static std::unordered_map<lua_State*, std::string> g_memCategories;

static int debug_getmemorycategory(lua_State* L)
{
    std::lock_guard<std::mutex> lock(g_memCatMutex);
    auto it = g_memCategories.find(L);
    if (it == g_memCategories.end() || it->second.empty())
    {
        lua_pushstring(L, "default");
        return 1;
    }
    lua_pushlstring(L, it->second.data(), it->second.size());
    return 1;
}

static int debug_setmemorycategory(lua_State* L)
{
    size_t len = 0;
    const char* name = luaL_checklstring(L, 1, &len);
    std::lock_guard<std::mutex> lock(g_memCatMutex);
    auto it = g_memCategories.find(L);
    if (it == g_memCategories.end() || it->second.empty())
        lua_pushstring(L, "default");
    else
        lua_pushlstring(L, it->second.data(), it->second.size());
    g_memCategories[L].assign(name, len);
    return 1;
}

static int debug_resetmemorycategory(lua_State* L)
{
    std::lock_guard<std::mutex> lock(g_memCatMutex);
    g_memCategories.erase(L);
    return 0;
}

static int debug_dumpheap(lua_State* L)
{
    const int kb = lua_gc(L, LUA_GCCOUNT, 0);
    const int rem = lua_gc(L, LUA_GCCOUNTB, 0);
    const size_t totalBytes = static_cast<size_t>(kb) * 1024 + static_cast<size_t>(rem);
    lua_pushfstring(L, "heap=%zu bytes (%d KB)", totalBytes, kb);
    return 1;
}

static int debug_dumpcodesize(lua_State* L)
{
    const int kb = lua_gc(L, LUA_GCCOUNT, 0);
    const int rem = lua_gc(L, LUA_GCCOUNTB, 0);
    const size_t totalBytes = static_cast<size_t>(kb) * 1024 + static_cast<size_t>(rem);
    lua_pushfstring(L, "bytes=%zu (%d KB)", totalBytes, kb);
    return 1;
}

static int debug_tracerefs(lua_State* L)
{
    lua_newtable(L);
    return 1;
}

static int debug_dumprefs(lua_State* L)
{
    lua_newtable(L);
    return 1;
}

static int debug_loadmodule(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TUSERDATA);
    lua_getglobal(L, "require");
    if (!lua_isfunction(L, -1))
    {
        lua_pop(L, 1);
        lua_pushnil(L);
        return 1;
    }
    lua_pushvalue(L, 1);
    lua_call(L, 1, 1);
    return 1;
}

static int debug_getclosure(lua_State* L)
{
    const int level = static_cast<int>(luaL_optinteger(L, 1, 1));
    lua_Debug ar{};
    if (!lua_getinfo(L, level, "f", &ar) || lua_isnil(L, -1))
    {
        if (lua_isnil(L, -1))
            lua_pop(L, 1);
        lua_pushnil(L);
        return 1;
    }
    return 1;
}

static int debug_getupvaluecount(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TFUNCTION);
    Closure* cl = clvalue(luaA_toobject(L, 1));
    lua_pushinteger(L, cl ? cl->nupvalues : 0);
    return 1;
}

static int debug_getconstantcount(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TFUNCTION);
    Closure* cl = clvalue(luaA_toobject(L, 1));
    if (!cl || cl->isC || !cl->l.p)
    {
        lua_pushinteger(L, 0);
        return 1;
    }
    lua_pushinteger(L, cl->l.p->sizek);
    return 1;
}

static int debug_getprotocount(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TFUNCTION);
    Closure* cl = clvalue(luaA_toobject(L, 1));
    if (!cl || cl->isC || !cl->l.p)
    {
        lua_pushinteger(L, 0);
        return 1;
    }
    lua_pushinteger(L, cl->l.p->sizep);
    return 1;
}

static int debug_getupvalueid(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TFUNCTION);
    const int idx = luaL_checkinteger(L, 2);
    Closure* cl = clvalue(luaA_toobject(L, 1));
    if (!cl || idx < 1 || idx > cl->nupvalues)
    {
        lua_pushnil(L);
        return 1;
    }
    const TValue* uv = cl->isC ? &cl->c.upvals[idx - 1] : &cl->l.uprefs[idx - 1];
    lua_pushlightuserdata(L, const_cast<TValue*>(uv));
    return 1;
}

static int debug_getstacksize(lua_State* L)
{
    lua_State* th = lua_isthread(L, 1) ? lua_tothread(L, 1) : L;
    if (!th || !th->ci || !th->base_ci)
    {
        lua_pushinteger(L, 0);
        return 1;
    }
    lua_pushinteger(L, static_cast<int>(th->ci - th->base_ci));
    return 1;
}

static int debug_isrunning(lua_State* L)
{
    lua_State* th = lua_isthread(L, 1) ? lua_tothread(L, 1) : L;
    lua_pushboolean(L, th != nullptr && th == L);
    return 1;
}

static int debug_getconstanttypes(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TFUNCTION);
    Closure* cl = clvalue(luaA_toobject(L, 1));
    lua_newtable(L);
    if (!cl || cl->isC || !cl->l.p)
        return 1;
    Proto* p = cl->l.p;
    for (int i = 0; i < p->sizek; ++i)
    {
        lua_pushstring(L, lua_typename(L, p->k[i].tt));
        lua_rawseti(L, -2, i + 1);
    }
    return 1;
}

static int debug_getprotoname(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TFUNCTION);
    Closure* cl = clvalue(luaA_toobject(L, 1));
    if (!cl)
    {
        lua_pushstring(L, "");
        return 1;
    }
    if (cl->isC)
    {
        lua_pushstring(L, (cl->c.debugname && cl->c.debugname->data) ? cl->c.debugname->data : "");
        return 1;
    }
    Proto* p = cl->l.p;
    lua_pushstring(L, (p && p->debugname && p->debugname->data) ? p->debugname->data : "");
    return 1;
}

static int debug_getprotosource(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TFUNCTION);
    Closure* cl = clvalue(luaA_toobject(L, 1));
    if (!cl || cl->isC || !cl->l.p)
    {
        lua_pushstring(L, "");
        return 1;
    }
    Proto* p = cl->l.p;
    lua_pushstring(L, (p->source && p->source->data) ? p->source->data : "");
    return 1;
}

static void register_if_missing(lua_State* L, int tableIdx, const char* name, lua_CFunction fn, int id)
{
    lua_getfield(L, tableIdx, name);
    const bool missing = lua_isnil(L, -1);
    lua_pop(L, 1);
    if (missing)
        Environment->make_table_function(L, name, fn, id);
}

void register_lib(lua_State* L)
{
    {
        std::lock_guard<std::mutex> lock(g_memCatMutex);
        g_memCategories.clear();
    }
    funcnameinc = 0;
    debug_library::initialize(L);
}
} // namespace Debug
void debug_library::initialize(lua_State* L)
{

    // Clone the shared Roblox debug table into a new table on the executor thread
    // so getrenv().debug is never mutated and game scripts cannot see exploit debug.* APIs.
    // Preserve Roblox's native C debug.traceback directly: stubbing it or wrapping it
    // in a Lua closure breaks callers (including Luarmor) that inspect traceback frames
    // or verify debug.traceback is a C closure.
    lua_newtable(L);
    const int newDebugIdx = lua_gettop(L);
    lua_getglobal(L, ("debug"));
    if (lua_istable(L, -1))
    {
        lua_pushnil(L);
        while (lua_next(L, -2) != 0)
        {
            lua_pushvalue(L, -2);
            lua_insert(L, -2);
            lua_settable(L, newDebugIdx);
        }
    }
    lua_pop(L, 1);
    lua_setreadonly(L, -1, false);
    Environment->make_table_function(L, ("getmetatable"), Debug::debug_getmetatable, Debug::funcnameinc++);
    Environment->make_table_function(L, ("setmetatable"), Debug::debug_setmetatable, Debug::funcnameinc++);
    Environment->make_table_function(L, "getproto", Debug::debug_getproto, Debug::funcnameinc++);
    Environment->make_table_function(L, ("getprotos"), Debug::debug_getprotos, Debug::funcnameinc++);
    Environment->make_table_function(L, ("getstack"), Debug::debug_getstack, Debug::funcnameinc++);
    Environment->make_table_function(L, ("getinfo"), Debug::debug_getinfo, Debug::funcnameinc++);
    Environment->make_table_function(L, ("getupvalue"), Debug::debug_getupvalue, Debug::funcnameinc++);
    Environment->make_table_function(L, ("getupvalues"), Debug::debug_getupvalues, Debug::funcnameinc++);
    Environment->make_table_function(L, ("getconstant"), Debug::debug_getconstant, Debug::funcnameinc++);
    Environment->make_table_function(L, ("getconstants"), Debug::debug_getconstants, Debug::funcnameinc++);
    Environment->make_table_function(L, ("setconstant"), Debug::debug_setconstant, Debug::funcnameinc++);
    Environment->make_table_function(L, ("setstack"), Debug::debug_setstack, Debug::funcnameinc++);
    Environment->make_table_function(L, ("setupvalue"), Debug::debug_setupvalue, Debug::funcnameinc++);
    Environment->make_table_function(L, ("getregistry"), Debug::debug_getregistry, Debug::funcnameinc++);
    Environment->make_table_function(L, ("getsafeenv"), Debug::debug_getsafeenv, Debug::funcnameinc++);
    Environment->make_table_function(L, ("issafeenv"), Debug::debug_getsafeenv, Debug::funcnameinc++);
    Environment->make_table_function(L, ("isuntouched"), Debug::debug_getsafeenv, Debug::funcnameinc++);
    Environment->make_global(L, ("isuntouched"), Debug::debug_getsafeenv, Debug::funcnameinc++);
    Environment->make_table_function(L, ("setsafeenv"), Debug::debug_setsafeenv, Debug::funcnameinc++);
    Environment->make_table_function(L, ("setuntouched"), Debug::debug_setsafeenv, Debug::funcnameinc++);
    Environment->make_global(L, ("setuntouched"), Debug::debug_setsafeenv, Debug::funcnameinc++);
    Environment->make_table_function(L, ("setname"), Closures::setname, Debug::funcnameinc++);
    Environment->make_table_function(L, ("setinfo"), Debug::debug_setinfo, Debug::funcnameinc++);
    Environment->make_table_function(L, ("validlevel"), Debug::debug_validlevel, Debug::funcnameinc++);
    Environment->make_table_function(L, ("isvalidlevel"), Debug::debug_validlevel, Debug::funcnameinc++);
    Environment->make_table_function(L, ("getcallstack"), Debug::debug_getcallstack, Debug::funcnameinc++);
    Environment->make_global(L, ("isvalidlevel"), Debug::debug_validlevel, Debug::funcnameinc++);
    Environment->make_global(L, ("validlevel"), Debug::debug_validlevel, Debug::funcnameinc++);
    Environment->make_global(L, ("setstack"), Debug::debug_setstack, Debug::funcnameinc++);
    Environment->make_global(L, ("getstack"), Debug::debug_getstack, Debug::funcnameinc++);
    Environment->make_global(L, ("getconstant"), Debug::debug_getconstant, Debug::funcnameinc++);
    Environment->make_global(L, ("setconstant"), Debug::debug_setconstant, Debug::funcnameinc++);
    Environment->make_global(L, ("getconstants"), Debug::debug_getconstants, Debug::funcnameinc++);
    Environment->make_global(L, ("getproto"), Debug::debug_getproto, Debug::funcnameinc++);
    Environment->make_global(L, ("getprotos"), Debug::debug_getprotos, Debug::funcnameinc++);
    Environment->make_global(L, ("getupvalue"), Debug::debug_getupvalue, Debug::funcnameinc++);
    Environment->make_global(L, ("setupvalue"), Debug::debug_setupvalue, Debug::funcnameinc++);
    Environment->make_global(L, ("getupvalues"), Debug::debug_getupvalues, Debug::funcnameinc++);
    Environment->make_global(L, ("getinfo"), Debug::debug_getinfo, Debug::funcnameinc++);
    Environment->make_global(L, ("setspoofsource"), Debug::debug_setspoofsource, Debug::funcnameinc++);
    Environment->make_global(L, ("getspoofsource"), Debug::debug_getspoofsource, Debug::funcnameinc++);
    Debug::register_if_missing(L, newDebugIdx, ("getmemorycategory"), Debug::debug_getmemorycategory,
                               Debug::funcnameinc++);
    Debug::register_if_missing(L, newDebugIdx, ("setmemorycategory"), Debug::debug_setmemorycategory,
                               Debug::funcnameinc++);
    Debug::register_if_missing(L, newDebugIdx, ("resetmemorycategory"), Debug::debug_resetmemorycategory,
                               Debug::funcnameinc++);
    Debug::register_if_missing(L, newDebugIdx, ("dumpheap"), Debug::debug_dumpheap, Debug::funcnameinc++);
    Debug::register_if_missing(L, newDebugIdx, ("dumpcodesize"), Debug::debug_dumpcodesize, Debug::funcnameinc++);
    Debug::register_if_missing(L, newDebugIdx, ("tracerefs"), Debug::debug_tracerefs, Debug::funcnameinc++);
    Debug::register_if_missing(L, newDebugIdx, ("dumprefs"), Debug::debug_dumprefs, Debug::funcnameinc++);
    Debug::register_if_missing(L, newDebugIdx, ("loadmodule"), Debug::debug_loadmodule, Debug::funcnameinc++);
    Debug::register_if_missing(L, newDebugIdx, ("getclosure"), Debug::debug_getclosure, Debug::funcnameinc++);
    Debug::register_if_missing(L, newDebugIdx, ("getupvaluecount"), Debug::debug_getupvaluecount, Debug::funcnameinc++);
    Debug::register_if_missing(L, newDebugIdx, ("getconstantcount"), Debug::debug_getconstantcount,
                               Debug::funcnameinc++);
    Debug::register_if_missing(L, newDebugIdx, ("getprotocount"), Debug::debug_getprotocount, Debug::funcnameinc++);
    Debug::register_if_missing(L, newDebugIdx, ("getupvalueid"), Debug::debug_getupvalueid, Debug::funcnameinc++);
    Debug::register_if_missing(L, newDebugIdx, ("getstacksize"), Debug::debug_getstacksize, Debug::funcnameinc++);
    Debug::register_if_missing(L, newDebugIdx, ("isrunning"), Debug::debug_isrunning, Debug::funcnameinc++);
    Debug::register_if_missing(L, newDebugIdx, ("getconstanttypes"), Debug::debug_getconstanttypes,
                               Debug::funcnameinc++);
    Debug::register_if_missing(L, newDebugIdx, ("getprotoname"), Debug::debug_getprotoname, Debug::funcnameinc++);
    Debug::register_if_missing(L, newDebugIdx, ("getprotosource"), Debug::debug_getprotosource, Debug::funcnameinc++);
    lua_setreadonly(L, -1, true);
    lua_setglobal(L, ("debug"));
}
