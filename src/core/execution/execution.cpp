#include "core/execution/execution.hpp"

#include "core/diagnostics/log.hpp"
#include "core/embed/embedded_scripts.hpp"
#include "core/globals.hpp"
#include "core/scheduler/scheduler.hpp"
#include "core/trust/build_identity.hpp"

#include <lgc.h>
#include <lua.h>

#include <algorithm>
#include <chrono>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace
{
struct BytecodeCacheKey
{
    uint64_t hash;
    size_t length;
    bool operator==(const BytecodeCacheKey& o) const
    {
        return hash == o.hash && length == o.length;
    }
};

struct BytecodeCacheKeyHasher
{
    size_t operator()(const BytecodeCacheKey& k) const noexcept
    {
        return static_cast<size_t>(k.hash ^ (k.length * 0x9E3779B97F4A7C15ULL));
    }
};

uint64_t HashSourceFnv1a(const std::string& s)
{
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : s)
    {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

struct BytecodeCacheEntry
{
    std::string source;
    std::string bytecode;
};

std::mutex g_BytecodeCacheMutex;
std::unordered_map<BytecodeCacheKey, BytecodeCacheEntry, BytecodeCacheKeyHasher> g_BytecodeCache;
std::deque<BytecodeCacheKey> g_BytecodeCacheOrder;
size_t g_BytecodeCacheTotalBytes = 0;
constexpr size_t kMaxCachedSourceBytes = 512 * 1024;
constexpr size_t kMaxCachedBytecodeBytes = 2 * 1024 * 1024;
constexpr size_t kMaxCacheEntries = 96;
constexpr size_t kMaxCacheTotalBytes = 16 * 1024 * 1024;

void EvictBytecodeCacheLocked(size_t incomingBytes)
{
    while (!g_BytecodeCacheOrder.empty() && (g_BytecodeCache.size() >= kMaxCacheEntries ||
                                             g_BytecodeCacheTotalBytes + incomingBytes > kMaxCacheTotalBytes))
    {
        const BytecodeCacheKey oldest = g_BytecodeCacheOrder.front();
        g_BytecodeCacheOrder.pop_front();
        auto it = g_BytecodeCache.find(oldest);
        if (it != g_BytecodeCache.end())
        {
            g_BytecodeCacheTotalBytes -= it->second.source.size() + it->second.bytecode.size();
            g_BytecodeCache.erase(it);
        }
    }
}

double SteadyNowMs()
{
    using namespace std::chrono;
    return duration_cast<duration<double, std::milli>>(steady_clock::now().time_since_epoch()).count();
}

struct ThreadPerfRecord
{
    Execution::CompileInfo compile;
    uint64_t id = 0;
    uint64_t generation = 0;
    double startMs = 0.0;
    double endMs = 0.0;
    uint64_t yields = 0;
    long long memoryBytes = 0;
    bool active = false;
};

std::mutex g_perfMutex;
std::unordered_map<uint64_t, Execution::CompileInfo> g_pendingCompile;
std::unordered_map<lua_State*, ThreadPerfRecord> g_threadPerf;
ThreadPerfRecord g_lastPerf;
bool g_hasLastPerf = false;
constexpr size_t kPerfHistoryMax = 32;
std::deque<ThreadPerfRecord> g_perfHistory;
uint64_t g_nextPerfId = 1;
uint64_t g_totalRuns = 0;
uint64_t g_totalYields = 0;
double g_peakExecuteMs = 0.0;

bool IsReadableMemory(uintptr_t address)
{
    if (address < 0x10000 || address > 0x7FFFFFFFFFFF)
        return false;

    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<void*>(address), &mbi, sizeof(mbi)) == 0)
        return false;
    return mbi.State == MEM_COMMIT && (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) == 0;
}

// A raw lua_State* can be recycled by the allocator after its coroutine is
// collected. Validate the struct and that it still belongs to the live global
// state before trusting a cached perf entry keyed by that pointer.
bool IsLiveStateInVM(lua_State* root, lua_State* candidate)
{
    if (!root || !candidate)
        return false;
    if (candidate == root)
        return true;
    if (!root->global)
        return false;
    if (!IsReadableMemory(reinterpret_cast<uintptr_t>(candidate)) ||
        !IsReadableMemory(reinterpret_cast<uintptr_t>(candidate) + sizeof(lua_State)))
        return false;

    __try
    {
        if (candidate->tt != LUA_TTHREAD || candidate->global != root->global)
            return false;
        if (!candidate->ci || !candidate->base_ci || candidate->ci < candidate->base_ci)
            return false;
        if (!candidate->stack || !candidate->top || candidate->top < candidate->stack)
            return false;
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

void ExpireStaleThreadPerfLocked(lua_State* live)
{
    if (!live)
        return;
    const uint64_t generation = Shared::StateGeneration.load(std::memory_order_acquire);
    for (auto it = g_threadPerf.begin(); it != g_threadPerf.end();)
    {
        if (it->second.generation != generation || (it->first != live && !IsLiveStateInVM(live, it->first)))
            it = g_threadPerf.erase(it);
        else
            ++it;
    }
}

ThreadPerfRecord* FindThreadPerfLocked(lua_State* L)
{
    auto it = g_threadPerf.find(L);
    if (it == g_threadPerf.end())
        return nullptr;
    if (it->second.generation != Shared::StateGeneration.load(std::memory_order_acquire))
    {
        g_threadPerf.erase(it);
        return nullptr;
    }
    return &it->second;
}

void RemoveThreadPerfLocked(lua_State* L, uint64_t expectedId = 0)
{
    auto it = g_threadPerf.find(L);
    if (it != g_threadPerf.end() && (expectedId == 0 || it->second.id == expectedId))
        g_threadPerf.erase(it);
}

struct ThreadPerfGuard
{
    lua_State* state = nullptr;
    uint64_t id = 0;
    bool keepPending = false;

    ~ThreadPerfGuard()
    {
        if (!state && id == 0)
            return;
        std::lock_guard<std::mutex> lock(g_perfMutex);
        if (state)
            RemoveThreadPerfLocked(state, id);
        if (id != 0 && !keepPending)
            g_pendingCompile.erase(id);
    }
};

uint64_t RegisterPendingCompile(const Execution::CompileInfo& info)
{
    std::lock_guard<std::mutex> lock(g_perfMutex);
    const uint64_t id = g_nextPerfId++;
    g_pendingCompile.emplace(id, info);
    return id;
}

void DiscardPendingCompile(uint64_t id)
{
    if (id == 0)
        return;
    std::lock_guard<std::mutex> lock(g_perfMutex);
    g_pendingCompile.erase(id);
    for (auto it = g_threadPerf.begin(); it != g_threadPerf.end();)
    {
        if (it->second.id == id)
            it = g_threadPerf.erase(it);
        else
            ++it;
    }
}

void RecordPerfBeginDirect(lua_State* L, uint64_t id)
{
    std::lock_guard<std::mutex> lock(g_perfMutex);
    if (!g_threadPerf.empty())
        ExpireStaleThreadPerfLocked(L);
    auto it = g_pendingCompile.find(id);
    ThreadPerfRecord record;
    record.id = id;
    record.generation = Shared::StateGeneration.load(std::memory_order_acquire);
    if (it != g_pendingCompile.end())
    {
        record.compile = it->second;
        g_pendingCompile.erase(it);
    }
    record.startMs = SteadyNowMs();
    record.active = true;
    g_threadPerf[L] = record;
    g_lastPerf = record;
    g_hasLastPerf = true;
    ++g_totalRuns;
}

int PerfBegin(lua_State* L)
{
    const uint64_t id = static_cast<uint64_t>(luaL_checknumber(L, 1));
    RecordPerfBeginDirect(L, id);
    return 0;
}

int PerfEnd(lua_State* L)
{
    const uint64_t id = static_cast<uint64_t>(luaL_optnumber(L, 1, 0));
    std::lock_guard<std::mutex> lock(g_perfMutex);
    if (id != 0)
        g_pendingCompile.erase(id);
    auto it = g_threadPerf.find(L);
    if (it != g_threadPerf.end())
    {
        const bool matches = it->second.generation == Shared::StateGeneration.load(std::memory_order_acquire) &&
                             (id == 0 || it->second.id == id);
        if (!matches)
        {
            // Pointer was recycled or the call belongs to an older execution;
            // never finalize another run's record under this state.
            g_threadPerf.erase(it);
        }
        else
        {
            ThreadPerfRecord& record = it->second;
            if (record.active)
            {
                record.endMs = SteadyNowMs();
                record.active = false;
                const int memKb = lua_gc(L, LUA_GCCOUNT, 0);
                const int memRemainder = lua_gc(L, LUA_GCCOUNTB, 0);
                record.memoryBytes = static_cast<long long>(memKb) * 1024LL + static_cast<long long>(memRemainder);
                const double execMs = record.endMs - record.startMs;
                if (execMs > g_peakExecuteMs)
                    g_peakExecuteMs = execMs;
                g_lastPerf = record;
                g_perfHistory.push_front(record);
                if (g_perfHistory.size() > kPerfHistoryMax)
                    g_perfHistory.pop_back();
            }
            g_threadPerf.erase(it);
        }
    }
    return 0;
}

// The ScriptContext require bypass is scoped per call in
// task_scheduler::ScopedRequireDispatch: it is raised only while an executor
// thread (identity 8) is inside require() and restored immediately after, so
// the flag reads clear to memory sampling between calls.
} // namespace

class BytecodeEncoder : public Luau::BytecodeEncoder
{
    inline void encode(uint32_t* data, size_t count) override
    {
        const auto* LookupTable = reinterpret_cast<const BYTE*>(Offsets::OpcodeLookupTable);
        for (size_t i = 0; i < count;)
        {
            uint8_t Opcode = LUAU_INSN_OP(data[i]);
            uint8_t FinalOpcode = static_cast<uint8_t>(Opcode * ClientOffsets::Bytecode::OpcodeWireMultiplier);
            FinalOpcode = LookupTable[FinalOpcode];

            data[i] = (FinalOpcode) | (data[i] & ~0xFF);
            i += Luau::getOpLength(static_cast<LuauOpcode>(Opcode));
        }
    }
};

bool Execution::TryGetCachedBytecode(const std::string& Source, std::string& OutBytecode)
{
    if (Source.empty() || Source.size() > kMaxCachedSourceBytes)
        return false;

    const BytecodeCacheKey key{HashSourceFnv1a(Source), Source.size()};
    std::lock_guard<std::mutex> lock(g_BytecodeCacheMutex);
    auto it = g_BytecodeCache.find(key);
    if (it == g_BytecodeCache.end())
        return false;
    // A matching hash and length is not identity: a collision would hand back
    // another script's bytecode, so the stored source must match byte for byte.
    if (it->second.source != Source)
        return false;
    OutBytecode = it->second.bytecode;
    return true;
}

std::string Execution::CompileScriptTracked(std::string Source, int optimizationLevel, CompileInfo& outInfo)
{
    const double startMs = SteadyNowMs();
    const bool useBytecodeCache = optimizationLevel == 1;
    outInfo.sourceBytes = Source.size();
    outInfo.cacheHit = false;
    if (useBytecodeCache)
    {
        std::string Cached;
        if (TryGetCachedBytecode(Source, Cached))
        {
            outInfo.cacheHit = true;
            outInfo.bytecodeBytes = Cached.size();
            outInfo.compileMs = SteadyNowMs() - startMs;
            return Cached;
        }
    }

    auto BytecodeEncoding = BytecodeEncoder();
    static const char* CommonGlobals[] = {"Game",   "Workspace", "game", "plugin", "script",
                                          "shared", "workspace", "_G",   "_ENV",   nullptr};

    Luau::CompileOptions Options;
    Options.debugLevel = (Source.size() >= 16384) ? 1 : 2;
    Options.optimizationLevel = optimizationLevel;
    Options.mutableGlobals = CommonGlobals;
    Options.vectorLib = "Vector3";
    Options.vectorCtor = "new";
    Options.vectorType = "Vector3";

    std::string Bytecode = Luau::compile(Source, Options, {}, &BytecodeEncoding);

    if (useBytecodeCache && !Bytecode.empty() && Bytecode[0] != 0 && Source.size() <= kMaxCachedSourceBytes &&
        Bytecode.size() <= kMaxCachedBytecodeBytes)
    {
        const BytecodeCacheKey key{HashSourceFnv1a(Source), Source.size()};
        const size_t entryBytes = Source.size() + Bytecode.size();
        std::lock_guard<std::mutex> lock(g_BytecodeCacheMutex);
        auto existing = g_BytecodeCache.find(key);
        if (existing != g_BytecodeCache.end())
        {
            g_BytecodeCacheTotalBytes -= existing->second.source.size() + existing->second.bytecode.size();
            EvictBytecodeCacheLocked(entryBytes);
            existing->second.source = std::move(Source);
            existing->second.bytecode = Bytecode;
        }
        else
        {
            EvictBytecodeCacheLocked(entryBytes);
            g_BytecodeCache.emplace(key, BytecodeCacheEntry{std::move(Source), Bytecode});
            g_BytecodeCacheOrder.push_back(key);
        }
        g_BytecodeCacheTotalBytes += entryBytes;
    }

    outInfo.bytecodeBytes = Bytecode.size();
    outInfo.compileMs = SteadyNowMs() - startMs;
    return Bytecode;
}

std::string Execution::CompileScript(std::string Source, int optimizationLevel)
{
    CompileInfo ignored;
    return CompileScriptTracked(std::move(Source), optimizationLevel, ignored);
}

namespace
{
const std::string& PerfWrapperBytecode()
{
    static const std::string bytecode = []() -> std::string
    {
        if (!BuildIdentity::Anchors::Execution())
            return {};
        const std::string& source = EmbeddedScripts::Get(EmbeddedScripts::Id::PerfWrapper);
        if (source.empty())
            return {};
        return Execution::CompileScript(source);
    }();
    return bytecode;
}

bool WrapWithPerf(lua_State* L, int closureIdx, const Execution::CompileInfo& compile, uint64_t& outId)
{
    closureIdx = lua_absindex(L, closureIdx);
    const std::string& wrapperBytecode = PerfWrapperBytecode();
    if (wrapperBytecode.empty() || static_cast<unsigned char>(wrapperBytecode[0]) == 0)
        return false;

    const int before = lua_gettop(L);
    if (luau_load(L, "=perf_wrap", wrapperBytecode.data(), wrapperBytecode.size(), 0) != LUA_OK)
    {
        lua_settop(L, before);
        return false;
    }
    outId = RegisterPendingCompile(compile);
    lua_pushvalue(L, closureIdx);
    lua_pushnumber(L, static_cast<double>(outId));
    lua_pushcfunction(L, PerfBegin, "perf_begin");
    lua_pushcfunction(L, PerfEnd, "perf_end");
    if (lua_pcall(L, 4, 1, 0) != LUA_OK)
    {
        lua_settop(L, before);
        DiscardPendingCompile(outId);
        outId = 0;
        return false;
    }
    lua_replace(L, closureIdx);
    lua_settop(L, before);
    return true;
}

Execution::Result ExecuteBytecodeImpl(lua_State* L, const std::string& Bytecode, bool Detailed,
                                      const Execution::CompileInfo& compileInfo)
{
    Execution::Result Result;
    if (!L)
    {
        Result.code = Execution::ResultCode::InvalidState;
        Result.error = "Lua state unavailable";
        return Result;
    }
    if (!BuildIdentity::Anchors::Execution() || !BuildIdentity::IsTrusted())
    {
        Result.code = Execution::ResultCode::InvalidState;
        Result.error = "executor integrity check failed";
        LOG_ERROR("Execution", "Watermark execution anchor failed; refusing to run bytecode");
        return Result;
    }
    if (Bytecode.empty())
    {
        Result.code = Execution::ResultCode::CompileFailed;
        Result.error = "empty bytecode";
        if (Detailed)
            LOGF("Execution", "Compilation failed: empty bytecode");
        return Result;
    }

    if (static_cast<unsigned char>(Bytecode[0]) == 0)
    {
        Result.code = Execution::ResultCode::CompileFailed;
        Result.error = Bytecode.size() > 1 ? Bytecode.substr(1) : "compilation failed";
        if (Detailed)
            LOGF("Execution", "Compilation failed: %s", Result.error.c_str());
        return Result;
    }

    int OriginalTop = lua_gettop(L);
    lua_State* ExecutionThread = lua_newthread(L);
    if (!ExecutionThread)
    {
        LOGF("Execution", "lua_newthread returned null");
        lua_settop(L, OriginalTop);
        Result.code = Execution::ResultCode::LoadFailed;
        Result.error = "lua_newthread returned null";
        return Result;
    }

    ThreadPerfGuard perfGuard;
    perfGuard.state = ExecutionThread;

    luaL_sandboxthread(ExecutionThread);
    task_scheduler::SetThreadCapabilities(ExecutionThread, 8, MaxCapabilities);

    const double loadStartMs = SteadyNowMs();
    int LoadStatus = luau_load(ExecutionThread, "@Script", Bytecode.data(), Bytecode.size(), NULL);
    if (LoadStatus != LUA_OK)
    {
        const char* Error = lua_tostring(ExecutionThread, -1);
        const std::string ErrorText = Error ? Error : "non-string error";
        LOGF("Execution", "Bytecode load failed (%d): %s", LoadStatus, ErrorText.c_str());
        lua_pop(ExecutionThread, 1);
        lua_settop(L, OriginalTop);
        Result.code = Execution::ResultCode::LoadFailed;
        Result.error = ErrorText;
        return Result;
    }
    const double loadMs = SteadyNowMs() - loadStartMs;

    Closure* Closure = clvalue(luaA_toobject(ExecutionThread, -1));
    task_scheduler::SetProtoCapabilities(Closure->l.p, &MaxCapabilities);

    Execution::CompileInfo perfInfo = compileInfo;
    if (perfInfo.bytecodeBytes == 0)
        perfInfo.bytecodeBytes = Bytecode.size();
    perfInfo.loadMs = loadMs;
    uint64_t perfId = RegisterPendingCompile(perfInfo);
    perfGuard.id = perfId;
    RecordPerfBeginDirect(ExecutionThread, perfId);

    lua_getglobal(ExecutionThread, "task");
    lua_getfield(ExecutionThread, -1, "defer");
    if (lua_isfunction(ExecutionThread, -1))
    {
        lua_remove(ExecutionThread, -2);
        lua_insert(ExecutionThread, -2);

        int Status = lua_pcall(ExecutionThread, 1, 0, 0);
        if (Status != LUA_OK)
        {
            const char* Error = lua_tostring(ExecutionThread, -1);
            const std::string ErrorText = Error ? Error : "non-string error";
            LOGF("Execution", "task.defer failed (%d): %s", Status, ErrorText.c_str());
            lua_pop(ExecutionThread, 1);
            DiscardPendingCompile(perfId);
            perfId = 0;
            perfGuard.id = 0;
            Result.code = Execution::ResultCode::RuntimeFailed;
            Result.error = ErrorText;
        }
        else
        {
            perfGuard.keepPending = true;
            Result.code = Execution::ResultCode::Success;
        }
    }
    else
    {
        lua_pop(ExecutionThread, 2);
        int Status = lua_pcall(ExecutionThread, 0, 0, 0);
        if (Status != LUA_OK)
        {
            const char* Error = lua_tostring(ExecutionThread, -1);
            const std::string ErrorText = Error ? Error : "non-string error";
            LOGF("Execution", "Direct execution failed (%d): %s", Status, ErrorText.c_str());
            lua_pop(ExecutionThread, 1);
            DiscardPendingCompile(perfId);
            perfId = 0;
            perfGuard.id = 0;
            Result.code = Execution::ResultCode::RuntimeFailed;
            Result.error = ErrorText;
        }
        else
        {
            Result.code = Execution::ResultCode::Success;
        }
    }

    if (Detailed && Result.code == Execution::ResultCode::Success)
        LOG_INFO("Execution", "Executed %zu bytecode bytes", Bytecode.size());
    lua_settop(L, OriginalTop);
    return Result;
}

void PushNumberField(lua_State* L, const char* name, double value)
{
    lua_pushnumber(L, value);
    lua_setfield(L, -2, name);
}

void PushIntegerField(lua_State* L, const char* name, long long value)
{
    lua_pushinteger(L, static_cast<int>(value));
    lua_setfield(L, -2, name);
}
} // namespace

void Execution::ExecuteBytecode(lua_State* L, const std::string& Bytecode, const CompileInfo& compile)
{
    (void)ExecuteBytecodeImpl(L, Bytecode, false, compile);
}

Execution::Result Execution::ExecuteBytecodeDetailed(lua_State* L, const std::string& Bytecode,
                                                     const CompileInfo& compile)
{
    return ExecuteBytecodeImpl(L, Bytecode, true, compile);
}

void Execution::ExecuteScript(lua_State* L, std::string Script)
{
    if (!L || Script.empty())
        return;

    CompileInfo info;
    std::string Bytecode = CompileScriptTracked(std::move(Script), 1, info);
    ExecuteBytecode(L, Bytecode, info);
}

void Execution::RecordYield(lua_State* L)
{
    std::lock_guard<std::mutex> lock(g_perfMutex);
    ThreadPerfRecord* current = FindThreadPerfLocked(L);
    if (current)
    {
        ++current->yields;
    }
    else if (g_hasLastPerf && g_lastPerf.active &&
             g_lastPerf.generation == Shared::StateGeneration.load(std::memory_order_acquire))
    {
        ++g_lastPerf.yields;
    }
    ++g_totalYields;
}

void Execution::ResetPerfState()
{
    std::lock_guard<std::mutex> lock(g_perfMutex);
    g_pendingCompile.clear();
    g_threadPerf.clear();
    g_perfHistory.clear();
    g_lastPerf = ThreadPerfRecord{};
    g_hasLastPerf = false;
    g_totalRuns = 0;
    g_totalYields = 0;
    g_peakExecuteMs = 0.0;
}

int Execution::LuaGetPerf(lua_State* L)
{
    ThreadPerfRecord record;
    bool hasRecord = false;
    double nowMs = SteadyNowMs();
    {
        std::lock_guard<std::mutex> lock(g_perfMutex);
        ThreadPerfRecord* current = FindThreadPerfLocked(L);
        if (current)
        {
            record = *current;
            hasRecord = true;
        }
        else
        {
            if (!g_threadPerf.empty())
                ExpireStaleThreadPerfLocked(L);
            if (g_hasLastPerf && g_lastPerf.generation == Shared::StateGeneration.load(std::memory_order_acquire))
            {
                record = g_lastPerf;
                hasRecord = true;
            }
        }
        if (record.active)
            record.endMs = nowMs;
    }

    const int memKb = lua_gc(L, LUA_GCCOUNT, 0);
    const int memRemainder = lua_gc(L, LUA_GCCOUNTB, 0);
    const long long memoryBytes = static_cast<long long>(memKb) * 1024LL + static_cast<long long>(memRemainder);

    lua_newtable(L);
    PushNumberField(L, "compile_ms", hasRecord ? record.compile.compileMs : 0.0);
    PushNumberField(L, "load_ms", hasRecord ? record.compile.loadMs : 0.0);
    const double executeMs = hasRecord && record.startMs > 0.0 ? (record.endMs - record.startMs) : 0.0;
    PushNumberField(L, "execute_ms", executeMs);
    PushNumberField(L, "total_ms", executeMs + (hasRecord ? record.compile.compileMs + record.compile.loadMs : 0.0));
    PushNumberField(L, "source_bytes", hasRecord ? static_cast<double>(record.compile.sourceBytes) : 0.0);
    PushNumberField(L, "bytecode_bytes", hasRecord ? static_cast<double>(record.compile.bytecodeBytes) : 0.0);
    lua_pushboolean(L, hasRecord && record.compile.cacheHit ? 1 : 0);
    lua_setfield(L, -2, "cache_hit");
    PushNumberField(L, "yields", hasRecord ? static_cast<double>(record.yields) : 0.0);
    PushNumberField(L, "memory_bytes", static_cast<double>(memoryBytes));
    lua_pushboolean(L, hasRecord && record.active ? 1 : 0);
    lua_setfield(L, -2, "active");

    lua_newtable(L);
    {
        std::lock_guard<std::mutex> lock(g_perfMutex);
        PushNumberField(L, "runs", static_cast<double>(g_totalRuns));
        PushNumberField(L, "total_yields", static_cast<double>(g_totalYields));
        PushNumberField(L, "peak_execute_ms", g_peakExecuteMs);
    }
    lua_setfield(L, -2, "global");
    return 1;
}

int Execution::LuaGetPerfHistory(lua_State* L)
{
    const int limit =
        std::clamp(static_cast<int>(luaL_optnumber(L, 1, kPerfHistoryMax)), 1, static_cast<int>(kPerfHistoryMax));
    std::vector<ThreadPerfRecord> records;
    {
        std::lock_guard<std::mutex> lock(g_perfMutex);
        const size_t available = g_perfHistory.size();
        const size_t count = static_cast<size_t>(limit) < available ? static_cast<size_t>(limit) : available;
        records.assign(g_perfHistory.begin(), g_perfHistory.begin() + static_cast<ptrdiff_t>(count));
    }

    lua_newtable(L);
    for (size_t i = 0; i < records.size(); ++i)
    {
        const ThreadPerfRecord& record = records[i];
        const double executeMs = record.startMs > 0.0 ? (record.endMs - record.startMs) : 0.0;
        lua_newtable(L);
        PushNumberField(L, "id", static_cast<double>(record.id));
        PushNumberField(L, "compile_ms", record.compile.compileMs);
        PushNumberField(L, "load_ms", record.compile.loadMs);
        PushNumberField(L, "execute_ms", executeMs);
        PushNumberField(L, "total_ms", executeMs + record.compile.compileMs + record.compile.loadMs);
        PushNumberField(L, "source_bytes", static_cast<double>(record.compile.sourceBytes));
        PushNumberField(L, "bytecode_bytes", static_cast<double>(record.compile.bytecodeBytes));
        lua_pushboolean(L, record.compile.cacheHit ? 1 : 0);
        lua_setfield(L, -2, "cache_hit");
        PushNumberField(L, "yields", static_cast<double>(record.yields));
        PushNumberField(L, "memory_bytes", static_cast<double>(record.memoryBytes));
        lua_rawseti(L, -2, static_cast<int>(i + 1));
    }
    return 1;
}
