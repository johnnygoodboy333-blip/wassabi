#include "client/env/libs/script/script.hpp"

#include "client/env/env.hpp"
#include "client/env/libs/oth/oth.hpp"
#include "client/env/libs/script/disasm.hpp"
#include "client/env/libs/script/helpers/core_anchors.hpp"
#include "core/diagnostics/log.hpp"

#include <Luau/Bytecode.h>
#include <Luau/Compiler.h>
#include <cpr/cpr.h>
#include <lgc.h>
#include <lobject.h>
#include <lstate.h>
#include <ltable.h>
#include <luacode.h>
#include <lualib.h>
#include <urlmon.h>
#include <winhttp.h>
#include <wininet.h>
#include <zstd/xxhash.h>
#include <zstd/zstd.h>
#pragma comment(lib, "zstd_static.lib")
#pragma comment(lib, "wininet.lib")
#pragma comment(lib, "urlmon.lib")
#pragma comment(lib, "winhttp.lib")

#include "client/env/libs/closures/closures.hpp"
#include "client/env/libs/crypt/crypt.hpp"
#include "client/env/yielding/yielding.hpp"
#include "core/globals.hpp"
#include "core/roblox/offsets/update.hpp"
#include "core/scheduler/scheduler.hpp"
#include "utils/utils.hpp"

#include <lmem.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <unordered_set>
#include <vector>

namespace
{
struct ScopedPerfTimer
{
    const char* label;
    std::chrono::steady_clock::time_point start;
    explicit ScopedPerfTimer(const char* name) : label(name), start(std::chrono::steady_clock::now()) {}
    ~ScopedPerfTimer()
    {
        const auto ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
        if (ms >= 80)
            LOGF("Perf", "%s took %lldms", label, static_cast<long long>(ms));
    }
};
} // namespace

static LuaTable* RenvCache = nullptr;
static lua_State* RenvCacheState = nullptr;

typedef void(__fastcall* PushInstanceWeakPtrT)(lua_State* L, std::weak_ptr<uintptr_t>);

namespace HelperFuncs
{
__forceinline bool CheckMemory(uintptr_t address)
{
    if (address < 0x10000 || address > 0x7FFFFFFFFFFF)
    {
        return false;
    }

    MEMORY_BASIC_INFORMATION mbi;
    if (VirtualQuery(reinterpret_cast<void*>(address), &mbi, sizeof(mbi)) == 0)
    {
        return false;
    }

    if (mbi.Protect & PAGE_NOACCESS || mbi.State != MEM_COMMIT)
    {
        return false;
    }

    return true;
}
} // namespace HelperFuncs

namespace Script
{
std::map<void*, std::string> ScriptHashes;
std::vector<ScriptableCacheEntry> s_ScriptableCache;
std::unordered_map<std::string, bool> s_DefaultPropStates;

void add_defualtprop_state(const char* prop_name, bool was_scriptable)
{
    std::string key(prop_name);
    if (s_DefaultPropStates.find(key) == s_DefaultPropStates.end())
    {
        s_DefaultPropStates[key] = was_scriptable;
    }
}

bool find_upd_scriptablecache(uintptr_t instance, const char* prop_name, bool new_state)
{
    for (auto& entry : s_ScriptableCache)
    {
        if (entry.instance == instance && entry.property_name == prop_name)
        {
            entry.is_scriptable = new_state;
            return true;
        }
    }
    return false;
}

int get_cachedscriptable_prop(uintptr_t instance, const char* prop_name)
{
    for (const auto& entry : s_ScriptableCache)
    {
        if (entry.instance == instance && entry.property_name == prop_name)
        {
            return entry.is_scriptable ? 1 : 0;
        }
    }
    return -1;
}

int getcacheddefscriptableprop(const char* prop_name)
{
    auto it = s_DefaultPropStates.find(prop_name);
    if (it != s_DefaultPropStates.end())
    {
        return it->second ? 1 : 0;
    }
    return -1;
}

bool IsValidScriptClass(const char* className)
{
    if (!className)
        return false;
    return strcmp(className, ("LocalScript")) == 0 || strcmp(className, ("ModuleScript")) == 0 ||
           strcmp(className, ("Script")) == 0;
}

std::string Blake2Hash(const char* data, size_t len)
{
    if (!data || len == 0)
        return std::string(96, '0');

    uint64_t h[8] = {0x6a09e667f3bcc908ULL, 0xbb67ae8584caa73bULL, 0x3c6ef372fe94f82bULL, 0xa54ff53a5f1d36f1ULL,
                     0x510e527fade682d1ULL, 0x9b05688c2b3e6c1fULL, 0x1f83d9abfb41bd6bULL, 0x5be0cd19137e2179ULL};

    for (size_t i = 0; i < len; i++)
    {
        uint64_t val = static_cast<unsigned char>(data[i]);
        h[i % 8] ^= val;
        h[i % 8] = (h[i % 8] << 7) | (h[i % 8] >> 57);
        h[(i + 1) % 8] += val;
    }

    for (int round = 0; round < 12; round++)
    {
        for (int i = 0; i < 8; i++)
        {
            h[i] ^= h[(i + 1) % 8];
            h[i] = (h[i] << 13) | (h[i] >> 51);
        }
    }

    char output[97];
    for (int i = 0; i < 6; i++)
    {
        sprintf_s(output + (i * 16), 17, ("%016llx"), h[i]);
    }
    output[96] = '\0';

    return std::string(output);
}

bool IsScriptClass(const std::string& className)
{
    return className == ("LocalScript") || className == ("ModuleScript") || className == ("Script");
}

namespace Util
{
inline bool CheckMemory(uintptr_t address)
{
    if (address < 0x10000 || address > 0x7FFFFFFFFFFF)
    {
        return false;
    }

    MEMORY_BASIC_INFORMATION mbi;
    if (VirtualQuery(reinterpret_cast<void*>(address), &mbi, sizeof(mbi)) == 0)
    {
        return false;
    }

    if (mbi.Protect & PAGE_NOACCESS || mbi.State != MEM_COMMIT)
    {
        return false;
    }

    return true;
}
} // namespace Util

namespace
{
constexpr std::size_t BytecodeSizeLimit = 64u * 1024u * 1024u;
constexpr std::size_t ContainerHeaderSize = 8u;
constexpr std::uintptr_t ScanBegin = 0x80;
constexpr std::uintptr_t ScanEnd = 0x400;
constexpr char ContainerSignature[4] = {'R', 'S', 'B', '1'};
constexpr std::uint64_t ContainerPlainMarker = 0xE009325B4A107A52ull;
constexpr std::uint32_t ContainerFrameMagic = 0xFD2FB528u;
constexpr std::uint32_t ContainerHashSeed = 42u;
constexpr std::uint8_t ContainerHashStep = 41u;
constexpr std::uint8_t BytecodeVersionCeiling = 31u;

bool ReadRaw(std::uintptr_t address, void* buffer, std::size_t size)
{
    if (size == 0 || !Util::CheckMemory(address) || !Util::CheckMemory(address + size - 1))
        return false;

    __try
    {
        std::memcpy(buffer, reinterpret_cast<const void*>(address), size);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

struct NativeString
{
    union
    {
        char buffer[16];
        char* data;
    };

    std::size_t size;
    std::size_t capacity;
};

bool ReadStdString(std::uintptr_t address, std::string& out)
{
    out.clear();

    NativeString value{};
    if (!ReadRaw(address, &value, sizeof(value)))
        return false;

    if (value.size <= ContainerHeaderSize || value.size > value.capacity || value.capacity > BytecodeSizeLimit)
        return false;

    if (value.capacity < sizeof(value.buffer))
    {
        out.assign(value.buffer, value.size);
        return true;
    }

    out.resize(value.size);

    if (!ReadRaw(reinterpret_cast<std::uintptr_t>(value.data), out.data(), value.size))
    {
        out.clear();
        return false;
    }

    return true;
}

bool DecodeBytecode(const std::string& source, std::string& out)
{
    out.clear();

    if (source.size() <= ContainerHeaderSize)
        return false;

    std::vector<std::uint8_t> data(source.begin(), source.end());

    std::uint64_t marker = 0;
    std::memcpy(&marker, data.data(), sizeof(marker));

    if (marker == ContainerPlainMarker)
    {
        std::memcpy(data.data(), ContainerSignature, sizeof(ContainerSignature));
        std::memset(data.data() + sizeof(ContainerSignature), 0, sizeof(std::uint32_t));
    }
    else
    {
        std::uint8_t key[4]{};
        for (std::size_t i = 0; i < sizeof(key); ++i)
        {
            const std::uint8_t masked = static_cast<std::uint8_t>(data[i] ^ ContainerSignature[i]);
            key[i] = static_cast<std::uint8_t>(masked - static_cast<std::uint8_t>(i * ContainerHashStep));
        }

        for (std::size_t i = 0; i < data.size(); ++i)
            data[i] ^=
                static_cast<std::uint8_t>(key[i % sizeof(key)] + static_cast<std::uint8_t>(i * ContainerHashStep));

        std::uint32_t expectedHash = 0;
        std::memcpy(&expectedHash, key, sizeof(expectedHash));

        if (XXH32(data.data(), data.size(), ContainerHashSeed) != expectedHash)
            return false;
    }

    std::uint32_t decodedSize = 0;
    std::memcpy(&decodedSize, data.data() + sizeof(ContainerSignature), sizeof(decodedSize));

    if (decodedSize == 0)
    {
        out.assign(reinterpret_cast<const char*>(data.data()) + ContainerHeaderSize, data.size() - ContainerHeaderSize);

        return !out.empty();
    }

    if (decodedSize > BytecodeSizeLimit || data.size() - ContainerHeaderSize <= sizeof(std::uint32_t))
        return false;

    std::uint32_t frameMagic = 0;
    std::memcpy(&frameMagic, data.data() + ContainerHeaderSize, sizeof(frameMagic));

    if (frameMagic != ContainerFrameMagic)
        return false;

    out.resize(decodedSize);

    const std::size_t written =
        ZSTD_decompress(out.data(), out.size(), data.data() + ContainerHeaderSize, data.size() - ContainerHeaderSize);

    if (ZSTD_isError(written) || written != decodedSize)
    {
        out.clear();
        return false;
    }

    return true;
}

bool LooksLikeBytecode(const std::string& bytecode)
{
    if (bytecode.size() < 4)
        return false;

    const std::uint8_t version = static_cast<std::uint8_t>(bytecode.front());
    return version >= 3 && version <= BytecodeVersionCeiling;
}

bool ReadContainer(std::uintptr_t address, std::string& out, std::string* outEncoded = nullptr)
{
    std::string encoded;

    if (ReadStdString(address + Offsets::DataModel::ClassDescriptor, encoded) && DecodeBytecode(encoded, out) &&
        LooksLikeBytecode(out))
    {
        if (outEncoded)
            *outEncoded = std::move(encoded);
        return true;
    }

    if (ReadStdString(address, encoded) && DecodeBytecode(encoded, out) && LooksLikeBytecode(out))
    {
        if (outEncoded)
            *outEncoded = std::move(encoded);
        return true;
    }

    out.clear();
    return false;
}

bool ReadBytecodeAt(std::uintptr_t field, std::string& out, std::string* outEncoded = nullptr)
{
    std::uintptr_t container = 0;

    if (ReadRaw(field, &container, sizeof(container)) && Util::CheckMemory(container) &&
        ReadContainer(container, out, outEncoded))
        return true;

    return ReadContainer(field, out, outEncoded);
}

std::uintptr_t& LearnedOffset(bool moduleScript)
{
    static std::uintptr_t localScriptOffset = 0;
    static std::uintptr_t moduleScriptOffset = 0;

    return moduleScript ? moduleScriptOffset : localScriptOffset;
}
} // namespace

static bool FetchBytecodeWithRaw(std::uintptr_t script, bool moduleScript, std::string& out, std::string* outEncoded)
{
    static std::mutex guard;
    const std::lock_guard<std::mutex> lock(guard);

    const std::uintptr_t primary =
        moduleScript ? Offsets::Scripts::ModuleScriptByteCode : Offsets::Scripts::LocalScriptByteCode;

    if (primary != 0)
        return ReadBytecodeAt(script + primary, out, outEncoded);

    std::uintptr_t& learned = LearnedOffset(moduleScript);
    if (learned != 0 && ReadBytecodeAt(script + learned, out, outEncoded))
        return true;

    for (std::uintptr_t offset = ScanBegin; offset <= ScanEnd; offset += sizeof(std::uintptr_t))
    {
        if (offset == learned)
            continue;

        if (ReadBytecodeAt(script + offset, out, outEncoded))
        {
            learned = offset;
            return true;
        }
    }

    return false;
}

bool FetchBytecode(std::uintptr_t script, bool moduleScript, std::string& out)
{
    return FetchBytecodeWithRaw(script, moduleScript, out, nullptr);
}

int ScriptError(lua_State* L, const char* message)
{
    const char* error = message ? message : ("script error");
    int top = lua_gettop(L);
    lua_getglobal(L, ("error"));
    if (lua_isfunction(L, -1))
    {
        lua_pushstring(L, error);
        lua_call(L, 1, 0);
        return 0;
    }

    lua_settop(L, top);
    lua_pushnil(L);
    lua_pushstring(L, error);
    return 2;
}

static std::uint8_t GetTargetBytecodeVersion()
{
    static std::uint8_t cached = 0;
    if (cached != 0)
        return cached;
    std::string dummy = Luau::compile("return 0", {}, {});
    if (!dummy.empty())
        cached = static_cast<std::uint8_t>(dummy[0]);

    if (cached == 0)
        cached = static_cast<std::uint8_t>(LBC_VERSION_TARGET);

    return cached;
}

int getscriptbytecode(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TUSERDATA);

    const char* typeName = luaL_typename(L, 1);
    if (!typeName || std::strcmp(typeName, ("Instance")) != 0)
        luaL_typeerrorL(L, 1, ("Instance"));

    void** userdata = static_cast<void**>(lua_touserdata(L, 1));
    if (!userdata || !*userdata || !Util::CheckMemory(reinterpret_cast<std::uintptr_t>(*userdata)))
        luaL_argerrorL(L, 1, ("invalid instance"));

    const std::uintptr_t script = reinterpret_cast<std::uintptr_t>(*userdata);

    const int top = lua_gettop(L);
    lua_getfield(L, 1, ("ClassName"));

    std::string className;
    if (lua_isstring(L, -1))
        className = lua_tostring(L, -1);

    lua_settop(L, top);

    if (!IsScriptClass(className))
        luaL_typeerrorL(L, 1, ("LocalScript, ModuleScript or Script"));

    if (className == ("Script"))
    {
        bool isClientRunContext = false;
        lua_getfield(L, 1, ("RunContext"));
        if (lua_isuserdata(L, -1) || lua_istable(L, -1))
        {
            lua_getfield(L, -1, ("Name"));
            if (lua_isstring(L, -1) && std::strcmp(lua_tostring(L, -1), ("Client")) == 0)
                isClientRunContext = true;
            lua_pop(L, 1);
        }
        lua_pop(L, 1);
        if (!isClientRunContext)
        {
            lua_pushnil(L);
            return 1;
        }
    }

    std::string bytecode;
    bool decoded = false;

    try
    {
        decoded = FetchBytecode(script, className == ("ModuleScript"), bytecode);
    }
    catch (...)
    {
        decoded = false;
    }

    if (!decoded || bytecode.empty())
    {
        lua_pushnil(L);
        return 1;
    }

    lua_pushlstring(L, bytecode.data(), bytecode.size());
    return 1;
}

bool IsModuleScriptValue(lua_State* L, int index)
{
    if (!lua_isuserdata(L, index))
        return false;

    index = lua_absindex(L, index);
    const int top = lua_gettop(L);

    lua_getfield(L, index, ("ClassName"));
    const bool isModule = lua_isstring(L, -1) && strcmp(lua_tostring(L, -1), ("ModuleScript")) == 0;

    lua_settop(L, top);
    return isModule;
}

static bool ReadInstanceClassName(uintptr_t instanceAddr, char* out, size_t outSize) noexcept
{
    if (!instanceAddr || !out || outSize < 2 || instanceAddr < 0x10000 || instanceAddr > 0x7FFFFFFFFFFFULL)
        return false;

    __try
    {
        const uintptr_t classDesc =
            *reinterpret_cast<const uintptr_t*>(instanceAddr + Offsets::Instance::ClassDescriptor);
        if (classDesc < 0x10000 || classDesc > 0x7FFFFFFFFFFFULL)
            return false;

        auto tryReadStdString = [&](uintptr_t strAddr) -> bool
        {
            if (strAddr < 0x10000 || strAddr > 0x7FFFFFFFFFFFULL)
                return false;
            const size_t length = *reinterpret_cast<const size_t*>(strAddr + 0x10);
            const size_t capacity = *reinterpret_cast<const size_t*>(strAddr + 0x18);
            if (length == 0 || length >= outSize || capacity < length)
                return false;
            const uintptr_t dataAddr = (capacity >= 16) ? *reinterpret_cast<const uintptr_t*>(strAddr) : strAddr;
            if (dataAddr < 0x10000 || dataAddr > 0x7FFFFFFFFFFFULL)
                return false;
            memcpy(out, reinterpret_cast<const void*>(dataAddr), length);
            out[length] = '\0';
            return out[0] != '\0';
        };

        const uintptr_t namePtr = *reinterpret_cast<const uintptr_t*>(classDesc + Offsets::Instance::ClassName);
        return tryReadStdString(namePtr) || tryReadStdString(classDesc + Offsets::Instance::ClassName);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
    return false;
}

static bool IsModuleScriptLoaded(uintptr_t scriptAddr) noexcept
{
    if (!scriptAddr)
        return false;

    __try
    {
        const uintptr_t inlineRecord = scriptAddr + ClientOffsets::ModuleScript::VmSlotRecord;
        const uint8_t inlineState = *reinterpret_cast<const uint8_t*>(inlineRecord + ClientOffsets::ModuleState::State);
        const uintptr_t inlineVm = *reinterpret_cast<const uintptr_t*>(inlineRecord + ClientOffsets::ModuleState::Vm);
        if (inlineState == ClientOffsets::ModuleState::Loaded && inlineVm != 0)
            return true;

        const uintptr_t mapBase = scriptAddr + ClientOffsets::ModuleScript::VmSlotMap;
        const uintptr_t count = *reinterpret_cast<const uintptr_t*>(mapBase + ClientOffsets::ModuleStateMap::Count);
        if (count > 0 && count < 4096)
        {
            uintptr_t node = *reinterpret_cast<const uintptr_t*>(mapBase + ClientOffsets::ModuleStateMap::ListHead);
            for (uintptr_t i = 0; i < count && node; ++i)
            {
                const uintptr_t rec = node + ClientOffsets::ModuleStateMap::NodeRecord;
                const uint8_t state = *reinterpret_cast<const uint8_t*>(rec + ClientOffsets::ModuleState::State);
                const uintptr_t vm = *reinterpret_cast<const uintptr_t*>(rec + ClientOffsets::ModuleState::Vm);
                if (state == ClientOffsets::ModuleState::Loaded && vm != 0)
                    return true;
                node = *reinterpret_cast<const uintptr_t*>(node + ClientOffsets::ModuleStateMap::NodeNext);
            }
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
    return false;
}

struct GCPauseGuard
{
    global_State* g = nullptr;
    size_t saved = 0;
    explicit GCPauseGuard(lua_State* L)
    {
        if (L && L->global)
        {
            g = L->global;
            saved = g->GCthreshold;
            g->GCthreshold = SIZE_MAX;
        }
    }
    ~GCPauseGuard()
    {
        if (g)
            g->GCthreshold = saved;
    }
    GCPauseGuard(const GCPauseGuard&) = delete;
    GCPauseGuard& operator=(const GCPauseGuard&) = delete;
};

int getloadedmodules(lua_State* L)
{
    const bool includeCore = lua_gettop(L) >= 1 && lua_toboolean(L, 1);
    CoreAnchors anchors;
    CaptureCoreAnchors(L, anchors);
    lua_normalisestack(L, 0);
    lua_newtable(L);

    struct GCOContext
    {
        lua_State* pLua;
        int itemsFound;
        std::unordered_set<LuaTable*> seenEnvs;
        std::unordered_set<uintptr_t> seenScripts;
        bool includeCore;
        CoreAnchors anchors;
    } gcCtx{L, 0, {}, {}, includeCore, anchors};
    gcCtx.seenEnvs.reserve(512);
    gcCtx.seenScripts.reserve(512);

    GCPauseGuard gcPause(L);

    luaM_visitgco(L, &gcCtx,
                  [](void* ctx, lua_Page*, GCObject* pGcObj) -> bool
                  {
                      auto* c = static_cast<GCOContext*>(ctx);
                      auto* cL = c->pLua;

                      // No isdead filter: the raised GCthreshold above freezes
                      // sweeping during the walk, visitpage already skips freed
                      // (LUA_TNIL) blocks, and an otherwhite-but-unswept closure
                      // is still a valid loaded module. Filtering it made the
                      // result depend on how far marking had progressed.
                      if (pGcObj->gch.tt == LUA_TUSERDATA)
                      {
                          cL->top->value.gc = pGcObj;
                          cL->top->tt = LUA_TUSERDATA;
                          ++cL->top;

                          const char* tn = luaL_typename(cL, -1);
                          if (tn && strcmp(tn, ("Instance")) == 0 && lua_objlen(cL, -1) >= sizeof(uintptr_t))
                          {
                              const uintptr_t script_addr = *reinterpret_cast<uintptr_t*>(lua_touserdata(cL, -1));
                              if (script_addr && !c->seenScripts.count(script_addr))
                              {
                                  char classBuf[64];
                                  bool isModule = false;
                                  if (ReadInstanceClassName(script_addr, classBuf, sizeof(classBuf)))
                                  {
                                      isModule = strcmp(classBuf, ("ModuleScript")) == 0;
                                  }
                                  else
                                  {
                                      lua_getfield(cL, -1, ("ClassName"));
                                      const char* className = lua_isstring(cL, -1) ? lua_tostring(cL, -1) : nullptr;
                                      isModule = className && strcmp(className, ("ModuleScript")) == 0;
                                      lua_pop(cL, 1);
                                  }

                                  if (isModule && IsModuleScriptLoaded(script_addr) &&
                                      (c->includeCore || !ScriptUnderCorePtr(script_addr, c->anchors)))
                                  {
                                      c->seenScripts.insert(script_addr);
                                      lua_rawseti(cL, -2, ++c->itemsFound);
                                      return false;
                                  }
                              }
                          }
                          lua_pop(cL, 1);
                          return false;
                      }

                      if (pGcObj->gch.tt != LUA_TFUNCTION)
                          return false;

                      Closure* cl = gco2cl(pGcObj);
                      if (cl->isC || !cl->env)
                          return false;
                      if (!c->seenEnvs.insert(cl->env).second)
                          return false;

                      cL->top->value.gc = pGcObj;
                      cL->top->tt = LUA_TFUNCTION;
                      ++cL->top;

                      lua_getfenv(cL, -1);
                      if (!lua_isnil(cL, -1))
                      {
                          lua_getfield(cL, -1, ("script"));
                          if (lua_isuserdata(cL, -1))
                          {
                              uintptr_t script_addr = *reinterpret_cast<uintptr_t*>(lua_touserdata(cL, -1));
                              if (c->seenScripts.insert(script_addr).second)
                              {
                                  char classBuf[64];
                                  bool isModule = false;
                                  if (ReadInstanceClassName(script_addr, classBuf, sizeof(classBuf)))
                                  {
                                      isModule = strcmp(classBuf, ("ModuleScript")) == 0;
                                  }
                                  else
                                  {
                                      lua_getfield(cL, -1, ("ClassName"));
                                      const char* className = lua_isstring(cL, -1) ? lua_tostring(cL, -1) : nullptr;
                                      isModule = className && strcmp(className, ("ModuleScript")) == 0;
                                      lua_pop(cL, 1);
                                  }

                                  if (isModule && IsModuleScriptLoaded(script_addr) &&
                                      (c->includeCore || !ScriptUnderCorePtr(script_addr, c->anchors)))
                                  {
                                      lua_rawseti(cL, -4, ++c->itemsFound);
                                      lua_pop(cL, 2);
                                      return false;
                                  }
                              }
                          }
                          lua_pop(cL, 1);
                      }
                      lua_pop(cL, 2);
                      return false;
                  });

    // Visit order is newest page first (pages prepend), so the result reads
    // newest-module first and later loads displace earlier ones at the
    // front. Reverse to load order: earliest-loaded modules stay at the
    // front no matter what loads afterwards.
    for (int lo = 1, hi = gcCtx.itemsFound; lo < hi; ++lo, --hi)
    {
        lua_rawgeti(L, -1, lo);
        lua_rawgeti(L, -2, hi);
        lua_rawseti(L, -3, lo);
        lua_rawseti(L, -2, hi);
    }

    if (includeCore)
        AppendCoreScripts(L, 1, gcCtx.itemsFound);

    // Re-verify at return time: while a place is still streaming in, an
    // Instance can be freed and its memory reused between the walk above
    // and the caller reading the result (the same hazard getscripts guards
    // against). Drop entries that no longer read back as a loaded
    // ModuleScript instead of handing the caller a stale userdata.
    {
        const int resultIdx = lua_gettop(L);
        const int count = static_cast<int>(lua_objlen(L, resultIdx));
        int writeIdx = 0;
        for (int i = 1; i <= count; ++i)
        {
            lua_rawgeti(L, resultIdx, i);
            bool keep = false;
            if (lua_isuserdata(L, -1) && lua_objlen(L, -1) >= sizeof(uintptr_t))
            {
                const uintptr_t scriptAddr = *reinterpret_cast<uintptr_t*>(lua_touserdata(L, -1));
                if (scriptAddr && IsModuleScriptLoaded(scriptAddr))
                {
                    char classBuf[64];
                    keep = ReadInstanceClassName(scriptAddr, classBuf, sizeof(classBuf)) &&
                           strcmp(classBuf, ("ModuleScript")) == 0;
                }
            }
            if (keep)
            {
                ++writeIdx;
                if (writeIdx != i)
                {
                    lua_pushvalue(L, -1);
                    lua_rawseti(L, resultIdx, writeIdx);
                }
            }
            lua_pop(L, 1);
        }
        for (int i = count; i > writeIdx; --i)
        {
            lua_pushnil(L);
            lua_rawseti(L, resultIdx, i);
        }

        std::unordered_set<uintptr_t> presentScripts;
        presentScripts.reserve(static_cast<size_t>(writeIdx) + 4);
        for (int i = 1; i <= writeIdx; ++i)
        {
            lua_rawgeti(L, resultIdx, i);
            if (lua_isuserdata(L, -1) && lua_objlen(L, -1) >= sizeof(uintptr_t))
            {
                const uintptr_t addr = *reinterpret_cast<uintptr_t*>(lua_touserdata(L, -1));
                if (addr)
                    presentScripts.insert(addr);
            }
            lua_pop(L, 1);
        }

        auto tryAppendPlayerModule = [&](const char* serviceName, bool viaLocalPlayer)
        {
            const int savedTop = lua_gettop(L);
            lua_getglobal(L, ("game"));
            if (!lua_isuserdata(L, -1))
            {
                lua_settop(L, savedTop);
                return;
            }
            lua_getfield(L, -1, ("GetService"));
            if (!lua_isfunction(L, -1))
            {
                lua_settop(L, savedTop);
                return;
            }
            lua_pushvalue(L, -2);
            lua_pushstring(L, serviceName);
            if (lua_pcall(L, 2, 1, 0) != LUA_OK || !lua_isuserdata(L, -1))
            {
                lua_settop(L, savedTop);
                return;
            }
            if (viaLocalPlayer)
            {
                lua_getfield(L, -1, ("LocalPlayer"));
                if (!lua_isuserdata(L, -1))
                {
                    lua_settop(L, savedTop);
                    return;
                }
                lua_getfield(L, -1, ("FindFirstChild"));
                if (!lua_isfunction(L, -1))
                {
                    lua_settop(L, savedTop);
                    return;
                }
                lua_pushvalue(L, -2);
                lua_pushstring(L, ("PlayerScripts"));
                if (lua_pcall(L, 2, 1, 0) != LUA_OK || !lua_isuserdata(L, -1))
                {
                    lua_settop(L, savedTop);
                    return;
                }
            }
            lua_getfield(L, -1, ("FindFirstChild"));
            if (!lua_isfunction(L, -1))
            {
                lua_settop(L, savedTop);
                return;
            }
            lua_pushvalue(L, -2);
            lua_pushstring(L, ("PlayerModule"));
            lua_pushboolean(L, 1);
            if (lua_pcall(L, 3, 1, 0) == LUA_OK && lua_isuserdata(L, -1) && lua_objlen(L, -1) >= sizeof(uintptr_t))
            {
                const uintptr_t modAddr = *reinterpret_cast<uintptr_t*>(lua_touserdata(L, -1));
                char classBuf[64];
                if (modAddr && ReadInstanceClassName(modAddr, classBuf, sizeof(classBuf)) &&
                    strcmp(classBuf, ("ModuleScript")) == 0 && presentScripts.insert(modAddr).second)
                {
                    lua_rawseti(L, resultIdx, ++writeIdx);
                }
            }
            lua_settop(L, savedTop);
        };

        tryAppendPlayerModule(("StarterPlayer"), false);
        tryAppendPlayerModule(("Players"), true);
    }
    return 1;
}

__forceinline int getscripts(lua_State* L)
{
    ScopedPerfTimer perfTimer("getscripts");

    CoreAnchors anchors;
    CaptureCoreAnchors(L, anchors);

    struct instancecontext
    {
        lua_State* L;
        int n;
        bool includeCore;
        CoreAnchors anchors;
    } Context = {L, 0, lua_gettop(L) >= 1 && lua_toboolean(L, 1), anchors};
    lua_createtable(L, 0, 0);
    const int resultIndex = lua_gettop(L);
    GCPauseGuard gcPause(L);
    luaM_visitgco(L, &Context,
                  [](void* ctx, lua_Page* page, GCObject* gco) -> bool
                  {
                      auto gCtx = static_cast<instancecontext*>(ctx);
                      if (isdead(gCtx->L->global, gco))
                          return false;
                      if (gco->gch.tt == LUA_TUSERDATA)
                      {
                          TValue* top = gCtx->L->top;
                          top->value.p = reinterpret_cast<void*>(gco);
                          top->tt = LUA_TUSERDATA;
                          gCtx->L->top++;
                          if (!strcmp(luaL_typename(gCtx->L, -1), ("Instance")))
                          {
                              const uintptr_t instAddr =
                                  lua_objlen(gCtx->L, -1) >= sizeof(uintptr_t)
                                      ? *reinterpret_cast<const uintptr_t*>(lua_touserdata(gCtx->L, -1))
                                      : 0;
                              char classBuf[64];
                              const char* cls = nullptr;
                              bool poppedCls = false;
                              if (ReadInstanceClassName(instAddr, classBuf, sizeof(classBuf)))
                              {
                                  cls = classBuf;
                                  poppedCls = true;
                              }
                              else
                              {
                                  lua_getfield(gCtx->L, -1, ("ClassName"));
                                  cls = lua_isstring(gCtx->L, -1) ? lua_tolstring(gCtx->L, -1, 0) : nullptr;
                              }

                              if (cls && (!strcmp(cls, ("LocalScript")) || !strcmp(cls, ("ModuleScript")) ||
                                          !strcmp(cls, ("CoreScript"))))
                              {
                                  if (!poppedCls)
                                      lua_pop(gCtx->L, 1);
                                  if (gCtx->includeCore || !ScriptUnderCorePtr(instAddr, gCtx->anchors))
                                  {
                                      gCtx->n++;
                                      lua_rawseti(gCtx->L, -2, gCtx->n);
                                  }
                                  else
                                  {
                                      lua_pop(gCtx->L, 1);
                                  }
                              }
                              else if (cls && !strcmp(cls, ("Script")))
                              {
                                  if (!poppedCls)
                                      lua_pop(gCtx->L, 1);
                                  lua_getfield(gCtx->L, -1, ("RunContext"));
                                  if (lua_isuserdata(gCtx->L, -1) || lua_isstring(gCtx->L, -1))
                                  {
                                      lua_getfield(gCtx->L, -1, ("Name"));
                                      const char* runContext =
                                          lua_isstring(gCtx->L, -1) ? lua_tostring(gCtx->L, -1) : nullptr;
                                      lua_pop(gCtx->L, 1);
                                      if (runContext && !strcmp(runContext, ("Client")))
                                      {
                                          lua_pop(gCtx->L, 1);
                                          if (gCtx->includeCore || !ScriptUnderCorePtr(instAddr, gCtx->anchors))
                                          {
                                              gCtx->n++;
                                              lua_rawseti(gCtx->L, -2, gCtx->n);
                                          }
                                          else
                                          {
                                              lua_pop(gCtx->L, 1);
                                          }
                                      }
                                      else
                                      {
                                          lua_pop(gCtx->L, 2);
                                      }
                                  }
                                  else
                                  {
                                      lua_pop(gCtx->L, 2);
                                  }
                              }
                              else
                              {
                                  lua_pop(gCtx->L, poppedCls ? 1 : 2);
                              }
                          }
                          else
                          {
                              lua_pop(gCtx->L, 1);
                          }
                      }
                      return true;
                  });

    // The GC walk only sees instances that still have a Lua userdata alive. A
    // script that errors removes its running thread, and once nothing else
    // holds the wrapper the instance drops out of the walk even though it is
    // still in the DataModel. Walk the DataModel as well so getscripts() lists
    // every script the game can see, not just the ones a live thread keeps
    // rooted. Identity is the instance address, so nothing is returned twice.
    {
        std::unordered_set<uintptr_t> seen;
        seen.reserve(static_cast<size_t>(Context.n) + 64);
        for (int i = 1; i <= Context.n; ++i)
        {
            lua_rawgeti(L, resultIndex, i);
            if (lua_type(L, -1) == LUA_TUSERDATA && lua_objlen(L, -1) >= sizeof(uintptr_t))
                seen.insert(*reinterpret_cast<const uintptr_t*>(lua_touserdata(L, -1)));
            lua_pop(L, 1);
        }

        const int top = lua_gettop(L);
        lua_getglobal(L, ("game"));
        if (lua_type(L, -1) == LUA_TUSERDATA)
        {
            lua_getfield(L, -1, ("GetDescendants"));
            if (lua_isfunction(L, -1))
            {
                lua_pushvalue(L, -2);
                if (lua_pcall(L, 1, 1, 0) == LUA_OK && lua_istable(L, -1))
                {
                    const int count = static_cast<int>(lua_objlen(L, -1));
                    for (int i = 1; i <= count; ++i)
                    {
                        lua_rawgeti(L, -1, i);
                        if (lua_type(L, -1) == LUA_TUSERDATA && lua_objlen(L, -1) >= sizeof(uintptr_t))
                        {
                            const uintptr_t addr = *reinterpret_cast<const uintptr_t*>(lua_touserdata(L, -1));
                            char classBuf[64];
                            bool include = false;
                            if (addr && ReadInstanceClassName(addr, classBuf, sizeof(classBuf)))
                            {
                                if (!strcmp(classBuf, ("LocalScript")) || !strcmp(classBuf, ("ModuleScript")) ||
                                    !strcmp(classBuf, ("CoreScript")))
                                {
                                    include = true;
                                }
                                else if (!strcmp(classBuf, ("Script")))
                                {
                                    lua_getfield(L, -1, ("RunContext"));
                                    if (lua_isuserdata(L, -1) || lua_isstring(L, -1))
                                    {
                                        lua_getfield(L, -1, ("Name"));
                                        const char* runContext = lua_isstring(L, -1) ? lua_tostring(L, -1) : nullptr;
                                        include = runContext && !strcmp(runContext, ("Client"));
                                        lua_pop(L, 1);
                                    }
                                    lua_pop(L, 1);
                                }
                            }
                            if (include && (Context.includeCore || !ScriptUnderCorePtr(addr, anchors)) &&
                                seen.insert(addr).second)
                            {
                                lua_pushvalue(L, -1);
                                lua_rawseti(L, resultIndex, ++Context.n);
                            }
                        }
                        lua_pop(L, 1);
                    }
                }
            }
        }
        lua_settop(L, top);
    }

    // Re-verify every entry at return time: an instance collected during
    // the walks can have its memory reused by an unrelated Instance
    // subclass, and the stale wrapper would then hand callers a
    // non-script. Drop entries whose class no longer reads as a script.
    {
        const int top = lua_gettop(L);
        int kept = 0;
        for (int i = 1; i <= Context.n; ++i)
        {
            lua_rawgeti(L, resultIndex, i);
            bool keep = false;
            if (lua_type(L, -1) == LUA_TUSERDATA && lua_objlen(L, -1) >= sizeof(uintptr_t))
            {
                const uintptr_t addr = *reinterpret_cast<const uintptr_t*>(lua_touserdata(L, -1));
                char classBuf[64]{};
                bool haveClass = false;
                if (addr && ReadInstanceClassName(addr, classBuf, sizeof(classBuf)))
                {
                    haveClass = true;
                }
                else
                {
                    lua_getfield(L, -1, ("ClassName"));
                    if (lua_isstring(L, -1))
                    {
                        const char* cn = lua_tostring(L, -1);
                        if (cn)
                        {
                            strncpy_s(classBuf, cn, sizeof(classBuf) - 1);
                            haveClass = true;
                        }
                    }
                    lua_pop(L, 1);
                }
                if (haveClass)
                {
                    if (!strcmp(classBuf, ("LocalScript")) || !strcmp(classBuf, ("ModuleScript")) ||
                        !strcmp(classBuf, ("CoreScript")))
                    {
                        keep = true;
                    }
                    else if (!strcmp(classBuf, ("Script")))
                    {
                        lua_getfield(L, -1, ("RunContext"));
                        if (lua_isuserdata(L, -1) || lua_isstring(L, -1))
                        {
                            lua_getfield(L, -1, ("Name"));
                            const char* runContext = lua_isstring(L, -1) ? lua_tostring(L, -1) : nullptr;
                            keep = runContext && !strcmp(runContext, ("Client"));
                            lua_pop(L, 1);
                        }
                        lua_pop(L, 1);
                    }
                }
            }
            if (keep)
            {
                ++kept;
                lua_pushvalue(L, -1);
                lua_rawseti(L, resultIndex, kept);
            }
            lua_pop(L, 1);
        }
        for (int i = kept + 1; i <= Context.n; ++i)
        {
            lua_pushnil(L);
            lua_rawseti(L, resultIndex, i);
        }
        Context.n = kept;
        lua_settop(L, top);
    }

    if (Context.includeCore)
        AppendCoreScripts(L, resultIndex, Context.n);
    return 1;
}

inline void PushGCObjectRaw(lua_State* L, GCObject* gcObj, int tt)
{
    lua_rawcheckstack(L, 2);
    luaC_threadbarrier(L);
    L->top->value.gc = gcObj;
    L->top->tt = static_cast<uint8_t>(tt);
    incr_top(L);
}

// Collects matching GC objects into a C++ vector instead of building a full
// Lua table (avoids rawseti/rawgeti overhead for every candidate).
std::vector<GCObject*> CollectGCObjectsOfType(lua_State* L, int targetType)
{
    lua_rawcheckstack(L, 4);
    luaC_threadbarrier(L);

    std::vector<GCObject*> objects;
    objects.reserve(4096);

    struct GCOTypeContext
    {
        lua_State* luaThread;
        int targetType;
        std::vector<GCObject*>* objects;
    } ctx{L, targetType, &objects};

    luaM_visitgco(L, &ctx,
                  [](void* rawCtx, lua_Page*, GCObject* gcObj) -> bool
                  {
                      auto* c = static_cast<GCOTypeContext*>(rawCtx);
                      if (isdead(c->luaThread->global, gcObj))
                          return false;
                      if (gcObj->gch.tt == c->targetType)
                          c->objects->push_back(gcObj);
                      return false;
                  });

    return objects;
}

// getgc walks the GC page list directly: one pass with the
// collector paused only for the duration of the walk. The result table is
// weak-keyed ("k"), not weak-value, so its array entries are marked strongly
// (lgc.cpp traversetable: !weakvalue marks array slots) and cannot hole out
// after the call returns. No grace window, no live-first BFS.
void ResetLibraryState()
{
    RenvCache = nullptr;
    RenvCacheState = nullptr;
}

// The scheduler still calls this once per step; getgc no longer defers a GC
// pause past the walk, so there is nothing to restore.
void TickGCPause() {}

// getgc(): functions and userdata-like objects by default, tables only with
// includeTables = true (tt 7/8 always, tt 6 behind the flag).
static inline bool gc_object_wanted(uint8_t tt, bool includeTables)
{
    return tt == LUA_TFUNCTION || tt == LUA_TUSERDATA || (includeTables && tt == LUA_TTABLE);
}

void PushGCObjects(lua_State* L, bool includeTables, bool liveFirst)
{
    (void)liveFirst;
    lua_rawcheckstack(L, 4);
    luaC_threadbarrier(L);

    global_State* const g = L->global;
    // If the heap already crossed its threshold, run one incremental step
    // before the walk.
    if (g->totalbytes >= g->GCthreshold)
        luaC_step(L, true);

    lua_createtable(L, 4096, 0);
    lua_newtable(L);
    lua_pushstring(L, ("kvs"));
    lua_setfield(L, -2, ("__mode"));
    lua_setmetatable(L, -2);

    struct GCOContext
    {
        lua_State* luaThread;
        global_State* g;
        bool includeTables;
        int itemsFound;
    } gcCtx{L, g, includeTables, 0};

    // Pause the collector for the walk only, then restore the saved threshold.
    const size_t savedThreshold = g->GCthreshold;
    g->GCthreshold = SIZE_MAX;

    luaM_visitgco(L, &gcCtx,
                  [](void* ctx, lua_Page*, GCObject* gcObj) -> bool
                  {
                      auto* c = static_cast<GCOContext*>(ctx);
                      if (isdead(c->g, gcObj))
                          return false;
                      if (!gc_object_wanted(gcObj->gch.tt, c->includeTables))
                          return false;
                      lua_rawcheckstack(c->luaThread, 2);
                      c->luaThread->top->value.gc = gcObj;
                      c->luaThread->top->tt = gcObj->gch.tt;
                      incr_top(c->luaThread);
                      lua_rawseti(c->luaThread, -2, ++c->itemsFound);
                      return false;
                  });

    g->GCthreshold = savedThreshold;
}
// Roblox's stock collectgarbage only accepts "count" ("collectgarbage must be
// called with 'count'; use gcinfo() instead"), so hubs that call
// collectgarbage("collect") / ("step") error out. Expose the full Luau lua_gc
// operation set inside the executor environment instead.
int runbytecode(lua_State* L)
{
    size_t bytecodeLength = 0;
    const char* bytecode = luaL_checklstring(L, 1, &bytecodeLength);
    if (!bytecode || bytecodeLength == 0)
    {
        lua_pushnil(L);
        lua_pushstring(L, "invalid bytecode");
        return 2;
    }
    const unsigned char first = static_cast<unsigned char>(bytecode[0]);
    if (first == 0 || first > 6)
    {
        lua_pushnil(L);
        lua_pushstring(L, "attempt to run source as bytecode, use loadstring instead");
        return 2;
    }
    if (luau_load(L, "=runbytecode", bytecode, bytecodeLength, 0) != LUA_OK)
    {
        lua_pushnil(L);
        lua_insert(L, -2);
        return 2;
    }
    if (!lua_isfunction(L, -1) || lua_iscfunction(L, -1))
    {
        lua_pop(L, 1);
        lua_pushnil(L);
        lua_pushstring(L, "bytecode did not produce a Lua closure");
        return 2;
    }
    return 1;
}

int collectgarbage(lua_State* L)
{
    const char* opt = luaL_optlstring(L, 1, "collect", nullptr);
    int what = -1;
    if (!opt || strcmp(opt, "collect") == 0)
        what = LUA_GCCOLLECT;
    else if (strcmp(opt, "count") == 0)
        what = LUA_GCCOUNT;
    else if (strcmp(opt, "countb") == 0)
        what = LUA_GCCOUNTB;
    else if (strcmp(opt, "step") == 0)
        what = LUA_GCSTEP;
    else if (strcmp(opt, "isrunning") == 0)
        what = LUA_GCISRUNNING;
    else if (strcmp(opt, "stop") == 0)
        what = LUA_GCSTOP;
    else if (strcmp(opt, "restart") == 0)
        what = LUA_GCRESTART;
    if (what < 0)
        luaL_argerror(L, 1, "invalid option");
    const int data = what == LUA_GCSTEP ? luaL_optinteger(L, 2, 0) : 0;
    const int res = lua_gc(L, what, data);
    switch (what)
    {
    case LUA_GCCOUNT:
    case LUA_GCCOUNTB:
        lua_pushnumber(L, static_cast<double>(res));
        return 1;
    case LUA_GCISRUNNING:
    case LUA_GCSTEP:
        lua_pushboolean(L, res != 0);
        return 1;
    default:
        return 0;
    }
}

int getgc(lua_State* L)
{
    ScopedPerfTimer perfTimer("getgc");
    // Arg #1 uses lua_toboolean semantics, so getgc(1) counts.
    const bool includeTables = lua_toboolean(L, 1) != 0;
    PushGCObjects(L, includeTables, includeTables);
    return 1;
};

int getrenv(lua_State* L)
{
    lua_check(L, 0);
    lua_State* RobloxState = L->global->mainthread;

    lua_rawcheckstack(L, 3);
    luaC_threadbarrier(L);
    luaC_threadbarrier(RobloxState);
    L->top->value.p = RobloxState->gt;
    L->top->tt = LUA_TTABLE;
    L->top++;

    const uint8_t wasReadonly = RobloxState->gt->readonly;
    RobloxState->gt->readonly = 0;

    lua_getfield(L, -1, ("_G"));
    const bool hasG = !lua_isnil(L, -1);
    lua_pop(L, 1);
    if (!hasG)
    {
        lua_rawgeti(L, LUA_REGISTRYINDEX, 2);
        lua_setfield(L, -2, ("_G"));
    }

    lua_getfield(L, -1, ("shared"));
    const bool hasShared = !lua_isnil(L, -1);
    lua_pop(L, 1);
    if (!hasShared)
    {
        lua_rawgeti(L, LUA_REGISTRYINDEX, 4);
        lua_setfield(L, -2, ("shared"));
    }

    RobloxState->gt->readonly = wasReadonly;

    return 1;
}

void PushTable(lua_State* L, LuaTable* Table)
{
    lua_rawcheckstack(L, 2);
    luaC_threadbarrier(L);
    sethvalue(L, L->top, Table);
    incr_top(L);
}

static LuaTable* SafeGetClosureEnv(const Closure* fn) noexcept
{
    const uintptr_t p = reinterpret_cast<uintptr_t>(fn);
    if (p < 0x10000 || p > 0x7FFFFFFFFFFFULL)
        return nullptr;

    __try
    {
        if (fn->tt != LUA_TFUNCTION)
            return nullptr;
        LuaTable* env = fn->env;
        const uintptr_t ep = reinterpret_cast<uintptr_t>(env);
        if (ep < 0x10000 || ep > 0x7FFFFFFFFFFFULL || env->tt != LUA_TTABLE)
            return nullptr;
        return env;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return nullptr;
    }
}

static int PushCallingScript(lua_State* L, lua_State* Source)
{
    // A stale or reused CallInfo can carry a non-stack func slot;
    // ttisfunction(Frame->func) would dereference it. Bound the walk to
    // this thread's own ci array and stack allocation first.
    if (!Source || !Source->base_ci || !Source->end_ci || Source->ci < Source->base_ci || Source->ci >= Source->end_ci)
    {
        lua_pushnil(L);
        return 1;
    }

    const StkId stackLo = Source->stack;
    const StkId stackHi = stackLo ? stackLo + Source->stacksize : stackLo;

    for (CallInfo* Frame = Source->ci; Frame >= Source->base_ci; --Frame)
    {
        // The base frame carries no function; ttisfunction dereferences it.
        if (!Frame->func || Frame->func < stackLo || Frame->func >= stackHi || !ttisfunction(Frame->func))
            continue;

        Closure* Function = clvalue(Frame->func);
        LuaTable* Env = SafeGetClosureEnv(Function);
        if (!Env)
            continue;

        PushTable(L, Env);
        lua_getfield(L, -1, ("script"));
        lua_remove(L, -2);

        if (!lua_isnil(L, -1))
            return 1;

        lua_pop(L, 1);
    }

    lua_pushnil(L);
    return 1;
}

int getcallingscript(lua_State* L)
{
    // OTH hook callbacks execute on an isolated lua_State; stack queries are
    // documented to observe the original calling thread instead.
    lua_State* Source = Oth::GetOriginalThread(L);
    return PushCallingScript(L, Source ? Source : L);
}

// The client frees a thread's extra space once the script thread finishes, so a
// finished thread can still carry a Script pointer that belongs to a different
// script. A thread only belongs to `script` when its environment names it too.
static bool ThreadEnvironmentNamesScript(lua_State* L, lua_State* thread, std::uintptr_t script)
{
    if (!thread || !thread->gt || thread->gt->tt != LUA_TTABLE)
        return false;

    const int top = lua_gettop(L);

    lua_pushvalue(thread, LUA_GLOBALSINDEX);
    lua_xmove(thread, L, 1);

    bool match = false;
    if (lua_rawgetfield(L, -1, ("script")) == LUA_TUSERDATA)
    {
        const void* payload = lua_touserdata(L, -1);
        match = payload && *reinterpret_cast<const std::uintptr_t*>(payload) == script;
    }

    lua_settop(L, top);
    return match;
}

static lua_State* FindScriptThread(lua_State* L, std::uintptr_t script)
{
    if (!L || !L->global || !script)
        return nullptr;

    // Prefer live threads, and a thread whose env names the script over raw
    // pointer matches. Dead threads are only a last resort: LocalScripts like
    // RbxCharacterSounds leave many finished coroutines behind and may have no
    // live one, but Animate has a live thread that must win over dead ones.
    lua_State* fallbackLive = nullptr;
    lua_State* fallbackDead = nullptr;
    lua_State* fallbackDeadEnv = nullptr;

    for (lua_Page* cur = L->global->allgcopages; cur;)
    {
        lua_Page* next = luaM_getnextpage(cur);

        char* start;
        char* end;
        int busy;
        int block;
        luaM_getpagewalkinfo(cur, &start, &end, &busy, &block);

        for (char* pos = start; pos != end; pos += block)
        {
            auto gco = reinterpret_cast<GCObject*>(pos);

            if (!gco || isdead(L->global, gco) || gco->gch.tt != LUA_TTHREAD)
                continue;

            auto thread = reinterpret_cast<lua_State*>(pos);

            if (!thread->userdata || thread->userdata->Script.expired())
                continue;

            if ((uintptr_t)thread->userdata->Script.lock().get() != script)
                continue;

            if (thread->global->mainthread != L->global->mainthread)
                continue;

            // Rank live threads ahead of finished/errored coroutines.
            const int coStatus = lua_costatus(L, thread);
            const bool dead = (coStatus == LUA_COFIN || coStatus == LUA_COERR);
            const bool envNames = ThreadEnvironmentNamesScript(L, thread, script);

            if (!dead)
            {
                if (envNames)
                    return thread;
                if (!fallbackLive)
                    fallbackLive = thread;
            }
            else
            {
                if (envNames && !fallbackDeadEnv)
                    fallbackDeadEnv = thread;
                if (!fallbackDead)
                    fallbackDead = thread;
            }
        }

        cur = next;
    }

    return fallbackLive ? fallbackLive : fallbackDeadEnv ? fallbackDeadEnv : fallbackDead;
}

int getsenv(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TUSERDATA);
    if (lua_objlen(L, 1) < sizeof(std::uintptr_t))
    {
        lua_pushnil(L);
        return 1;
    }

    auto script = *reinterpret_cast<std::uintptr_t*>(lua_touserdata(L, 1));
    if (!script)
    {
        lua_pushnil(L);
        return 1;
    }

    lua_getfield(L, 1, ("ClassName"));
    if (!lua_isstring(L, -1))
    {
        lua_pop(L, 1);
        lua_pushnil(L);
        return 1;
    }
    std::string className = lua_tostring(L, -1);
    lua_pop(L, 1);

    if (className != ("LocalScript") && className != ("Script"))
    {
        lua_pushnil(L);
        return 1;
    }

    lua_State* thread = FindScriptThread(L, script);
    if (!thread)
    {
        lua_pushnil(L);
        return 1;
    }

    luaC_threadbarrier(L);
    luaC_threadbarrier(thread);

    lua_pushvalue(thread, LUA_GLOBALSINDEX);
    lua_xmove(thread, L, 1);
    return 1;
}

int getscriptthread(lua_State* L)
{

    luaL_checktype(L, 1, LUA_TUSERDATA);

    auto script = *reinterpret_cast<std::uintptr_t*>(lua_touserdata(L, 1));
    if (!script)
    {
        lua_pushnil(L);
        return 1;
    }

    lua_getfield(L, 1, ("ClassName"));
    std::string className;
    if (lua_isstring(L, -1))
        className = lua_tostring(L, -1);
    lua_pop(L, 1);

    if (className != ("LocalScript") && className != ("ModuleScript") && className != ("Script") &&
        className != ("CoreScript"))
    {
        lua_pushnil(L);
        return 1;
    }

    lua_State* thread = FindScriptThread(L, script);
    if (!thread)
    {
        lua_pushnil(L);
        return 1;
    }

    lua_pushthread(thread);
    lua_xmove(thread, L, 1);
    return 1;
}
int checkcaller(lua_State* L)
{
    static int _c = 0;
    if (Oth::g_inTrampoline.load(std::memory_order_acquire))
        LOGF("TrampTrace", "checkcaller inTramp L=%p g_tramp=%d", L,
             Oth::g_trampolineGameThread.load(std::memory_order_acquire));
    if (Oth::g_trampolineGameThread.load(std::memory_order_acquire) > 0)
    {
        lua_pushboolean(L, false);
        return 1;
    }
    lua_State* Caller = L;
    if (lua_State* OriginalThread = Oth::GetOriginalThread(L))
        Caller = OriginalThread;
    if (Shared::ExploitThread && Caller == Shared::ExploitThread)
    {
        lua_pushboolean(L, true);
        return 1;
    }
    if (Caller && Caller->userdata)
    {
        // A live game script owns this thread. Its capability word can still
        // read as MaxCapabilities after an identity test, so ownership wins.
        if (!Caller->userdata->Script.expired())
        {
            lua_pushboolean(L, false);
            return 1;
        }
        if ((Caller->userdata->Capabilities & 0xFFFFFFFFFFFFFF00ULL) == 0xFFFFFFFFFFFFFF00ULL)
        {
            lua_pushboolean(L, true);
            return 1;
        }
    }
    lua_pushboolean(L, false);
    return 1;
}
bool ReadProtectedString(uintptr_t address, std::string& out)
{
    out.clear();

    static const size_t dataOffsets[] = {0x10, 0x18};
    static const size_t sizeOffsets[] = {0x28, 0x20};

    for (size_t dataOff : dataOffsets)
    {
        for (size_t sizeOff : sizeOffsets)
        {
            if (!HelperFuncs::CheckMemory(address + dataOff + sizeof(uintptr_t)))
                continue;
            if (!HelperFuncs::CheckMemory(address + sizeOff + sizeof(size_t)))
                continue;

            uintptr_t data = *reinterpret_cast<uintptr_t*>(address + dataOff);
            size_t len = *reinterpret_cast<size_t*>(address + sizeOff);

            if (len == 0 || len > 64 * 1024 * 1024)
                continue;

            if (!HelperFuncs::CheckMemory(data) || !HelperFuncs::CheckMemory(data + len - 1))
                continue;

            out.assign(reinterpret_cast<const char*>(data), len);
            return true;
        }
    }
    return false;
}

bool GetInstanceClassName(lua_State* L, int index, std::string& className)
{
    int top = lua_gettop(L);
    lua_getfield(L, index, ("ClassName"));
    if (!lua_isstring(L, -1))
    {
        lua_settop(L, top);
        return false;
    }

    const char* value = lua_tostring(L, -1);
    className = value ? value : ("");
    lua_settop(L, top);
    return true;
}

int getscriptclosure(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TUSERDATA);

    std::string className;
    if (!GetInstanceClassName(L, 1, className))
        return ScriptError(L, ("Invalid Instance"));

    if (className != ("ModuleScript") && className != ("LocalScript") && className != ("Script") &&
        className != ("CoreScript"))
        return ScriptError(L, ("Script expected"));

    void** userdata = static_cast<void**>(lua_touserdata(L, 1));
    if (!userdata || !*userdata || !Util::CheckMemory(reinterpret_cast<std::uintptr_t>(*userdata)))
        return ScriptError(L, ("Invalid Instance"));

    const std::uintptr_t script = reinterpret_cast<std::uintptr_t>(*userdata);

    if (!script)
        return ScriptError(L, ("Invalid Instance"));

    std::string decoded;
    std::string encrypted;
    bool found = false;
    try
    {
        found = FetchBytecodeWithRaw(script, className == ("ModuleScript"), decoded, &encrypted);
    }
    catch (...)
    {
        found = false;
    }

    if (!found || decoded.empty())
    {
        lua_pushnil(L);
        return 1;
    }

    // 0.751.0.7511608's LuaVMLoad expects the 8-byte plain marker followed by
    // the raw decoded Luau bytecode. The compare target moved in .rdata from
    // 0x6BC23F0 (0.751.0.7511605) to 0x6BC43F0 (+0x2000); the old address no
    // longer contains the marker in version-dad5a61e875c45b3.
    const uint64_t magic = *reinterpret_cast<const uint64_t*>(REBASE(0x6BC43F0));
    std::string payload;
    payload.resize(sizeof(magic) + decoded.size());
    std::memcpy(payload.data(), &magic, sizeof(magic));
    std::memcpy(payload.data() + sizeof(magic), decoded.data(), decoded.size());

    alignas(16) BytecodeSpan span{payload.data(), payload.size()};

    lua_State* thread = lua_newthread(L);
    if (!thread)
        return ScriptError(L, ("Failed to create thread"));

    const int thread_ref = lua_ref(L, -1);
    lua_pop(L, 1);

    luaL_sandboxthread(thread);
    task_scheduler::SetIdentity(thread, 8, false);

    lua_pushvalue(L, 1);
    lua_xmove(L, thread, 1);
    lua_setglobal(thread, ("script"));

    const int loadResult = Roblox::LuaVMLoad(thread, &span, ("getscriptclosure"), 0);

    if (loadResult != LUA_OK)
    {
        const char* error = lua_tostring(thread, -1);
        LOGF("Script", "getscriptclosure nil: luau_load=%d err=%s (class=%s len=%zu)", loadResult,
             error ? error : "<null>", className.c_str(), decoded.size());

        lua_settop(thread, 0);
        lua_unref(L, thread_ref);
        lua_pushnil(L);
        return 1;
    }

    if (!lua_isLfunction(thread, -1))
    {
        lua_settop(thread, 0);
        lua_unref(L, thread_ref);
        lua_pushnil(L);
        return 1;
    }

    Closure* closure = clvalue(luaA_toobject(thread, -1));

    if (!closure || closure->isC || !closure->l.p)
    {
        lua_settop(thread, 0);
        lua_unref(L, thread_ref);
        lua_pushnil(L);
        return 1;
    }

    task_scheduler::SetProtoCapabilities(closure->l.p, &MaxCapabilities);

    luaC_threadbarrier(L);
    lua_xmove(thread, L, 1);
    lua_settop(thread, 0);
    lua_unref(L, thread_ref);

    return 1;
}

typedef void(__fastcall* PushInstanceWeakPtrT)(lua_State* L, std::weak_ptr<uintptr_t>);
static PushInstanceWeakPtrT PushInstanceWeakPtr = (PushInstanceWeakPtrT)Roblox::PushInstance;

int getscriptfromfunction(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TFUNCTION);
    Closure* cl = clvalue(luaA_toobject(L, 1));
    if (!cl || cl->isC)
    {
        lua_pushnil(L);
        return 1;
    }
    LuaTable* env = SafeGetClosureEnv(cl);
    if (!env)
    {
        lua_pushnil(L);
        return 1;
    }
    PushTable(L, env);
    lua_rawgetfield(L, -1, ("script"));
    lua_remove(L, -2);
    return 1;
}

int getscriptfromthread(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TTHREAD);

    lua_State* thread = lua_tothread(L, 1);

    if (!thread || !thread->userdata || thread->userdata->Script.expired())
    {
        lua_pushnil(L);
        return 1;
    }

    auto script = thread->userdata->Script.lock();
    Roblox::InstanceBridge::Weak(L, script);

    return 1;
}

int getrunningscriptsv2(lua_State* L)
{
    const bool includeCore = lua_gettop(L) >= 1 && lua_toboolean(L, 1);
    CoreAnchors anchors;
    CaptureCoreAnchors(L, anchors);
    lua_newtable(L);
    int tableIndex = lua_gettop(L);
    int i = 0;
    std::unordered_map<std::shared_ptr<std::uintptr_t*>, bool> running_scripts = {};
    lua_rawcheckstack(L, 5);
    luaC_threadbarrier(L);
    lua_pushvalue(L, LUA_REGISTRYINDEX);
    lua_pushnil(L);
    while (lua_next(L, -2))
    {
        if (lua_isthread(L, -1))
        {
            lua_State* thread = lua_tothread(L, -1);
            if (thread && thread->userdata != nullptr && !thread->userdata->Script.expired())
            {
                if (thread->global->mainthread == L->global->mainthread)
                {
                    const auto script = *reinterpret_cast<std::shared_ptr<std::uintptr_t*>*>(&thread->userdata->Script);
                    if (!running_scripts.contains(script))
                    {
                        Roblox::InstanceBridge::SharedInstance(L, script);
                        lua_getfield(L, -1, ("ClassName"));
                        const char* className = lua_tostring(L, -1);
                        lua_pop(L, 1);

                        bool isValidScript = false;

                        if (className)
                        {
                            if (strcmp(className, ("LocalScript")) == 0 || strcmp(className, ("ModuleScript")) == 0)
                            {
                                isValidScript = true;
                            }
                            else if (strcmp(className, ("Script")) == 0)
                            {
                                lua_getfield(L, -1, ("RunContext"));
                                if (lua_type(L, -1) != LUA_TNIL)
                                {
                                    if (lua_isnumber(L, -1))
                                    {
                                        int runContext = lua_tointeger(L, -1);
                                        isValidScript = (runContext == 2);
                                    }
                                    else
                                    {
                                        lua_getfield(L, -1, ("Value"));
                                        if (lua_isnumber(L, -1))
                                        {
                                            int runContext = lua_tointeger(L, -1);
                                            isValidScript = (runContext == 2);
                                        }
                                        lua_pop(L, 1);
                                    }
                                }
                                lua_pop(L, 1);
                            }
                        }

                        if (isValidScript && (includeCore || !ScriptUnderCore(L, lua_gettop(L), anchors)))
                        {
                            running_scripts[script] = true;
                            lua_rawseti(L, tableIndex, ++i);
                        }
                        else
                        {
                            lua_pop(L, 1);
                        }
                    }
                }
            }
        }
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
    if (includeCore)
        AppendCoreScripts(L, tableIndex, i);
    return 1;
}

int getallthreads(lua_State* L)
{

    lua_newtable(L);
    int resultIdx = lua_gettop(L);
    int index = 0;

    global_State* g = L->global;
    if (!g)
        return 1;

    // Walk all GC pages and collect reachable threads
    GCPauseGuard gcPause(L);

    for (lua_Page* page = g->allgcopages; page; page = luaM_getnextpage(page))
    {
        char* start;
        char* end;
        int busy;
        int block;
        luaM_getpagewalkinfo(page, &start, &end, &busy, &block);

        for (char* pos = start; pos != end; pos += block)
        {
            GCObject* gco = reinterpret_cast<GCObject*>(pos);

            if (gco->gch.tt != LUA_TTHREAD || isdead(g, gco))
                continue;

            lua_State* thread = reinterpret_cast<lua_State*>(pos);
            if (!thread)
                continue;

            luaC_threadbarrier(L);
            lua_pushthread(thread);
            lua_xmove(thread, L, 1);

            index++;
            lua_rawseti(L, resultIdx, index);
        }
    }

    return 1;
}

namespace shaiscute
{
static const uint64_t K384[80] = {
    0x428a2f98d728ae22ULL, 0x7137449123ef65cdULL, 0xb5c0fbcfec4d3b2fULL, 0xe9b5dba58189dbbcULL, 0x3956c25bf348b538ULL,
    0x59f111f1b605d019ULL, 0x923f82a4af194f9bULL, 0xab1c5ed5da6d8118ULL, 0xd807aa98a3030242ULL, 0x12835b0145706fbeULL,
    0x243185be4ee4b28cULL, 0x550c7dc3d5ffb4e2ULL, 0x72be5d74f27b896fULL, 0x80deb1fe3b1696b1ULL, 0x9bdc06a725c71235ULL,
    0xc19bf174cf692694ULL, 0xe49b69c19ef14ad2ULL, 0xefbe4786384f25e3ULL, 0x0fc19dc68b8cd5b5ULL, 0x240ca1cc77ac9c65ULL,
    0x2de92c6f592b0275ULL, 0x4a7484aa6ea6e483ULL, 0x5cb0a9dcbd41fbd4ULL, 0x76f988da831153b5ULL, 0x983e5152ee66dfabULL,
    0xa831c66d2db43210ULL, 0xb00327c898fb213fULL, 0xbf597fc7beef0ee4ULL, 0xc6e00bf33da88fc2ULL, 0xd5a79147930aa725ULL,
    0x06ca6351e003826fULL, 0x142929670a0e6e70ULL, 0x27b70a8546d22ffcULL, 0x2e1b21385c26c926ULL, 0x4d2c6dfc5ac42aedULL,
    0x53380d139d95b3dfULL, 0x650a73548baf63deULL, 0x766a0abb3c77b2a8ULL, 0x81c2c92e47edaee6ULL, 0x92722c851482353bULL,
    0xa2bfe8a14cf10364ULL, 0xa81a664bbc423001ULL, 0xc24b8b70d0f89791ULL, 0xc76c51a30654be30ULL, 0xd192e819d6ef5218ULL,
    0xd69906245565a910ULL, 0xf40e35855771202aULL, 0x106aa07032bbd1b8ULL, 0x19a4c116b8d2d0c8ULL, 0x1e376c085141ab53ULL,
    0x2748774cdf8eeb99ULL, 0x34b0bcb5e19b48a8ULL, 0x391c0cb3c5c95a63ULL, 0x4ed8aa4ae3418acbULL, 0x5b9cca4f7763e373ULL,
    0x682e6ff3d6b2b8a3ULL, 0x748f82ee5defb2fcULL, 0x78a5636f43172f60ULL, 0x84c87814a1f0ab72ULL, 0x8cc702081a6439ecULL,
    0x90befffa23631e28ULL, 0xa4506cebde82bde9ULL, 0xbef9a3f7b2c67915ULL, 0xc67178f2e372532bULL, 0xca273eceea26619cULL,
    0xd186b8c721c0c207ULL, 0xeada7dd6cde0eb1eULL, 0xf57d4f7fee6ed178ULL, 0x06f067aa72176fbaULL, 0x0a637dc5a2c898a6ULL,
    0x113f9804bef90daeULL, 0x1b710b35131c471bULL, 0x28db77f523047d84ULL, 0x32caab7b40c72493ULL, 0x3c9ebe0a15c9bebcULL,
    0x431d67c49c100d4cULL, 0x4cc5d4becb3e42b6ULL, 0x597f299cfc657e2aULL, 0x5fcb6fab3ad6faecULL, 0x6c44198c4a475817ULL,
};
inline uint64_t rotr64(uint64_t x, int n)
{
    return (x >> n) | (x << (64 - n));
}
inline uint64_t ch(uint64_t e, uint64_t f, uint64_t g)
{
    return (e & f) ^ (~e & g);
}
inline uint64_t maj(uint64_t a, uint64_t b, uint64_t c)
{
    return (a & b) ^ (a & c) ^ (b & c);
}
inline uint64_t s0(uint64_t a)
{
    return rotr64(a, 28) ^ rotr64(a, 34) ^ rotr64(a, 39);
}
inline uint64_t s1(uint64_t e)
{
    return rotr64(e, 14) ^ rotr64(e, 18) ^ rotr64(e, 41);
}
inline uint64_t o0(uint64_t w)
{
    return rotr64(w, 1) ^ rotr64(w, 8) ^ (w >> 7);
}
inline uint64_t o1(uint64_t w)
{
    return rotr64(w, 19) ^ rotr64(w, 61) ^ (w >> 6);
}
} // namespace shaiscute

inline std::string shatobyfron(const std::string& msg)
{
    using namespace shaiscute;
    uint64_t h[8] = {
        0xcbbb9d5dc1059ed8ULL, 0x629a292a367cd507ULL, 0x9159015a3070dd17ULL, 0x152fecd8f70e5939ULL,
        0x67332667ffc00b31ULL, 0x8eb44a8768581511ULL, 0xdb0c2e0d64f98fa7ULL, 0x47b5481dbefa4fa4ULL,
    };

    uint64_t bitlen = (uint64_t)msg.size() * 8;
    std::vector<uint8_t> data(msg.begin(), msg.end());
    data.push_back(0x80);
    while (data.size() % 128 != 112)
        data.push_back(0x00);
    for (int i = 7; i >= 0; --i)
        data.push_back(0);
    for (int i = 7; i >= 0; --i)
        data.push_back((uint8_t)(bitlen >> (i * 8)));

    for (size_t chunk = 0; chunk < data.size(); chunk += 128)
    {
        uint64_t w[80] = {};
        for (int i = 0; i < 16; ++i)
        {
            w[i] = 0;
            for (int j = 0; j < 8; ++j)
                w[i] = (w[i] << 8) | data[chunk + i * 8 + j];
        }
        for (int i = 16; i < 80; ++i)
            w[i] = o1(w[i - 2]) + w[i - 7] + o0(w[i - 15]) + w[i - 16];

        uint64_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 80; ++i)
        {
            uint64_t t1 = hh + s1(e) + ch(e, f, g) + K384[i] + w[i];
            uint64_t t2 = s0(a) + maj(a, b, c);
            hh = g;
            g = f;
            f = e;
            e = d + t1;
            d = c;
            c = b;
            b = a;
            a = t1 + t2;
        }
        h[0] += a;
        h[1] += b;
        h[2] += c;
        h[3] += d;
        h[4] += e;
        h[5] += f;
        h[6] += g;
        h[7] += hh;
    }

    char buf[97];
    snprintf(buf, sizeof(buf), ("%016llx%016llx%016llx%016llx%016llx%016llx"), (unsigned long long)h[0],
             (unsigned long long)h[1], (unsigned long long)h[2], (unsigned long long)h[3], (unsigned long long)h[4],
             (unsigned long long)h[5]);
    return std::string(buf);
}

int getscripthash(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TUSERDATA);
    const char* typeName = luaL_typename(L, 1);
    if (!typeName || std::strcmp(typeName, "Instance") != 0)
        luaL_typeerrorL(L, 1, "Instance");

    void** userdata = static_cast<void**>(lua_touserdata(L, 1));
    if (!userdata || !*userdata || !Util::CheckMemory(reinterpret_cast<std::uintptr_t>(*userdata)))
        luaL_argerrorL(L, 1, "invalid instance");

    const std::uintptr_t script = reinterpret_cast<std::uintptr_t>(*userdata);

    const int top = lua_gettop(L);
    lua_getfield(L, 1, "ClassName");
    std::string className;
    if (lua_isstring(L, -1))
        className = lua_tostring(L, -1);
    lua_settop(L, top);

    if (!IsScriptClass(className))
        luaL_typeerrorL(L, 1, "LocalScript, ModuleScript or Script");

    std::string rawData;

    // Check if script has bytecode in engine
    std::string bytecode;
    bool hasBytecode = false;
    try
    {
        hasBytecode = FetchBytecode(script, className == "ModuleScript", bytecode) && !bytecode.empty();
    }
    catch (...)
    {
        hasBytecode = false;
    }

    if (hasBytecode)
    {
        rawData = std::move(bytecode);
    }
    else
    {
        // Check if Source property is set and non-empty (for cloned/in-memory scripts)
        lua_getfield(L, 1, "Source");
        if (lua_isstring(L, -1))
        {
            size_t len = 0;
            const char* src = lua_tolstring(L, -1, &len);
            if (src && len > 0)
            {
                rawData.assign(src, len);
            }
        }
        lua_pop(L, 1);
    }

    // If no bytecode and no source, return nil (per UNC standard)
    if (rawData.empty())
    {
        lua_pushnil(L);
        return 1;
    }

    std::string hash = shatobyfron(rawData);
    lua_pushlstring(L, hash.data(), hash.size());
    return 1;
}

// find the coroutine belonging to `script` and push its globals table —
// that table is the environment the module actually runs with
static bool PushThreadEnvForScript(lua_State* L, std::uintptr_t script)
{
    lua_State* thread = FindScriptThread(L, script);
    if (!thread)
        return false;

    luaC_threadbarrier(L);
    luaC_threadbarrier(thread);

    lua_pushvalue(thread, LUA_GLOBALSINDEX);
    lua_xmove(thread, L, 1);
    return true;
}

// every closure the module body creates carries the module's env — pull a
// Lua closure out of require()'s return value (function or export table)
// and getfenv it. C closures are skipped: theirs point at foreign envs.
static bool PushEnvFromExport(lua_State* L, int idx, int depth)
{
    if (idx < 0)
        idx = lua_gettop(L) + idx + 1;

    if (lua_isfunction(L, idx))
    {
        if (!lua_isLfunction(L, idx))
            return false;

        lua_getfenv(L, idx);
        if (lua_istable(L, -1))
            return true;

        lua_pop(L, 1);
        return false;
    }

    if (!lua_istable(L, idx) || depth <= 0)
        return false;

    lua_pushnil(L);
    while (lua_next(L, idx))
    {
        if (lua_isLfunction(L, -1))
        {
            lua_getfenv(L, -1);
            if (lua_istable(L, -1))
            {
                lua_remove(L, -2); // drop the closure
                lua_remove(L, -2); // drop the key
                return true;
            }
            lua_pop(L, 1);
        }
        else if (lua_istable(L, -1))
        {
            if (PushEnvFromExport(L, -1, depth - 1))
            {
                lua_remove(L, -2); // drop the nested table
                lua_remove(L, -2); // drop the key
                return true;
            }
        }

        lua_pop(L, 1);
    }

    return false;
}

int getmenv(lua_State* L)
{

    if (!lua_isuserdata(L, 1))
    {
        lua_pushnil(L);
        return 1;
    }

    lua_getfield(L, 1, "ClassName");
    const char* cn = lua_isstring(L, -1) ? lua_tostring(L, -1) : nullptr;
    lua_pop(L, 1);

    if (!cn || strcmp(cn, "ModuleScript") != 0)
    {
        lua_pushnil(L);
        return 1;
    }

    void** userdata = static_cast<void**>(lua_touserdata(L, 1));
    if (!userdata || !*userdata || !Util::CheckMemory(reinterpret_cast<std::uintptr_t>(*userdata)))
    {
        lua_pushnil(L);
        return 1;
    }

    const std::uintptr_t script = reinterpret_cast<std::uintptr_t>(*userdata);

    // 1) the module already ran — its coroutine still owns the real env
    if (PushThreadEnvForScript(L, script))
        return 1;

    // 2) load it (require caches, so this only runs the body once)
    lua_getglobal(L, "require");
    if (lua_isfunction(L, -1))
    {
        lua_pushvalue(L, 1);
        if (lua_pcall(L, 1, 1, 0) == 0)
        {
            // it just executed — its coroutine env is alive right now
            if (PushThreadEnvForScript(L, script))
            {
                lua_remove(L, -2);
                return 1;
            }

            // otherwise recover the env from a closure it returned
            if (PushEnvFromExport(L, -1, 4))
            {
                lua_remove(L, -2);
                return 1;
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

    // 3) last resort: env of the freshly loaded main chunk — a sandbox
    //    table that still proxies reads to the real globals, has `script`
    lua_pushcclosure(L, getscriptclosure, nullptr, 0);
    lua_pushvalue(L, 1);
    if (lua_pcall(L, 1, 1, 0) == 0)
    {
        if (lua_isfunction(L, -1))
        {
            lua_getfenv(L, -1);
            if (lua_istable(L, -1))
            {
                lua_remove(L, -2);
                return 1;
            }
            lua_pop(L, 1);
        }
        lua_pop(L, 1);
    }
    else
    {
        lua_pop(L, 1);
    }

    lua_pushnil(L);
    return 1;
}

namespace FilterGCUtils
{
inline bool lua_equal_tuff(lua_State* L, int a, int b)
{
    const int ta = lua_type(L, a);
    const int tb = lua_type(L, b);

    if (ta != tb)
        return false;

    if (ta == LUA_TNUMBER)
    {
        const lua_Number na = lua_tonumber(L, a);
        const lua_Number nb = lua_tonumber(L, b);

        if (std::isnan(na) && std::isnan(nb))
            return true;

        return na == nb;
    }

    return lua_equal(L, a, b);
}

inline bool tableHasKeys(lua_State* L, int tableIndex, int keysIndex)
{
    if (!lua_istable(L, keysIndex))
        return true;

    tableIndex = lua_absindex(L, tableIndex);
    keysIndex = lua_absindex(L, keysIndex);

    lua_pushnil(L);
    while (lua_next(L, keysIndex) != 0)
    {
        lua_pushvalue(L, -1);
        lua_rawget(L, tableIndex);
        const bool hasKey = !lua_isnil(L, -1);
        lua_pop(L, 2);

        if (!hasKey)
        {
            lua_pop(L, 1);
            return false;
        }
    }

    return true;
}

inline bool tvalue_equal_fast(const TValue* a, const TValue* b)
{
    if (!a || !b)
        return false;
    if (ttype(a) != ttype(b))
        return false;
    switch (ttype(a))
    {
    case LUA_TNIL:
        return true;
    case LUA_TBOOLEAN:
        return bvalue(a) == bvalue(b);
    case LUA_TNUMBER:
    {
        const double na = nvalue(a);
        const double nb = nvalue(b);
        return (na == nb) || (std::isnan(na) && std::isnan(nb));
    }
    case LUA_TSTRING:
        return tsvalue(a) == tsvalue(b);
    case LUA_TLIGHTUSERDATA:
        return pvalue(a) == pvalue(b);
    case LUA_TVECTOR:
    {
        const float* va = vvalue(a);
        const float* vb = vvalue(b);
        auto eqf = [](float x, float y) { return (x == y) || (std::isnan(x) && std::isnan(y)); };
        return eqf(va[0], vb[0]) && eqf(va[1], vb[1]) && eqf(va[2], vb[2]);
    }
    default:
        return gcvalue(a) == gcvalue(b);
    }
}

inline bool tableHasValues(lua_State* L, int tableIndex, int valuesIndex)
{
    if (!lua_istable(L, valuesIndex))
        return true;

    const TValue* tblObj = luaA_toobject(L, tableIndex);
    if (!tblObj || !ttistable(tblObj))
        return false;
    LuaTable* t = hvalue(tblObj);
    if (!t)
        return false;

    valuesIndex = lua_absindex(L, valuesIndex);
    const int arraySize = t->sizearray;
    const TValue* arr = t->array;
    const int nodeCount = sizenode(t);
    const LuaNode* nodes = t->node;

    lua_pushnil(L);
    while (lua_next(L, valuesIndex) != 0)
    {
        const TValue* wanted = luaA_toobject(L, -1);
        bool found = false;

        if (arr)
        {
            for (int i = 0; i < arraySize; ++i)
            {
                if (!ttisnil(&arr[i]) && tvalue_equal_fast(&arr[i], wanted))
                {
                    found = true;
                    break;
                }
            }
        }

        if (!found && nodes)
        {
            for (int i = 0; i < nodeCount; ++i)
            {
                const TValue* val = &nodes[i].val;
                if (!ttisnil(val) && tvalue_equal_fast(val, wanted))
                {
                    found = true;
                    break;
                }
            }
        }

        lua_pop(L, 1);
        if (!found)
        {
            lua_pop(L, 1); // pop key
            return false;
        }
    }

    return true;
}

inline bool tableHasKeyValuePairs(lua_State* L, int tableIndex, int pairsIndex)
{
    if (!lua_istable(L, pairsIndex))
        return true;

    tableIndex = lua_absindex(L, tableIndex);
    pairsIndex = lua_absindex(L, pairsIndex);

    lua_pushnil(L);
    while (lua_next(L, pairsIndex) != 0)
    {
        lua_pushvalue(L, -2);
        lua_rawget(L, tableIndex);
        const bool equal = lua_equal_tuff(L, -1, -2);
        lua_pop(L, 2);

        if (!equal)
        {
            lua_pop(L, 1);
            return false;
        }
    }

    return true;
}

inline bool tableHasMetatable(lua_State* L, int tableIndex, int expectedMT)
{
    if (lua_isnil(L, expectedMT))
        return true;

    const TValue* tblObj = luaA_toobject(L, tableIndex);
    const TValue* mtObj = luaA_toobject(L, expectedMT);
    if (tblObj && ttistable(tblObj) && mtObj && ttistable(mtObj))
        return hvalue(tblObj)->metatable == hvalue(mtObj);

    tableIndex = lua_absindex(L, tableIndex);
    expectedMT = lua_absindex(L, expectedMT);

    if (!lua_getmetatable(L, tableIndex))
        return false;

    const bool equal = lua_equal_tuff(L, -1, expectedMT);
    lua_pop(L, 1);
    return equal;
}

inline bool tableHasKeyTypes(lua_State* L, int tableIndex, int typesIndex)
{
    if (!lua_istable(L, typesIndex))
        return true;

    tableIndex = lua_absindex(L, tableIndex);
    typesIndex = lua_absindex(L, typesIndex);

    lua_pushnil(L);
    while (lua_next(L, typesIndex) != 0)
    {
        lua_pushvalue(L, -2);
        lua_rawget(L, tableIndex);

        // Stack: option key, option type string, value read from candidate.
        if (lua_isstring(L, -2))
        {
            const char* wanted = lua_tostring(L, -2);
            const char* actual = luaL_typename(L, -1);
            if (!wanted || !actual || strcmp(wanted, actual) != 0)
            {
                lua_pop(L, 3);
                return false;
            }
        }

        lua_pop(L, 2);
    }
    return true;
}

inline bool isExecutorThreadValue(lua_State* L, int idx)
{
    lua_State* thread = lua_tothread(L, idx);
    if (!thread)
        return false;
    return (Shared::ExploitThread && thread == Shared::ExploitThread) ||
           (thread->userdata &&
            (thread->userdata->Script.expired() || thread->userdata->Capabilities == Shared::MaxCapabilities));
}

inline std::string getFunctionName(lua_State* L, int funcIndex)
{
    funcIndex = lua_absindex(L, funcIndex);

    lua_Debug ar{};
    lua_pushvalue(L, funcIndex);
    if (lua_getinfo(L, -1, "n", &ar) && ar.name)
    {
        std::string result(ar.name);
        lua_pop(L, 1);
        return result;
    }
    lua_pop(L, 1);

    lua_pushvalue(L, funcIndex);
    const char* str = lua_tostring(L, -1);
    std::string result = str ? std::string(str) : "";
    lua_pop(L, 1);
    return result;
}

inline bool functionHasConstants(lua_State* L, Closure* cl, int constantsIndex)
{
    if (!lua_istable(L, constantsIndex))
        return true;
    if (!cl || cl->isC || !cl->l.p)
        return false;

    Proto* p = cl->l.p;
    const TValue* k = p->k;
    const int sizek = p->sizek;
    constantsIndex = lua_absindex(L, constantsIndex);

    lua_pushnil(L);
    while (lua_next(L, constantsIndex) != 0)
    {
        const TValue* wanted = luaA_toobject(L, -1);
        bool found = false;
        if (k && sizek > 0)
        {
            for (int i = 0; i < sizek; ++i)
            {
                const TValue* kv = &k[i];
                // debug.getconstants masks function/table constants as nil.
                if (kv->tt == LUA_TFUNCTION || kv->tt == LUA_TTABLE)
                    continue;
                if (tvalue_equal_fast(kv, wanted))
                {
                    found = true;
                    break;
                }
            }
        }
        lua_pop(L, 1);
        if (!found)
        {
            lua_pop(L, 1); // pop key
            return false;
        }
    }
    return true;
}

inline bool functionHasUpvalues(lua_State* L, Closure* cl, int upvaluesIndex)
{
    if (!lua_istable(L, upvaluesIndex))
        return true;
    if (!cl || cl->isC)
        return false;

    upvaluesIndex = lua_absindex(L, upvaluesIndex);

    lua_pushnil(L);
    while (lua_next(L, upvaluesIndex) != 0)
    {
        const TValue* wanted = luaA_toobject(L, -1);
        bool found = false;
        for (int i = 0; i < cl->nupvalues; ++i)
        {
            const TValue* uv = &cl->l.uprefs[i];
            if (ttisupval(uv))
            {
                UpVal* u = upvalue(uv);
                if (!u || !u->v)
                    continue;
                uv = u->v;
            }
            if (tvalue_equal_fast(uv, wanted))
            {
                found = true;
                break;
            }
        }
        lua_pop(L, 1);
        if (!found)
        {
            lua_pop(L, 1); // pop key
            return false;
        }
    }
    return true;
}
} // namespace FilterGCUtils

inline int filtergc(lua_State* L)
{
    ScopedPerfTimer perfTimer("filtergc");
    luaL_checkany(L, 1);

    constexpr int filterOptions = 2;
    const bool returnOne = lua_toboolean(L, 3);

    if (lua_isfunction(L, 1))
    {
        lua_newtable(L);
        const int matchesIndex = lua_gettop(L);
        int matchCount = 0;

        PushGCObjects(L, true);
        const int gcTable = lua_gettop(L);
        const int gcCount = lua_objlen(L, gcTable);

        for (int i = 1; i <= gcCount; ++i)
        {
            lua_rawgeti(L, gcTable, i);
            if (lua_isnil(L, -1))
            {
                lua_pop(L, 1);
                continue;
            }

            lua_pushvalue(L, 1);
            lua_pushvalue(L, -2);

            if (lua_pcall(L, 1, 1, 0) == 0)
            {
                if (lua_toboolean(L, -1))
                {
                    lua_pop(L, 1);
                    lua_pushvalue(L, -1);
                    lua_rawseti(L, matchesIndex, ++matchCount);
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

            lua_pop(L, 1);
        }

        lua_pop(L, 1);
        return 1;
    }

    const char* filterType = luaL_checkstring(L, 1);

    if (!lua_isnoneornil(L, filterOptions))
        luaL_checktype(L, filterOptions, LUA_TTABLE);

    lua_newtable(L);
    const int matchesIndex = lua_gettop(L);
    int matchCount = 0;

    const bool hasOptions = lua_istable(L, filterOptions);

    if (strcmp(filterType, "table") == 0)
    {
        int keysIdx = 0, valuesIdx = 0, kvpIdx = 0, metaIdx = 0, keyTypesIdx = 0;
        if (hasOptions)
        {
            auto fetchOpt = [&](const char* name) -> int
            {
                lua_getfield(L, filterOptions, name);
                if (!lua_isnil(L, -1))
                    return lua_gettop(L);
                lua_pop(L, 1);
                return 0;
            };
            keysIdx = fetchOpt("Keys");
            valuesIdx = fetchOpt("Values");
            kvpIdx = fetchOpt("KeyValuePairs");
            metaIdx = fetchOpt("Metatable");
            keyTypesIdx = fetchOpt("KeyTypes");
        }

        GCPauseGuard gcGuard(L);
        const std::vector<GCObject*> tableObjects = CollectGCObjectsOfType(L, LUA_TTABLE);

        for (GCObject* gcObj : tableObjects)
        {
            PushGCObjectRaw(L, gcObj, LUA_TTABLE);
            bool passed = true;
            const int currentTable = lua_gettop(L);

            if (passed && metaIdx)
                passed = FilterGCUtils::tableHasMetatable(L, currentTable, metaIdx);
            if (passed && keysIdx)
                passed = FilterGCUtils::tableHasKeys(L, currentTable, keysIdx);
            if (passed && kvpIdx)
                passed = FilterGCUtils::tableHasKeyValuePairs(L, currentTable, kvpIdx);
            if (passed && keyTypesIdx)
                passed = FilterGCUtils::tableHasKeyTypes(L, currentTable, keyTypesIdx);
            if (passed && valuesIdx)
                passed = FilterGCUtils::tableHasValues(L, currentTable, valuesIdx);

            if (passed)
            {
                if (returnOne)
                    return 1;
                lua_pushvalue(L, currentTable);
                lua_rawseti(L, matchesIndex, ++matchCount);
            }

            lua_pop(L, 1);
        }

        lua_settop(L, matchesIndex);
    }
    else if (strcmp(filterType, "function") == 0)
    {
        bool ignoreExecutor = true;
        bool hasIsCClosure = false, wantCClosure = false;
        const char* requiredName = nullptr;
        bool hasProtoCount = false;
        int wantProtoCount = 0;
        bool hasParamCount = false;
        int wantParamCount = 0;
        bool hasUpvalueCount = false;
        int wantUpvalueCount = 0;
        bool hasConstantCount = false;
        int wantConstantCount = 0;
        bool hasIsVariadic = false, wantVariadic = false;
        int scriptIdx = 0, constantsIdx = 0, upvaluesIdx = 0;
        int environmentIdx = 0;
        bool hasStartLine = false;
        int wantStartLine = 0;
        const char* requiredSource = nullptr;
        const char* requiredHash = nullptr;
        bool hasHash = false;

        if (hasOptions)
        {
            lua_getfield(L, filterOptions, "IgnoreExecutor");
            if (!lua_isnil(L, -1))
                ignoreExecutor = lua_toboolean(L, -1) != 0;
            lua_pop(L, 1);

            lua_getfield(L, filterOptions, "IsCClosure");
            if (!lua_isnil(L, -1))
            {
                hasIsCClosure = true;
                wantCClosure = lua_toboolean(L, -1) != 0;
            }
            lua_pop(L, 1);

            lua_getfield(L, filterOptions, "ProtoCount");
            if (lua_isnumber(L, -1))
            {
                hasProtoCount = true;
                wantProtoCount = static_cast<int>(lua_tointeger(L, -1));
            }
            lua_pop(L, 1);

            lua_getfield(L, filterOptions, "ParameterCount");
            if (lua_isnumber(L, -1))
            {
                hasParamCount = true;
                wantParamCount = static_cast<int>(lua_tointeger(L, -1));
            }
            lua_pop(L, 1);

            lua_getfield(L, filterOptions, "UpvalueCount");
            if (lua_isnumber(L, -1))
            {
                hasUpvalueCount = true;
                wantUpvalueCount = static_cast<int>(lua_tointeger(L, -1));
            }
            lua_pop(L, 1);

            lua_getfield(L, filterOptions, "ConstantCount");
            if (lua_isnumber(L, -1))
            {
                hasConstantCount = true;
                wantConstantCount = static_cast<int>(lua_tointeger(L, -1));
            }
            lua_pop(L, 1);

            lua_getfield(L, filterOptions, "IsVariadic");
            if (!lua_isnil(L, -1))
            {
                hasIsVariadic = true;
                wantVariadic = lua_toboolean(L, -1) != 0;
            }
            lua_pop(L, 1);

            // Keep string/table options pinned on stack until after the loop.
            lua_getfield(L, filterOptions, "Name");
            if (!lua_isnil(L, -1))
                requiredName = lua_tostring(L, -1);
            else
                lua_pop(L, 1);

            lua_getfield(L, filterOptions, "Hash");
            if (!lua_isnil(L, -1))
            {
                hasHash = true;
                requiredHash = lua_tostring(L, -1);
            }
            else
            {
                lua_pop(L, 1);
            }

            lua_getfield(L, filterOptions, "Script");
            if (!lua_isnil(L, -1))
                scriptIdx = lua_gettop(L);
            else
                lua_pop(L, 1);

            lua_getfield(L, filterOptions, "Environment");
            if (lua_istable(L, -1))
                environmentIdx = lua_gettop(L);
            else
                lua_pop(L, 1);

            lua_getfield(L, filterOptions, "StartLine");
            if (lua_isnumber(L, -1))
            {
                hasStartLine = true;
                wantStartLine = static_cast<int>(lua_tointeger(L, -1));
            }
            lua_pop(L, 1);

            lua_getfield(L, filterOptions, "Source");
            if (lua_isstring(L, -1))
                requiredSource = lua_tostring(L, -1);
            else
                lua_pop(L, 1);

            lua_getfield(L, filterOptions, "Constants");
            if (!lua_isnil(L, -1))
                constantsIdx = lua_gettop(L);
            else
                lua_pop(L, 1);

            lua_getfield(L, filterOptions, "Upvalues");
            if (!lua_isnil(L, -1))
                upvaluesIdx = lua_gettop(L);
            else
                lua_pop(L, 1);
        }

        const bool requiresLClosure = hasHash || constantsIdx != 0 || upvaluesIdx != 0 || hasConstantCount;

        GCPauseGuard gcGuard(L);
        const std::vector<GCObject*> functionObjects = CollectGCObjectsOfType(L, LUA_TFUNCTION);
        std::unordered_map<const Proto*, std::string> protoHashCache;
        std::vector<unsigned char> protoScratch;
        if (hasHash)
        {
            protoHashCache.reserve(256);
            protoScratch.reserve(1024);
        }

        for (GCObject* gcObj : functionObjects)
        {
            Closure* currentClosure = reinterpret_cast<Closure*>(gcObj);
            const bool isCClosure = currentClosure->isC != 0;
            bool passed = true;

            if (hasIsCClosure && isCClosure != wantCClosure)
                passed = false;
            else if (isCClosure && requiresLClosure)
                passed = false;
            else if (ignoreExecutor && Closures::IsExecutorClosure(currentClosure))
                passed = false;
            else if (hasUpvalueCount && currentClosure->nupvalues != wantUpvalueCount)
                passed = false;

            if (passed && !isCClosure && currentClosure->l.p)
            {
                Proto* p = currentClosure->l.p;
                if (hasProtoCount && p->sizep != wantProtoCount)
                    passed = false;
                else if (hasParamCount && p->numparams != wantParamCount)
                    passed = false;
                else if (hasIsVariadic && (p->is_vararg != 0) != wantVariadic)
                    passed = false;
                else if (hasConstantCount && p->sizek != wantConstantCount)
                    passed = false;
            }

            if (passed && requiredName)
            {
                const char* fnName = nullptr;
                if (isCClosure)
                {
                    TString* ts = currentClosure->c.debugname;
                    fnName = ts ? getstr(ts) : nullptr;
                }
                else if (currentClosure->l.p)
                {
                    TString* ts = currentClosure->l.p->debugname;
                    fnName = ts ? getstr(ts) : nullptr;
                }
                passed = fnName && std::strstr(fnName, requiredName) != nullptr;
            }

            if (passed && scriptIdx)
            {
                PushGCObjectRaw(L, gcObj, LUA_TFUNCTION);
                const int currentFunc = lua_gettop(L);
                lua_getfenv(L, currentFunc);
                lua_getfield(L, -1, ("script"));
                passed = FilterGCUtils::lua_equal_tuff(L, -1, scriptIdx);
                lua_pop(L, 3);
            }

            if (passed && hasHash)
            {
                const Proto* proto = currentClosure->l.p;
                const auto cached = protoHashCache.find(proto);
                std::string hash;
                if (cached != protoHashCache.end())
                {
                    hash = cached->second;
                }
                else
                {
                    protoScratch.clear();
                    Crypt::appendProtoBytes(proto, protoScratch);
                    hash = shatobyfron(
                        std::string(reinterpret_cast<const char*>(protoScratch.data()), protoScratch.size()));
                    protoHashCache.emplace(proto, hash);
                }
                passed = requiredHash && hash == requiredHash;
            }

            if (passed && (hasStartLine || requiredSource))
            {
                int line = -1;
                char shortBuf[64];
                const char* sourceName = "[C]";
                if (!isCClosure && currentClosure->l.p)
                {
                    const Proto* p = currentClosure->l.p;
                    line = p->linedefined;
                    if (p->source)
                        sourceName = luaO_chunkid(shortBuf, sizeof(shortBuf), getstr(p->source), p->source->len);
                    else
                        sourceName = "";
                }
                if (hasStartLine && line != wantStartLine)
                    passed = false;
                if (passed && requiredSource && std::strcmp(sourceName, requiredSource) != 0)
                    passed = false;
            }

            if (passed && environmentIdx)
            {
                PushGCObjectRaw(L, gcObj, LUA_TFUNCTION);
                const int funcIdx = lua_gettop(L);
                lua_getfenv(L, funcIdx);
                passed = FilterGCUtils::lua_equal_tuff(L, -1, environmentIdx);
                lua_pop(L, 2);
            }

            if (passed && constantsIdx)
                passed = FilterGCUtils::functionHasConstants(L, currentClosure, constantsIdx);

            if (passed && upvaluesIdx)
                passed = FilterGCUtils::functionHasUpvalues(L, currentClosure, upvaluesIdx);

            if (passed)
            {
                PushGCObjectRaw(L, gcObj, LUA_TFUNCTION);
                if (returnOne)
                    return 1;
                lua_rawseti(L, matchesIndex, ++matchCount);
            }
        }

        lua_settop(L, matchesIndex);
    }
    else if (strcmp(filterType, "thread") == 0)
    {
        bool ignoreExecutor = true;
        if (hasOptions)
        {
            lua_getfield(L, filterOptions, "IgnoreExecutor");
            if (!lua_isnil(L, -1))
                ignoreExecutor = lua_toboolean(L, -1) != 0;
            lua_pop(L, 1);
        }

        GCPauseGuard gcGuard(L);
        const std::vector<GCObject*> threadObjects = CollectGCObjectsOfType(L, LUA_TTHREAD);
        for (GCObject* gcObj : threadObjects)
        {
            PushGCObjectRaw(L, gcObj, LUA_TTHREAD);
            const bool passed = !(ignoreExecutor && FilterGCUtils::isExecutorThreadValue(L, lua_gettop(L)));
            if (passed)
            {
                if (returnOne)
                    return 1;
                lua_pushvalue(L, -1);
                lua_rawseti(L, matchesIndex, ++matchCount);
            }
            lua_pop(L, 1);
        }
        lua_settop(L, matchesIndex);
    }
    else if (strcmp(filterType, "userdata") == 0)
    {
        const char* wantTypeof = nullptr;
        bool hasMetaOpt = false, wantMeta = false;
        int metaKeysIdx = 0;

        if (hasOptions)
        {
            lua_getfield(L, filterOptions, "HasMetatable");
            if (!lua_isnil(L, -1))
            {
                hasMetaOpt = true;
                wantMeta = lua_toboolean(L, -1) != 0;
            }
            lua_pop(L, 1);

            lua_getfield(L, filterOptions, "Typeof");
            if (lua_isstring(L, -1))
                wantTypeof = lua_tostring(L, -1);
            else
                lua_pop(L, 1);

            lua_getfield(L, filterOptions, "MetatableKeys");
            if (lua_istable(L, -1))
                metaKeysIdx = lua_gettop(L);
            else
                lua_pop(L, 1);
        }

        GCPauseGuard gcGuard(L);
        const std::vector<GCObject*> userdataObjects = CollectGCObjectsOfType(L, LUA_TUSERDATA);
        for (GCObject* gcObj : userdataObjects)
        {
            PushGCObjectRaw(L, gcObj, LUA_TUSERDATA);
            bool passed = true;
            const int currentUd = lua_gettop(L);

            if (wantTypeof)
                passed = strcmp(wantTypeof, luaL_typename(L, currentUd)) == 0;

            if (passed && hasMetaOpt)
            {
                const bool has = lua_getmetatable(L, currentUd) != 0;
                if (has)
                    lua_pop(L, 1);
                passed = has == wantMeta;
            }

            if (passed && metaKeysIdx)
            {
                if (!lua_getmetatable(L, currentUd))
                {
                    passed = false;
                }
                else
                {
                    const int mtIdx = lua_gettop(L);
                    lua_pushnil(L);
                    while (lua_next(L, metaKeysIdx) != 0)
                    {
                        if (passed)
                        {
                            lua_pushvalue(L, -1);
                            lua_rawget(L, mtIdx);
                            if (lua_isnil(L, -1))
                                passed = false;
                            lua_pop(L, 1);
                        }
                        lua_pop(L, 1);
                    }
                    lua_pop(L, 1);
                }
            }

            if (passed)
            {
                if (returnOne)
                    return 1;
                lua_pushvalue(L, currentUd);
                lua_rawseti(L, matchesIndex, ++matchCount);
            }
            lua_pop(L, 1);
        }
        lua_settop(L, matchesIndex);
    }
    else
    {
        luaL_error(L, ("Expected type 'function', 'table', 'thread' or 'userdata', got '%s'"), filterType);
    }

    if (returnOne)
    {
        lua_pushnil(L);
        return 1;
    }

    return 1;
}
int isexecutorthread(lua_State* L)
{
    lua_State* target = L;
    if (!lua_isnoneornil(L, 1))
    {
        luaL_checktype(L, 1, LUA_TTHREAD);
        target = lua_tothread(L, 1);
    }

    if (!target)
    {
        lua_pushboolean(L, 0);
        return 1;
    }

    bool isOurs =
        (Shared::ExploitThread && target == Shared::ExploitThread) ||
        (target->userdata && (target->userdata->Script.expired() || target->userdata->Capabilities == MaxCapabilities));

    lua_pushboolean(L, isOurs ? 1 : 0);
    return 1;
}

// iscorescript(value)
//
// Accepts a script Instance (or a thread, resolved to its script) and
// reports whether it belongs to Roblox's CoreScripts by walking the
// instance's full name. Core scripts live under CoreGui / CorePackages, so
// a prefix test is enough and avoids a costly ancestry walk per call.
int iscorescript(lua_State* L)
{
    luaL_checkany(L, 1);

    // Resolve a thread to the script that owns it.
    if (lua_isthread(L, 1))
    {
        getscriptthread(L);
        if (lua_isnil(L, -1))
        {
            lua_pushboolean(L, 0);
            return 1;
        }
        lua_replace(L, 1);
    }

    if (!lua_isuserdata(L, 1))
    {
        lua_pushboolean(L, 0);
        return 1;
    }

    const int top = lua_gettop(L);

    lua_getfield(L, 1, ("ClassName"));
    const bool isScript =
        lua_isstring(L, -1) &&
        (!strcmp(lua_tostring(L, -1), ("LocalScript")) || !strcmp(lua_tostring(L, -1), ("ModuleScript")) ||
         !strcmp(lua_tostring(L, -1), ("Script")) || !strcmp(lua_tostring(L, -1), ("CoreScript")));
    lua_settop(L, top);

    if (!isScript)
    {
        lua_pushboolean(L, 0);
        return 1;
    }

    // Descends from CoreGui / CorePackages?
    bool core = false;
    lua_getfield(L, 1, ("Parent"));
    int depth = 0;
    while (lua_isuserdata(L, -1) && depth++ < 64)
    {
        lua_getglobal(L, ("game"));
        if (lua_equal(L, -1, -2))
        {
            lua_pop(L, 2);
            break;
        }
        lua_pop(L, 1);

        lua_getfield(L, -1, ("Name"));
        if (lua_isstring(L, -1))
        {
            const char* name = lua_tostring(L, -1);
            // A user-created script parented straight to CoreGui is not a core
            // script. Roblox's own modules live below CoreGui.RobloxGui or in
            // CorePackages, so only those containers qualify.
            if (!strcmp(name, ("CorePackages")) || !strcmp(name, ("RobloxGui")))
            {
                core = true;
                lua_pop(L, 2);
                break;
            }
        }
        lua_pop(L, 1);

        lua_getfield(L, -1, ("Parent"));
        lua_remove(L, -2);
    }

    lua_settop(L, top);
    lua_pushboolean(L, core ? 1 : 0);
    return 1;
}

int getscriptglobals(lua_State* L)
{
    if (lua_isnoneornil(L, 1))
    {
        lua_pushvalue(L, LUA_GLOBALSINDEX);
        return 1;
    }

    if (lua_isthread(L, 1))
    {
        lua_State* th = lua_tothread(L, 1);
        if (!th)
        {
            lua_pushnil(L);
            return 1;
        }
        if (th == L)
        {
            lua_pushvalue(L, LUA_GLOBALSINDEX);
            return 1;
        }
        lua_pushvalue(th, LUA_GLOBALSINDEX);
        lua_xmove(th, L, 1);
        return 1;
    }

    if (lua_isfunction(L, 1))
    {
        lua_getfenv(L, 1);
        return 1;
    }

    if (lua_isuserdata(L, 1))
        return getsenv(L);

    luaL_argerror(L, 1, "expected script, thread, function, or nil");
    return 0;
}

static int EvalFilterObject(lua_State* L, int filterIdx, int argStart, int argCount)
{
    filterIdx = lua_absindex(L, filterIdx);
    if (lua_isfunction(L, filterIdx))
    {
        lua_rawcheckstack(L, argCount + 1);
        lua_pushvalue(L, filterIdx);
        for (int i = 0; i < argCount; ++i)
            lua_pushvalue(L, argStart + i);
        if (lua_pcall(L, argCount, 1, 0) != LUA_OK)
        {
            lua_pop(L, 1);
            return 0;
        }
        const int res = lua_toboolean(L, -1);
        lua_pop(L, 1);
        return res;
    }
    if (!lua_istable(L, filterIdx))
        return 0;
    lua_getfield(L, filterIdx, "Matches");
    if (!lua_isfunction(L, -1))
    {
        lua_pop(L, 1);
        return 0;
    }
    lua_rawcheckstack(L, argCount + 2);
    lua_pushvalue(L, filterIdx);
    for (int i = 0; i < argCount; ++i)
        lua_pushvalue(L, argStart + i);
    if (lua_pcall(L, argCount + 1, 1, 0) != LUA_OK)
    {
        lua_pop(L, 1);
        return 0;
    }
    const int res = lua_toboolean(L, -1);
    lua_pop(L, 1);
    return res;
}

static int FilterCallTrampoline(lua_State* L)
{
    lua_getfield(L, 1, "Matches");
    if (!lua_isfunction(L, -1))
    {
        lua_pop(L, 1);
        lua_pushboolean(L, 0);
        return 1;
    }
    const int top = lua_gettop(L);
    lua_insert(L, 1);
    lua_call(L, top - 1, 1);
    return 1;
}

static void AttachFilterMeta(lua_State* L, int tblIdx)
{
    tblIdx = lua_absindex(L, tblIdx);
    lua_newtable(L);
    lua_pushcfunction(L, FilterCallTrampoline, "filter_call");
    lua_setfield(L, -2, "__call");
    lua_setmetatable(L, tblIdx);
}

static int AnyFilterMatches(lua_State* L)
{
    const int top = lua_gettop(L);
    lua_getfield(L, 1, "Filters");
    if (!lua_istable(L, -1))
    {
        lua_pop(L, 1);
        lua_pushboolean(L, 0);
        return 1;
    }
    const int listIdx = lua_gettop(L);
    const int n = static_cast<int>(lua_objlen(L, listIdx));
    for (int i = 1; i <= n; ++i)
    {
        lua_rawgeti(L, listIdx, i);
        const int ok = EvalFilterObject(L, -1, 2, top - 1);
        lua_pop(L, 1);
        if (ok)
        {
            lua_pop(L, 1);
            lua_pushboolean(L, 1);
            return 1;
        }
    }
    lua_pop(L, 1);
    lua_pushboolean(L, 0);
    return 1;
}

static int AllFilterMatches(lua_State* L)
{
    const int top = lua_gettop(L);
    lua_getfield(L, 1, "Filters");
    if (!lua_istable(L, -1))
    {
        lua_pop(L, 1);
        lua_pushboolean(L, 0);
        return 1;
    }
    const int listIdx = lua_gettop(L);
    const int n = static_cast<int>(lua_objlen(L, listIdx));
    for (int i = 1; i <= n; ++i)
    {
        lua_rawgeti(L, listIdx, i);
        const int ok = EvalFilterObject(L, -1, 2, top - 1);
        lua_pop(L, 1);
        if (!ok)
        {
            lua_pop(L, 1);
            lua_pushboolean(L, 0);
            return 1;
        }
    }
    lua_pop(L, 1);
    lua_pushboolean(L, 1);
    return 1;
}

static int NotFilterMatches(lua_State* L)
{
    const int top = lua_gettop(L);
    lua_getfield(L, 1, "Filter");
    const int ok = EvalFilterObject(L, -1, 2, top - 1);
    lua_pop(L, 1);
    lua_pushboolean(L, ok ? 0 : 1);
    return 1;
}

static int TypeFilterMatches(lua_State* L)
{
    lua_getfield(L, 1, "ArgIndex");
    const int argIdx = static_cast<int>(lua_tointeger(L, -1));
    lua_pop(L, 1);
    lua_getfield(L, 1, "ExpectedType");
    const char* expected = lua_tostring(L, -1);
    lua_pop(L, 1);
    const int targetStack = 1 + argIdx;
    if (!expected || argIdx < 1 || targetStack > lua_gettop(L))
    {
        lua_pushboolean(L, 0);
        return 1;
    }
    const char* actual = luaL_typename(L, targetStack);
    lua_pushboolean(L, actual && std::strcmp(actual, expected) == 0);
    return 1;
}

static int NamecallFilterMatches(lua_State* L)
{
    lua_getfield(L, 1, "Method");
    const char* expected = lua_tostring(L, -1);
    lua_pop(L, 1);
    const char* actual = lua_namecallatom(L, nullptr);
    lua_pushboolean(L, expected && actual && std::strcmp(actual, expected) == 0);
    return 1;
}

static int InstanceFilterMatches(lua_State* L)
{
    lua_getfield(L, 1, "ArgIndex");
    const int argIdx = static_cast<int>(lua_tointeger(L, -1));
    lua_pop(L, 1);
    lua_getfield(L, 1, "ClassName");
    const char* className = lua_tostring(L, -1);
    lua_pop(L, 1);
    const int targetStack = 1 + argIdx;
    if (!className || argIdx < 1 || targetStack > lua_gettop(L) || !lua_isuserdata(L, targetStack))
    {
        lua_pushboolean(L, 0);
        return 1;
    }
    const char* tn = luaL_typename(L, targetStack);
    if (!tn || std::strcmp(tn, "Instance") != 0)
    {
        lua_pushboolean(L, 0);
        return 1;
    }
    lua_getfield(L, targetStack, "IsA");
    if (!lua_isfunction(L, -1))
    {
        lua_pop(L, 1);
        lua_pushboolean(L, 0);
        return 1;
    }
    lua_pushvalue(L, targetStack);
    lua_pushstring(L, className);
    if (lua_pcall(L, 2, 1, 0) != LUA_OK)
    {
        lua_pop(L, 1);
        lua_pushboolean(L, 0);
        return 1;
    }
    const int ok = lua_toboolean(L, -1);
    lua_pop(L, 1);
    lua_pushboolean(L, ok);
    return 1;
}

static int UserdataFilterMatches(lua_State* L)
{
    lua_getfield(L, 1, "ArgIndex");
    const int argIdx = static_cast<int>(lua_tointeger(L, -1));
    lua_pop(L, 1);
    const int targetStack = 1 + argIdx;
    lua_pushboolean(L, argIdx >= 1 && targetStack <= lua_gettop(L) && lua_type(L, targetStack) == LUA_TUSERDATA);
    return 1;
}

static int ArgFilterMatches(lua_State* L)
{
    lua_getfield(L, 1, "ArgIndex");
    const int argIdx = static_cast<int>(lua_tointeger(L, -1));
    lua_pop(L, 1);
    const int targetStack = 1 + argIdx;
    if (argIdx < 1 || targetStack > lua_gettop(L))
    {
        lua_pushboolean(L, 0);
        return 1;
    }
    lua_getfield(L, 1, "Value");
    const int eq = lua_equal(L, targetStack, -1);
    lua_pop(L, 1);
    lua_pushboolean(L, eq);
    return 1;
}

static int BuildMultiFilter(lua_State* L, const char* kind, lua_CFunction matchFn)
{
    const int argc = lua_gettop(L);
    lua_newtable(L);
    const int outIdx = lua_gettop(L);
    lua_pushstring(L, kind);
    lua_setfield(L, outIdx, "Type");
    lua_newtable(L);
    const int listIdx = lua_gettop(L);
    if (argc == 1 && lua_istable(L, 1) && !lua_getmetatable(L, 1))
    {
        const int n = static_cast<int>(lua_objlen(L, 1));
        for (int i = 1; i <= n; ++i)
        {
            lua_rawgeti(L, 1, i);
            lua_rawseti(L, listIdx, i);
        }
    }
    else
    {
        if (argc == 1 && lua_istable(L, 1))
            lua_pop(L, 1);
        for (int i = 1; i <= argc; ++i)
        {
            lua_pushvalue(L, i);
            lua_rawseti(L, listIdx, i);
        }
    }
    lua_setfield(L, outIdx, "Filters");
    lua_pushcfunction(L, matchFn, kind);
    lua_setfield(L, outIdx, "Matches");
    AttachFilterMeta(L, outIdx);
    return 1;
}

static int AnyFilter_new(lua_State* L)
{
    return BuildMultiFilter(L, "AnyFilter", AnyFilterMatches);
}

static int AllFilter_new(lua_State* L)
{
    return BuildMultiFilter(L, "AllFilter", AllFilterMatches);
}

static int NotFilter_new(lua_State* L)
{
    luaL_checkany(L, 1);
    lua_newtable(L);
    const int outIdx = lua_gettop(L);
    lua_pushstring(L, "NotFilter");
    lua_setfield(L, outIdx, "Type");
    lua_pushvalue(L, 1);
    lua_setfield(L, outIdx, "Filter");
    lua_pushcfunction(L, NotFilterMatches, "NotFilter");
    lua_setfield(L, outIdx, "Matches");
    AttachFilterMeta(L, outIdx);
    return 1;
}

static int TypeFilter_new(lua_State* L)
{
    const int argIdx = luaL_checkinteger(L, 1);
    const char* typeName = luaL_checkstring(L, 2);
    lua_newtable(L);
    const int outIdx = lua_gettop(L);
    lua_pushstring(L, "TypeFilter");
    lua_setfield(L, outIdx, "Type");
    lua_pushinteger(L, argIdx);
    lua_setfield(L, outIdx, "ArgIndex");
    lua_pushstring(L, typeName);
    lua_setfield(L, outIdx, "ExpectedType");
    lua_pushcfunction(L, TypeFilterMatches, "TypeFilter");
    lua_setfield(L, outIdx, "Matches");
    AttachFilterMeta(L, outIdx);
    return 1;
}

static int NamecallFilter_new(lua_State* L)
{
    const char* method = luaL_checkstring(L, 1);
    lua_newtable(L);
    const int outIdx = lua_gettop(L);
    lua_pushstring(L, "NamecallFilter");
    lua_setfield(L, outIdx, "Type");
    lua_pushstring(L, method);
    lua_setfield(L, outIdx, "Method");
    lua_pushcfunction(L, NamecallFilterMatches, "NamecallFilter");
    lua_setfield(L, outIdx, "Matches");
    AttachFilterMeta(L, outIdx);
    return 1;
}

static int InstanceFilter_new(lua_State* L)
{
    const int argIdx = luaL_checkinteger(L, 1);
    const char* className = luaL_checkstring(L, 2);
    lua_newtable(L);
    const int outIdx = lua_gettop(L);
    lua_pushstring(L, "InstanceFilter");
    lua_setfield(L, outIdx, "Type");
    lua_pushinteger(L, argIdx);
    lua_setfield(L, outIdx, "ArgIndex");
    lua_pushstring(L, className);
    lua_setfield(L, outIdx, "ClassName");
    lua_pushcfunction(L, InstanceFilterMatches, "InstanceFilter");
    lua_setfield(L, outIdx, "Matches");
    AttachFilterMeta(L, outIdx);
    return 1;
}

static int UserdataFilter_new(lua_State* L)
{
    const int argIdx = luaL_checkinteger(L, 1);
    lua_newtable(L);
    const int outIdx = lua_gettop(L);
    lua_pushstring(L, "UserdataFilter");
    lua_setfield(L, outIdx, "Type");
    lua_pushinteger(L, argIdx);
    lua_setfield(L, outIdx, "ArgIndex");
    lua_pushcfunction(L, UserdataFilterMatches, "UserdataFilter");
    lua_setfield(L, outIdx, "Matches");
    AttachFilterMeta(L, outIdx);
    return 1;
}

static int ArgFilter_new(lua_State* L)
{
    const int argIdx = luaL_checkinteger(L, 1);
    luaL_checkany(L, 2);
    lua_newtable(L);
    const int outIdx = lua_gettop(L);
    lua_pushstring(L, "ArgFilter");
    lua_setfield(L, outIdx, "Type");
    lua_pushinteger(L, argIdx);
    lua_setfield(L, outIdx, "ArgIndex");
    lua_pushvalue(L, 2);
    lua_setfield(L, outIdx, "Value");
    lua_pushcfunction(L, ArgFilterMatches, "ArgFilter");
    lua_setfield(L, outIdx, "Matches");
    AttachFilterMeta(L, outIdx);
    return 1;
}

static int ClassFilterMatches(lua_State* L)
{
    lua_getfield(L, 1, "ArgIndex");
    const int argIdx = static_cast<int>(lua_tointeger(L, -1));
    lua_pop(L, 1);
    lua_getfield(L, 1, "ClassName");
    const char* className = lua_tostring(L, -1);
    lua_pop(L, 1);
    const int targetStack = 1 + argIdx;
    if (!className || argIdx < 1 || targetStack > lua_gettop(L) || !lua_isuserdata(L, targetStack))
    {
        lua_pushboolean(L, 0);
        return 1;
    }
    const char* tn = luaL_typename(L, targetStack);
    if (!tn || std::strcmp(tn, "Instance") != 0)
    {
        lua_pushboolean(L, 0);
        return 1;
    }
    lua_getfield(L, targetStack, "ClassName");
    const char* actual = lua_tostring(L, -1);
    const bool ok = actual && std::strcmp(actual, className) == 0;
    lua_pop(L, 1);
    lua_pushboolean(L, ok);
    return 1;
}

static int TableFilterMatches(lua_State* L)
{
    lua_getfield(L, 1, "ArgIndex");
    const int argIdx = static_cast<int>(lua_tointeger(L, -1));
    lua_pop(L, 1);
    const int targetStack = 1 + argIdx;
    if (argIdx < 1 || targetStack > lua_gettop(L) || !lua_istable(L, targetStack))
    {
        lua_pushboolean(L, 0);
        return 1;
    }
    lua_getfield(L, 1, "Key");
    if (lua_isnil(L, -1))
    {
        lua_pop(L, 1);
        lua_pushboolean(L, 1);
        return 1;
    }
    lua_gettable(L, targetStack);
    if (lua_isnil(L, -1))
    {
        lua_pop(L, 1);
        lua_pushboolean(L, 0);
        return 1;
    }
    lua_getfield(L, 1, "HasValue");
    const bool hasVal = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);
    if (!hasVal)
    {
        lua_pop(L, 1);
        lua_pushboolean(L, 1);
        return 1;
    }
    lua_getfield(L, 1, "Value");
    const int eq = lua_equal(L, -2, -1);
    lua_pop(L, 2);
    lua_pushboolean(L, eq);
    return 1;
}

static int FunctionFilterMatches(lua_State* L)
{
    lua_getfield(L, 1, "ArgIndex");
    const int argIdx = static_cast<int>(lua_tointeger(L, -1));
    lua_pop(L, 1);
    const int targetStack = 1 + argIdx;
    lua_pushboolean(L, argIdx >= 1 && targetStack <= lua_gettop(L) && lua_isfunction(L, targetStack));
    return 1;
}

static int NumberFilterMatches(lua_State* L)
{
    lua_getfield(L, 1, "ArgIndex");
    const int argIdx = static_cast<int>(lua_tointeger(L, -1));
    lua_pop(L, 1);
    const int targetStack = 1 + argIdx;
    if (argIdx < 1 || targetStack > lua_gettop(L) || !lua_isnumber(L, targetStack))
    {
        lua_pushboolean(L, 0);
        return 1;
    }
    const double val = lua_tonumber(L, targetStack);
    lua_getfield(L, 1, "Min");
    if (lua_isnumber(L, -1) && val < lua_tonumber(L, -1))
    {
        lua_pop(L, 1);
        lua_pushboolean(L, 0);
        return 1;
    }
    lua_pop(L, 1);
    lua_getfield(L, 1, "Max");
    if (lua_isnumber(L, -1) && val > lua_tonumber(L, -1))
    {
        lua_pop(L, 1);
        lua_pushboolean(L, 0);
        return 1;
    }
    lua_pop(L, 1);
    lua_pushboolean(L, 1);
    return 1;
}

static int StringFilterMatches(lua_State* L)
{
    lua_getfield(L, 1, "ArgIndex");
    const int argIdx = static_cast<int>(lua_tointeger(L, -1));
    lua_pop(L, 1);
    const int targetStack = 1 + argIdx;
    if (argIdx < 1 || targetStack > lua_gettop(L) || lua_type(L, targetStack) != LUA_TSTRING)
    {
        lua_pushboolean(L, 0);
        return 1;
    }
    lua_getfield(L, 1, "Text");
    if (!lua_isstring(L, -1))
    {
        lua_pop(L, 1);
        lua_pushboolean(L, 1);
        return 1;
    }
    size_t expectedLen = 0;
    const char* expected = lua_tolstring(L, -1, &expectedLen);
    size_t actualLen = 0;
    const char* actual = lua_tolstring(L, targetStack, &actualLen);
    lua_pop(L, 1);
    lua_getfield(L, 1, "Substring");
    const bool sub = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);
    if (!actual || !expected)
    {
        lua_pushboolean(L, 0);
        return 1;
    }
    if (sub)
        lua_pushboolean(L, std::string_view(actual, actualLen).find(std::string_view(expected, expectedLen)) !=
                               std::string_view::npos);
    else
        lua_pushboolean(L, actualLen == expectedLen && std::memcmp(actual, expected, actualLen) == 0);
    return 1;
}

static int ThreadFilterMatches(lua_State* L)
{
    lua_getfield(L, 1, "ArgIndex");
    const int argIdx = static_cast<int>(lua_tointeger(L, -1));
    lua_pop(L, 1);
    const int targetStack = 1 + argIdx;
    lua_pushboolean(L, argIdx >= 1 && targetStack <= lua_gettop(L) && lua_isthread(L, targetStack));
    return 1;
}

static int BooleanFilterMatches(lua_State* L)
{
    lua_getfield(L, 1, "ArgIndex");
    const int argIdx = static_cast<int>(lua_tointeger(L, -1));
    lua_pop(L, 1);
    const int targetStack = 1 + argIdx;
    if (argIdx < 1 || targetStack > lua_gettop(L) || !lua_isboolean(L, targetStack))
    {
        lua_pushboolean(L, 0);
        return 1;
    }
    lua_getfield(L, 1, "Expected");
    if (lua_isboolean(L, -1))
    {
        const bool ok = lua_toboolean(L, targetStack) == lua_toboolean(L, -1);
        lua_pop(L, 1);
        lua_pushboolean(L, ok);
        return 1;
    }
    lua_pop(L, 1);
    lua_pushboolean(L, 1);
    return 1;
}

static int NilFilterMatches(lua_State* L)
{
    lua_getfield(L, 1, "ArgIndex");
    const int argIdx = static_cast<int>(lua_tointeger(L, -1));
    lua_pop(L, 1);
    const int targetStack = 1 + argIdx;
    lua_pushboolean(L, argIdx >= 1 && (targetStack > lua_gettop(L) || lua_isnil(L, targetStack)));
    return 1;
}

static int CustomFilterMatches(lua_State* L)
{
    const int top = lua_gettop(L);
    lua_getfield(L, 1, "Predicate");
    if (!lua_isfunction(L, -1))
    {
        lua_pop(L, 1);
        lua_pushboolean(L, 0);
        return 1;
    }
    lua_rawcheckstack(L, top);
    for (int i = 2; i <= top; ++i)
        lua_pushvalue(L, i);
    if (lua_pcall(L, top - 1, 1, 0) != LUA_OK)
    {
        lua_pop(L, 1);
        lua_pushboolean(L, 0);
        return 1;
    }
    const int ok = lua_toboolean(L, -1);
    lua_pop(L, 1);
    lua_pushboolean(L, ok);
    return 1;
}

static int ClassFilter_new(lua_State* L)
{
    const int argIdx = luaL_checkinteger(L, 1);
    const char* className = luaL_checkstring(L, 2);
    lua_newtable(L);
    const int outIdx = lua_gettop(L);
    lua_pushstring(L, "ClassFilter");
    lua_setfield(L, outIdx, "Type");
    lua_pushinteger(L, argIdx);
    lua_setfield(L, outIdx, "ArgIndex");
    lua_pushstring(L, className);
    lua_setfield(L, outIdx, "ClassName");
    lua_pushcfunction(L, ClassFilterMatches, "ClassFilter");
    lua_setfield(L, outIdx, "Matches");
    AttachFilterMeta(L, outIdx);
    return 1;
}

static int TableFilter_new(lua_State* L)
{
    const int argIdx = luaL_checkinteger(L, 1);
    const int argc = lua_gettop(L);
    lua_newtable(L);
    const int outIdx = lua_gettop(L);
    lua_pushstring(L, "TableFilter");
    lua_setfield(L, outIdx, "Type");
    lua_pushinteger(L, argIdx);
    lua_setfield(L, outIdx, "ArgIndex");
    if (argc >= 2)
    {
        lua_pushvalue(L, 2);
        lua_setfield(L, outIdx, "Key");
    }
    lua_pushboolean(L, argc >= 3);
    lua_setfield(L, outIdx, "HasValue");
    if (argc >= 3)
    {
        lua_pushvalue(L, 3);
        lua_setfield(L, outIdx, "Value");
    }
    lua_pushcfunction(L, TableFilterMatches, "TableFilter");
    lua_setfield(L, outIdx, "Matches");
    AttachFilterMeta(L, outIdx);
    return 1;
}

static int FunctionFilter_new(lua_State* L)
{
    const int argIdx = luaL_checkinteger(L, 1);
    lua_newtable(L);
    const int outIdx = lua_gettop(L);
    lua_pushstring(L, "FunctionFilter");
    lua_setfield(L, outIdx, "Type");
    lua_pushinteger(L, argIdx);
    lua_setfield(L, outIdx, "ArgIndex");
    lua_pushcfunction(L, FunctionFilterMatches, "FunctionFilter");
    lua_setfield(L, outIdx, "Matches");
    AttachFilterMeta(L, outIdx);
    return 1;
}

static int NumberFilter_new(lua_State* L)
{
    const int argIdx = luaL_checkinteger(L, 1);
    const int argc = lua_gettop(L);
    lua_newtable(L);
    const int outIdx = lua_gettop(L);
    lua_pushstring(L, "NumberFilter");
    lua_setfield(L, outIdx, "Type");
    lua_pushinteger(L, argIdx);
    lua_setfield(L, outIdx, "ArgIndex");
    if (argc >= 2 && lua_isnumber(L, 2))
    {
        lua_pushnumber(L, lua_tonumber(L, 2));
        lua_setfield(L, outIdx, "Min");
    }
    if (argc >= 3 && lua_isnumber(L, 3))
    {
        lua_pushnumber(L, lua_tonumber(L, 3));
        lua_setfield(L, outIdx, "Max");
    }
    lua_pushcfunction(L, NumberFilterMatches, "NumberFilter");
    lua_setfield(L, outIdx, "Matches");
    AttachFilterMeta(L, outIdx);
    return 1;
}

static int StringFilter_new(lua_State* L)
{
    const int argIdx = luaL_checkinteger(L, 1);
    const int argc = lua_gettop(L);
    lua_newtable(L);
    const int outIdx = lua_gettop(L);
    lua_pushstring(L, "StringFilter");
    lua_setfield(L, outIdx, "Type");
    lua_pushinteger(L, argIdx);
    lua_setfield(L, outIdx, "ArgIndex");
    if (argc >= 2 && lua_isstring(L, 2))
    {
        lua_pushvalue(L, 2);
        lua_setfield(L, outIdx, "Text");
    }
    lua_pushboolean(L, argc >= 3 && lua_toboolean(L, 3) != 0);
    lua_setfield(L, outIdx, "Substring");
    lua_pushcfunction(L, StringFilterMatches, "StringFilter");
    lua_setfield(L, outIdx, "Matches");
    AttachFilterMeta(L, outIdx);
    return 1;
}

static int ThreadFilter_new(lua_State* L)
{
    const int argIdx = luaL_checkinteger(L, 1);
    lua_newtable(L);
    const int outIdx = lua_gettop(L);
    lua_pushstring(L, "ThreadFilter");
    lua_setfield(L, outIdx, "Type");
    lua_pushinteger(L, argIdx);
    lua_setfield(L, outIdx, "ArgIndex");
    lua_pushcfunction(L, ThreadFilterMatches, "ThreadFilter");
    lua_setfield(L, outIdx, "Matches");
    AttachFilterMeta(L, outIdx);
    return 1;
}

static int BooleanFilter_new(lua_State* L)
{
    const int argIdx = luaL_checkinteger(L, 1);
    const int argc = lua_gettop(L);
    lua_newtable(L);
    const int outIdx = lua_gettop(L);
    lua_pushstring(L, "BooleanFilter");
    lua_setfield(L, outIdx, "Type");
    lua_pushinteger(L, argIdx);
    lua_setfield(L, outIdx, "ArgIndex");
    if (argc >= 2 && lua_isboolean(L, 2))
    {
        lua_pushboolean(L, lua_toboolean(L, 2));
        lua_setfield(L, outIdx, "Expected");
    }
    lua_pushcfunction(L, BooleanFilterMatches, "BooleanFilter");
    lua_setfield(L, outIdx, "Matches");
    AttachFilterMeta(L, outIdx);
    return 1;
}

static int NilFilter_new(lua_State* L)
{
    const int argIdx = luaL_checkinteger(L, 1);
    lua_newtable(L);
    const int outIdx = lua_gettop(L);
    lua_pushstring(L, "NilFilter");
    lua_setfield(L, outIdx, "Type");
    lua_pushinteger(L, argIdx);
    lua_setfield(L, outIdx, "ArgIndex");
    lua_pushcfunction(L, NilFilterMatches, "NilFilter");
    lua_setfield(L, outIdx, "Matches");
    AttachFilterMeta(L, outIdx);
    return 1;
}

static int CustomFilter_new(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TFUNCTION);
    lua_newtable(L);
    const int outIdx = lua_gettop(L);
    lua_pushstring(L, "CustomFilter");
    lua_setfield(L, outIdx, "Type");
    lua_pushvalue(L, 1);
    lua_setfield(L, outIdx, "Predicate");
    lua_pushcfunction(L, CustomFilterMatches, "CustomFilter");
    lua_setfield(L, outIdx, "Matches");
    AttachFilterMeta(L, outIdx);
    return 1;
}

static int RangeFilterMatches(lua_State* L)
{
    return NumberFilterMatches(L);
}

static int LengthFilterMatches(lua_State* L)
{
    lua_getfield(L, 1, "ArgIndex");
    const int argIdx = static_cast<int>(lua_tointeger(L, -1));
    lua_pop(L, 1);
    const int targetStack = 1 + argIdx;
    if (argIdx < 1 || targetStack > lua_gettop(L))
    {
        lua_pushboolean(L, 0);
        return 1;
    }
    const int t = lua_type(L, targetStack);
    if (t != LUA_TSTRING && t != LUA_TTABLE)
    {
        lua_pushboolean(L, 0);
        return 1;
    }
    const size_t len = lua_objlen(L, targetStack);
    lua_getfield(L, 1, "Min");
    if (lua_isnumber(L, -1) && static_cast<double>(len) < lua_tonumber(L, -1))
    {
        lua_pop(L, 1);
        lua_pushboolean(L, 0);
        return 1;
    }
    lua_pop(L, 1);
    lua_getfield(L, 1, "Max");
    if (lua_isnumber(L, -1) && static_cast<double>(len) > lua_tonumber(L, -1))
    {
        lua_pop(L, 1);
        lua_pushboolean(L, 0);
        return 1;
    }
    lua_pop(L, 1);
    lua_pushboolean(L, 1);
    return 1;
}

static int MetatableFilterMatches(lua_State* L)
{
    lua_getfield(L, 1, "ArgIndex");
    const int argIdx = static_cast<int>(lua_tointeger(L, -1));
    lua_pop(L, 1);
    const int targetStack = 1 + argIdx;
    if (argIdx < 1 || targetStack > lua_gettop(L) || !lua_getmetatable(L, targetStack))
    {
        lua_pushboolean(L, 0);
        return 1;
    }
    lua_getfield(L, 1, "Metatable");
    if (lua_isnil(L, -1))
    {
        lua_pop(L, 2);
        lua_pushboolean(L, 1);
        return 1;
    }
    const int eq = lua_rawequal(L, -1, -2);
    lua_pop(L, 2);
    lua_pushboolean(L, eq);
    return 1;
}

static int UpvalueFilterMatches(lua_State* L)
{
    lua_getfield(L, 1, "ArgIndex");
    const int argIdx = static_cast<int>(lua_tointeger(L, -1));
    lua_pop(L, 1);
    const int targetStack = 1 + argIdx;
    if (argIdx < 1 || targetStack > lua_gettop(L) || !lua_isfunction(L, targetStack))
    {
        lua_pushboolean(L, 0);
        return 1;
    }
    Closure* cl = clvalue(luaA_toobject(L, targetStack));
    lua_getfield(L, 1, "Count");
    const int expected = static_cast<int>(lua_tointeger(L, -1));
    lua_pop(L, 1);
    lua_pushboolean(L, cl && cl->nupvalues == expected);
    return 1;
}

static int RangeFilter_new(lua_State* L)
{
    const int argIdx = luaL_checkinteger(L, 1);
    const double minVal = luaL_checknumber(L, 2);
    const double maxVal = luaL_checknumber(L, 3);
    lua_newtable(L);
    const int outIdx = lua_gettop(L);
    lua_pushstring(L, "RangeFilter");
    lua_setfield(L, outIdx, "Type");
    lua_pushinteger(L, argIdx);
    lua_setfield(L, outIdx, "ArgIndex");
    lua_pushnumber(L, minVal);
    lua_setfield(L, outIdx, "Min");
    lua_pushnumber(L, maxVal);
    lua_setfield(L, outIdx, "Max");
    lua_pushcfunction(L, RangeFilterMatches, "RangeFilter");
    lua_setfield(L, outIdx, "Matches");
    AttachFilterMeta(L, outIdx);
    return 1;
}

static int LengthFilter_new(lua_State* L)
{
    const int argIdx = luaL_checkinteger(L, 1);
    const int argc = lua_gettop(L);
    lua_newtable(L);
    const int outIdx = lua_gettop(L);
    lua_pushstring(L, "LengthFilter");
    lua_setfield(L, outIdx, "Type");
    lua_pushinteger(L, argIdx);
    lua_setfield(L, outIdx, "ArgIndex");
    if (argc >= 2 && lua_isnumber(L, 2))
    {
        lua_pushnumber(L, lua_tonumber(L, 2));
        lua_setfield(L, outIdx, "Min");
    }
    if (argc >= 3 && lua_isnumber(L, 3))
    {
        lua_pushnumber(L, lua_tonumber(L, 3));
        lua_setfield(L, outIdx, "Max");
    }
    lua_pushcfunction(L, LengthFilterMatches, "LengthFilter");
    lua_setfield(L, outIdx, "Matches");
    AttachFilterMeta(L, outIdx);
    return 1;
}

static int MetatableFilter_new(lua_State* L)
{
    const int argIdx = luaL_checkinteger(L, 1);
    const int argc = lua_gettop(L);
    lua_newtable(L);
    const int outIdx = lua_gettop(L);
    lua_pushstring(L, "MetatableFilter");
    lua_setfield(L, outIdx, "Type");
    lua_pushinteger(L, argIdx);
    lua_setfield(L, outIdx, "ArgIndex");
    if (argc >= 2 && lua_istable(L, 2))
    {
        lua_pushvalue(L, 2);
        lua_setfield(L, outIdx, "Metatable");
    }
    lua_pushcfunction(L, MetatableFilterMatches, "MetatableFilter");
    lua_setfield(L, outIdx, "Matches");
    AttachFilterMeta(L, outIdx);
    return 1;
}

static int UpvalueFilter_new(lua_State* L)
{
    const int argIdx = luaL_checkinteger(L, 1);
    const int count = luaL_checkinteger(L, 2);
    lua_newtable(L);
    const int outIdx = lua_gettop(L);
    lua_pushstring(L, "UpvalueFilter");
    lua_setfield(L, outIdx, "Type");
    lua_pushinteger(L, argIdx);
    lua_setfield(L, outIdx, "ArgIndex");
    lua_pushinteger(L, count);
    lua_setfield(L, outIdx, "Count");
    lua_pushcfunction(L, UpvalueFilterMatches, "UpvalueFilter");
    lua_setfield(L, outIdx, "Matches");
    AttachFilterMeta(L, outIdx);
    return 1;
}

static int InequalityFilterMatches(lua_State* L)
{
    lua_getfield(L, 1, "ArgIndex");
    const int argIdx = static_cast<int>(lua_tointeger(L, -1));
    lua_pop(L, 1);
    const int targetStack = 1 + argIdx;
    if (argIdx < 1 || targetStack > lua_gettop(L))
    {
        lua_pushboolean(L, 0);
        return 1;
    }
    lua_getfield(L, 1, "Value");
    const int eq = lua_equal(L, targetStack, -1);
    lua_pop(L, 1);
    lua_pushboolean(L, eq == 0);
    return 1;
}

static int GreaterThanFilterMatches(lua_State* L)
{
    lua_getfield(L, 1, "ArgIndex");
    const int argIdx = static_cast<int>(lua_tointeger(L, -1));
    lua_pop(L, 1);
    const int targetStack = 1 + argIdx;
    if (argIdx < 1 || targetStack > lua_gettop(L) || !lua_isnumber(L, targetStack))
    {
        lua_pushboolean(L, 0);
        return 1;
    }
    lua_getfield(L, 1, "Threshold");
    const double th = lua_tonumber(L, -1);
    lua_pop(L, 1);
    lua_pushboolean(L, lua_tonumber(L, targetStack) > th);
    return 1;
}

static int LessThanFilterMatches(lua_State* L)
{
    lua_getfield(L, 1, "ArgIndex");
    const int argIdx = static_cast<int>(lua_tointeger(L, -1));
    lua_pop(L, 1);
    const int targetStack = 1 + argIdx;
    if (argIdx < 1 || targetStack > lua_gettop(L) || !lua_isnumber(L, targetStack))
    {
        lua_pushboolean(L, 0);
        return 1;
    }
    lua_getfield(L, 1, "Threshold");
    const double th = lua_tonumber(L, -1);
    lua_pop(L, 1);
    lua_pushboolean(L, lua_tonumber(L, targetStack) < th);
    return 1;
}

static int CallableFilterMatches(lua_State* L)
{
    lua_getfield(L, 1, "ArgIndex");
    const int argIdx = static_cast<int>(lua_tointeger(L, -1));
    lua_pop(L, 1);
    const int targetStack = 1 + argIdx;
    if (argIdx < 1 || targetStack > lua_gettop(L))
    {
        lua_pushboolean(L, 0);
        return 1;
    }
    if (lua_isfunction(L, targetStack))
    {
        lua_pushboolean(L, 1);
        return 1;
    }
    if (lua_getmetatable(L, targetStack))
    {
        lua_getfield(L, -1, "__call");
        const bool hasCall = !lua_isnil(L, -1);
        lua_pop(L, 2);
        lua_pushboolean(L, hasCall);
        return 1;
    }
    lua_pushboolean(L, 0);
    return 1;
}

static int EqualityFilter_new(lua_State* L)
{
    const int argIdx = luaL_checkinteger(L, 1);
    luaL_checkany(L, 2);
    lua_newtable(L);
    const int outIdx = lua_gettop(L);
    lua_pushstring(L, "EqualityFilter");
    lua_setfield(L, outIdx, "Type");
    lua_pushinteger(L, argIdx);
    lua_setfield(L, outIdx, "ArgIndex");
    lua_pushvalue(L, 2);
    lua_setfield(L, outIdx, "Value");
    lua_pushcfunction(L, ArgFilterMatches, "EqualityFilter");
    lua_setfield(L, outIdx, "Matches");
    AttachFilterMeta(L, outIdx);
    return 1;
}

static int InequalityFilter_new(lua_State* L)
{
    const int argIdx = luaL_checkinteger(L, 1);
    luaL_checkany(L, 2);
    lua_newtable(L);
    const int outIdx = lua_gettop(L);
    lua_pushstring(L, "InequalityFilter");
    lua_setfield(L, outIdx, "Type");
    lua_pushinteger(L, argIdx);
    lua_setfield(L, outIdx, "ArgIndex");
    lua_pushvalue(L, 2);
    lua_setfield(L, outIdx, "Value");
    lua_pushcfunction(L, InequalityFilterMatches, "InequalityFilter");
    lua_setfield(L, outIdx, "Matches");
    AttachFilterMeta(L, outIdx);
    return 1;
}

static int GreaterThanFilter_new(lua_State* L)
{
    const int argIdx = luaL_checkinteger(L, 1);
    const double th = luaL_checknumber(L, 2);
    lua_newtable(L);
    const int outIdx = lua_gettop(L);
    lua_pushstring(L, "GreaterThanFilter");
    lua_setfield(L, outIdx, "Type");
    lua_pushinteger(L, argIdx);
    lua_setfield(L, outIdx, "ArgIndex");
    lua_pushnumber(L, th);
    lua_setfield(L, outIdx, "Threshold");
    lua_pushcfunction(L, GreaterThanFilterMatches, "GreaterThanFilter");
    lua_setfield(L, outIdx, "Matches");
    AttachFilterMeta(L, outIdx);
    return 1;
}

static int LessThanFilter_new(lua_State* L)
{
    const int argIdx = luaL_checkinteger(L, 1);
    const double th = luaL_checknumber(L, 2);
    lua_newtable(L);
    const int outIdx = lua_gettop(L);
    lua_pushstring(L, "LessThanFilter");
    lua_setfield(L, outIdx, "Type");
    lua_pushinteger(L, argIdx);
    lua_setfield(L, outIdx, "ArgIndex");
    lua_pushnumber(L, th);
    lua_setfield(L, outIdx, "Threshold");
    lua_pushcfunction(L, LessThanFilterMatches, "LessThanFilter");
    lua_setfield(L, outIdx, "Matches");
    AttachFilterMeta(L, outIdx);
    return 1;
}

static int CallableFilter_new(lua_State* L)
{
    const int argIdx = luaL_checkinteger(L, 1);
    lua_newtable(L);
    const int outIdx = lua_gettop(L);
    lua_pushstring(L, "CallableFilter");
    lua_setfield(L, outIdx, "Type");
    lua_pushinteger(L, argIdx);
    lua_setfield(L, outIdx, "ArgIndex");
    lua_pushcfunction(L, CallableFilterMatches, "CallableFilter");
    lua_setfield(L, outIdx, "Matches");
    AttachFilterMeta(L, outIdx);
    return 1;
}

static int getclosureinfo(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TFUNCTION);
    Closure* cl = clvalue(luaA_toobject(L, 1));
    lua_newtable(L);
    const int tbl = lua_gettop(L);
    lua_pushboolean(L, cl->isC != 0);
    lua_setfield(L, tbl, "is_c");
    lua_pushboolean(L, cl->isC == 0);
    lua_setfield(L, tbl, "is_l");
    lua_pushboolean(L, Closures::IsExecutorClosure(cl));
    lua_setfield(L, tbl, "is_executor");
    lua_pushinteger(L, cl->nupvalues);
    lua_setfield(L, tbl, "nups");
    if (cl->isC)
    {
        lua_pushstring(L, (cl->c.debugname && cl->c.debugname->data) ? cl->c.debugname->data : "");
        lua_setfield(L, tbl, "name");
        lua_pushinteger(L, 0);
        lua_setfield(L, tbl, "nparams");
        lua_pushboolean(L, 1);
        lua_setfield(L, tbl, "is_vararg");
    }
    else if (cl->l.p)
    {
        Proto* p = cl->l.p;
        lua_pushstring(L, (p->debugname && p->debugname->data) ? p->debugname->data : "");
        lua_setfield(L, tbl, "name");
        lua_pushinteger(L, p->numparams);
        lua_setfield(L, tbl, "nparams");
        lua_pushboolean(L, p->is_vararg != 0);
        lua_setfield(L, tbl, "is_vararg");
        lua_pushinteger(L, p->linedefined);
        lua_setfield(L, tbl, "linedefined");
        lua_pushstring(L, (p->source && p->source->data) ? p->source->data : "");
        lua_setfield(L, tbl, "source");
    }
    return 1;
}

static int FilterCtorCall(lua_State* L)
{
    lua_getfield(L, 1, "new");
    if (!lua_isfunction(L, -1))
    {
        lua_pop(L, 1);
        lua_pushnil(L);
        return 1;
    }
    const int top = lua_gettop(L);
    lua_replace(L, 1);
    lua_call(L, top - 1, 1);
    return 1;
}

static void RegisterFilterClass(lua_State* L, const char* name, lua_CFunction ctor)
{
    lua_newtable(L);
    const int tbl = lua_gettop(L);
    lua_pushcfunction(L, ctor, name);
    lua_setfield(L, tbl, "new");
    lua_newtable(L);
    lua_pushcfunction(L, FilterCtorCall, name);
    lua_setfield(L, -2, "__call");
    lua_setmetatable(L, tbl);
    lua_setglobal(L, name);
}

static int getfilter(lua_State* L)
{
    if (lua_isnoneornil(L, 1))
    {
        lua_getglobal(L, "FilterBase");
        return 1;
    }
    const char* name = luaL_checkstring(L, 1);
    lua_getglobal(L, name);
    return 1;
}

void register_lib(lua_State* L)
{
    if (!L)
        return;

    Environment->make_global(L, ("getloadedmodules"), getloadedmodules, Script::funcnameinc++);
    Environment->make_global(L, ("getrunningscripts"), getrunningscriptsv2, Script::funcnameinc++);
    Environment->make_global(L, ("checkcaller"), checkcaller, Script::funcnameinc++);
    Environment->make_global(L, ("isexecutorthread"), isexecutorthread, Script::funcnameinc++);
    Environment->make_global(L, ("isourthread"), isexecutorthread, Script::funcnameinc++);
    Environment->make_global(L, ("is_our_thread"), isexecutorthread, Script::funcnameinc++);
    Environment->make_global(L, ("getscriptglobals"), getscriptglobals, Script::funcnameinc++);
    Environment->make_global(L, ("getscriptfromthread"), getscriptfromthread, Script::funcnameinc++);
    Environment->make_global(L, ("getscriptfromfunction"), getscriptfromfunction, Script::funcnameinc++);
    Environment->make_global(L, ("get_script_from_function"), getscriptfromfunction, Script::funcnameinc++);
    Environment->make_global(L, ("getscripts"), getscripts, Script::funcnameinc++);
    Environment->make_global(L, ("getrenv"), getrenv, Script::funcnameinc++);
    Environment->make_global(L, ("getscripthash"), getscripthash, Script::funcnameinc++);
    Environment->make_global(L, ("filtergc"), filtergc, Script::funcnameinc++);
    Environment->make_global(L, ("getcallingscript"), getcallingscript, Script::funcnameinc++);
    Environment->make_global(L, ("getgc"), getgc, Script::funcnameinc++);
    Environment->make_global(L, ("runbytecode"), runbytecode, Script::funcnameinc++);
    Environment->make_global(L, ("collectgarbage"), collectgarbage, Script::funcnameinc++);
    Environment->make_global(L, ("getsenv"), getsenv, Script::funcnameinc++);
    Environment->make_global(L, ("getmenv"), getmenv, Script::funcnameinc++);
    Environment->make_global(L, ("getscriptclosure"), getscriptclosure, Script::funcnameinc++);
    Environment->make_global(L, ("getscriptfunction"), getscriptclosure, Script::funcnameinc++);
    Environment->make_global(L, ("getscriptthread"), getscriptthread, Script::funcnameinc++);
    Environment->make_global(L, ("iscorescript"), iscorescript, Script::funcnameinc++);
    Environment->make_global(L, ("getscriptbytecode"), getscriptbytecode, Script::funcnameinc++);
    Environment->make_global(L, ("dumpstring"), getscriptbytecode, Script::funcnameinc++);
    Environment->make_global(L, ("disassemble"), disassemble, Script::funcnameinc++);
    Environment->make_global(L, ("getallthreads"), getallthreads, Script::funcnameinc++);
    RegisterFilterClass(L, "AnyFilter", AnyFilter_new);
    RegisterFilterClass(L, "AllFilter", AllFilter_new);
    RegisterFilterClass(L, "NotFilter", NotFilter_new);
    RegisterFilterClass(L, "TypeFilter", TypeFilter_new);
    RegisterFilterClass(L, "NamecallFilter", NamecallFilter_new);
    RegisterFilterClass(L, "InstanceFilter", InstanceFilter_new);
    RegisterFilterClass(L, "UserdataFilter", UserdataFilter_new);
    RegisterFilterClass(L, "ArgFilter", ArgFilter_new);
    RegisterFilterClass(L, "ClassFilter", ClassFilter_new);
    RegisterFilterClass(L, "TableFilter", TableFilter_new);
    RegisterFilterClass(L, "FunctionFilter", FunctionFilter_new);
    RegisterFilterClass(L, "ClosureFilter", FunctionFilter_new);
    RegisterFilterClass(L, "NumberFilter", NumberFilter_new);
    RegisterFilterClass(L, "StringFilter", StringFilter_new);
    RegisterFilterClass(L, "ThreadFilter", ThreadFilter_new);
    RegisterFilterClass(L, "BooleanFilter", BooleanFilter_new);
    RegisterFilterClass(L, "NilFilter", NilFilter_new);
    RegisterFilterClass(L, "CustomFilter", CustomFilter_new);
    RegisterFilterClass(L, "RangeFilter", RangeFilter_new);
    RegisterFilterClass(L, "LengthFilter", LengthFilter_new);
    RegisterFilterClass(L, "MetatableFilter", MetatableFilter_new);
    RegisterFilterClass(L, "UpvalueFilter", UpvalueFilter_new);
    RegisterFilterClass(L, "EqualityFilter", EqualityFilter_new);
    RegisterFilterClass(L, "InequalityFilter", InequalityFilter_new);
    RegisterFilterClass(L, "GreaterThanFilter", GreaterThanFilter_new);
    RegisterFilterClass(L, "LessThanFilter", LessThanFilter_new);
    RegisterFilterClass(L, "CallableFilter", CallableFilter_new);
    lua_newtable(L);
    const char* filterNames[] = {
        "AnyFilter",         "AllFilter",      "NotFilter",       "TypeFilter",    "NamecallFilter", "InstanceFilter",
        "UserdataFilter",    "ArgFilter",      "ClassFilter",     "TableFilter",   "FunctionFilter", "ClosureFilter",
        "NumberFilter",      "StringFilter",   "ThreadFilter",    "BooleanFilter", "NilFilter",      "CustomFilter",
        "RangeFilter",       "LengthFilter",   "MetatableFilter", "UpvalueFilter", "EqualityFilter", "InequalityFilter",
        "GreaterThanFilter", "LessThanFilter", "CallableFilter"};
    for (const char* fname : filterNames)
    {
        lua_getglobal(L, fname);
        lua_setfield(L, -2, fname);
    }
    lua_setglobal(L, "FilterBase");
    Environment->make_global(L, ("getfilter"), getfilter, Script::funcnameinc++);
    Environment->make_global(L, ("getclosureinfo"), getclosureinfo, Script::funcnameinc++);
    Environment->make_global(L, ("get_closure_info"), getclosureinfo, Script::funcnameinc++);
}
} // namespace Script
