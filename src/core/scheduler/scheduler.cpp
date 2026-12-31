#include "core/scheduler/scheduler.hpp"

#include "client/env/env.hpp"
#include "client/env/hooks/hooks.hpp"
#include "client/env/libs/actor/actor.hpp"
#include "client/env/libs/closures/closures.hpp"
#include "client/env/libs/drawing/drawing.hpp"
#include "client/env/libs/drawing/helpers/immediate.hpp"
#include "client/env/libs/lua_state_proxy/lua_state_proxy.hpp"
#include "client/env/libs/luaui/luaui.hpp"
#include "client/env/libs/misc/misc.hpp"
#include "client/env/libs/net/net.hpp"
#include "client/env/libs/oth/oth.hpp"
#include "client/env/libs/raknet/raknet.hpp"
#include "client/env/libs/reflection/reflection.hpp"
#include "client/env/libs/script/script.hpp"
#include "client/env/libs/signals/signals.hpp"
#include "client/env/libs/websocket/websocket.hpp"
#include "client/env/yielding/yielding.hpp"
#include "core/autoexec/autoexec.hpp"
#include "core/diagnostics/health.hpp"
#include "core/diagnostics/frame_perf.hpp"
#include "core/diagnostics/log.hpp"
#include "core/execution/execution.hpp"
#include "core/features/feature_gates.hpp"
#include "core/globals.hpp"
#include "core/instances/instance_manager.hpp"
#include "core/remotespy/remotespy.hpp"
#include "core/roblox/security/xorstr.hpp"
#include "core/roblox/version_guard.hpp"
#include "renderer/ui/ui.hpp"
#include "utils/utils.hpp"

#include <Windows.h>

#include <TlHelp32.h>
#include <d3d11.h>
#include <imgui.h>
#include <imgui/addons/TextEditor.h>
#include <imgui/addons/imgui_notify.h>
#include <imgui/backends/imgui_impl_dx11.h>
#include <imgui/backends/imgui_impl_win32.h>
#include <imgui/imgui.h>
#include <imgui/imgui_internal.h>

#include <chrono>
#include <condition_variable>
#include <deque>
#include <exception>
#include <string>
#include <thread>

namespace
{
thread_local std::string LastSchedulerError;
thread_local const char* InitializationPhase = "not started";

void ReportSchedulerError(const char* Message)
{
    if (LastSchedulerError == Message)
        return;

    LastSchedulerError = Message;
    LOGF("TaskScheduler", "%s", Message);
}

static std::atomic<int> g_skippedExecuteFaults{0};
static std::atomic<bool> g_crashShieldInstalled{false};

static bool IsExecutableAddress(uintptr_t Address)
{
    MEMORY_BASIC_INFORMATION Mbi{};
    if (!VirtualQuery(reinterpret_cast<void*>(Address), &Mbi, sizeof(Mbi)) || Mbi.State != MEM_COMMIT)
        return false;
    const DWORD Protect = Mbi.Protect;
    return (Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
}

// Only active while the module is executing game code on the script thread.
// Roblox also raises execute faults internally (for example its perf-monitor
// timer callback calls a null pointer that its own exception handling deals
// with). Swallowing those as if a Lua JIT target had been freed leaves the
// thread-pool worker in a broken state and crashes ntdll!TppWorkerThread.
thread_local bool g_ExecuteFaultSkipArmed = false;

struct ScopedExecuteFaultSkip
{
    bool previous;
    ScopedExecuteFaultSkip() : previous(g_ExecuteFaultSkipArmed)
    {
        g_ExecuteFaultSkipArmed = true;
    }
    ~ScopedExecuteFaultSkip()
    {
        g_ExecuteFaultSkipArmed = previous;
    }
};

// Heavy hooking (e.g. spy tooling) can make the client's Luau JIT call a
// native target that has since been freed, which faults as an execute access
// violation. Instead of taking the whole game down, emulate a return from that
// stray call so execution continues at the caller.
static LONG CALLBACK SkipExecuteFault(PEXCEPTION_POINTERS Info)
{
    auto* Rec = Info ? Info->ExceptionRecord : nullptr;
    auto* Ctx = Info ? Info->ContextRecord : nullptr;
    if (!Rec || !Ctx || Rec->ExceptionCode != EXCEPTION_ACCESS_VIOLATION)
        return EXCEPTION_CONTINUE_SEARCH;
    if (Rec->NumberParameters < 2 || Rec->ExceptionInformation[0] != 8) // 8 == execute fault
        return EXCEPTION_CONTINUE_SEARCH;
    if (!g_ExecuteFaultSkipArmed)
        return EXCEPTION_CONTINUE_SEARCH;
    if (g_skippedExecuteFaults.load(std::memory_order_relaxed) > 512)
        return EXCEPTION_CONTINUE_SEARCH;

    const uintptr_t Target = static_cast<uintptr_t>(Rec->ExceptionInformation[1]);
    if (Ctx->Rip != Target)
        return EXCEPTION_CONTINUE_SEARCH;

    uintptr_t ReturnAddress = 0;
    __try
    {
        ReturnAddress = *reinterpret_cast<uintptr_t*>(Ctx->Rsp);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (!IsExecutableAddress(ReturnAddress))
        return EXCEPTION_CONTINUE_SEARCH;

    g_skippedExecuteFaults.fetch_add(1, std::memory_order_relaxed);
    Ctx->Rip = ReturnAddress;
    Ctx->Rsp += sizeof(uintptr_t);
    Ctx->Rax = 0;
    return EXCEPTION_CONTINUE_EXECUTION;
}
} // namespace

extern std::atomic<uint64_t> g_LastUserScriptActivityMs;
extern std::atomic<uint32_t> g_ActiveYieldResumptions;

namespace
{
// Raw job/context read with SEH. Kept free of unwinding objects so MSVC
// does not reject the __try block with C2712.
bool ReadScriptContextRaw(uintptr_t Job, uintptr_t DataModel, uintptr_t& ContextOut, uintptr_t& ContextDataModelOut)
{
    ContextOut = 0;
    ContextDataModelOut = 0;
    __try
    {
        ContextOut = *reinterpret_cast<uintptr_t*>(Job + ClientOffsets::jobs_offsets::scriptContext);
        if (ContextOut)
            ContextDataModelOut = *reinterpret_cast<uintptr_t*>(ContextOut + ClientOffsets::ScriptContext::DataModel);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

uintptr_t LookupScriptContextUncached(uintptr_t DataModel)
{
    const uintptr_t Job = task_scheduler::GetJobByTypeName("WaitingHybridScriptsJob", DataModel);
    if (!Job)
    {
        ReportSchedulerError("ScriptContext lookup: waiting hybrid job is missing");
        return 0;
    }
    uintptr_t Context = 0;
    uintptr_t ContextDataModel = 0;
    if (!ReadScriptContextRaw(Job, DataModel, Context, ContextDataModel))
    {
        ReportSchedulerError("ScriptContext lookup raised a memory exception");
        return 0;
    }
    if (!Context)
    {
        ReportSchedulerError("ScriptContext lookup: job context is null");
        return 0;
    }
    if (ContextDataModel != DataModel && ContextDataModel + ClientOffsets::DataModel::InstanceSubobject != DataModel)
    {
        char Message[256]{};
        snprintf(Message, sizeof(Message),
                 "ScriptContext DataModel mismatch: job=%p context=%p contextDataModel=%p expected=%p",
                 reinterpret_cast<void*>(Job), reinterpret_cast<void*>(Context),
                 reinterpret_cast<void*>(ContextDataModel), reinterpret_cast<void*>(DataModel));
        ReportSchedulerError(Message);
        return 0;
    }
    return Context;
}
} // namespace

void task_scheduler::SetProtoCapabilities(Proto* Root, uintptr_t* Capabilities)
{
    if (!Root)
        return;

    std::vector<Proto*> Pending{Root};
    while (!Pending.empty())
    {
        Proto* Current = Pending.back();
        Pending.pop_back();
        if (!Current)
            continue;

        Current->userdata = Capabilities;
        if (Current->sizep < 0 || Current->sizep > 100000 || (!Current->p && Current->sizep != 0))
            continue;

        for (int Index = 0; Index < Current->sizep; ++Index)
            if (Current->p[Index])
                Pending.push_back(Current->p[Index]);
    }
}

void task_scheduler::SetThreadCapabilities(lua_State* L, int Level, uintptr_t Capabilities)
{
    if (!L || !L->userdata)
        return;

    L->userdata->Identity = Level;
    L->userdata->Capabilities = Capabilities;
}

void task_scheduler::SetIdentity(lua_State* Thread, int Identity, bool IsInstance)
{
    if (!Thread)
    {
        return;
    }
    if (!Thread->userdata)
    {
        return;
    }

    RobloxExtraSpace* basedData = reinterpret_cast<RobloxExtraSpace*>(Thread->userdata);
    basedData->Identity = Identity;
    basedData->Capabilities = Roblox::GetCapabilities(&Identity);

    if (IsInstance)
    {
        try
        {
            uintptr_t IdentityPointer = *reinterpret_cast<uintptr_t*>(Offsets::RobloxThread::IdentityPtr);
            if (!IdentityPointer || IdentityPointer > 0xFFFFFFFFFFFF)
            {
                return;
            }
            uintptr_t IdentityStructure = Roblox::GetIdentityStruct(IdentityPointer);
            if (!IdentityStructure)
            {
                return;
            }
            *reinterpret_cast<int32_t*>(IdentityStructure) = Identity;
            *reinterpret_cast<uintptr_t*>(IdentityStructure + Offsets::Capabilities::Capabilities) =
                Roblox::GetCapabilities(&Identity);
        }
        catch (...)
        {
        }
    }
}

uintptr_t task_scheduler::GetDataModel()
{
    __try
    {
        uintptr_t FakeDataModel = *reinterpret_cast<uintptr_t*>(Offsets::DataModel::FakeDataModelPointer);
        if (!FakeDataModel)
            return 0;
        return *reinterpret_cast<uintptr_t*>(FakeDataModel + Offsets::DataModel::FakeDataModelToDataModel);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return 0;
    }
}

uintptr_t task_scheduler::GetScriptContext(uintptr_t DataModel)
{
    if (!DataModel)
        return 0;

    return LookupScriptContextUncached(DataModel);
}

inline bool CheckMemory(uintptr_t address)
{
    if (address < 0x10000 || address > 0x7FFFFFFFFFFF)
        return false;

    MEMORY_BASIC_INFORMATION mbi;
    if (VirtualQuery(reinterpret_cast<void*>(address), &mbi, sizeof(mbi)) == 0)
        return false;

    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD) || mbi.State != MEM_COMMIT)
        return false;

    return true;
}

inline lua_State* GetLuaStateForInstance(uintptr_t sc)
{
    if (!sc)
        return nullptr;
    __try
    {
        uintptr_t identity = 2;
        uintptr_t script = 0;
        lua_State* state = Roblox::GetLuaStateForInstance(sc, &identity, &script);
        if (!state || !CheckMemory(reinterpret_cast<uintptr_t>(state)) || state->tt != LUA_TTHREAD || !state->global)
            return nullptr;
        return state;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return nullptr;
    }
}

// Scoped ScriptContext require bypass. The client-wide byte that lets a
// sandboxed thread require a game module is flipped on only while one of our
// own threads (identity 8) is inside require(), then restored to whatever it
// was. Between calls the byte reads clear, so memory-sampling integrity checks
// never see a lifted flag. The wrapper is a C function-pointer swap on the
// shared `require` closure, so it survives yielding/deferred callbacks that a
// per-thread Lua wrapper never saw, and it stays a C closure to reflection.
static lua_CFunction g_OriginalRequireFunction = nullptr;
static uintptr_t g_RequireScriptContext = 0;

static int ScopedRequireDispatch(lua_State* L)
{
    const bool FromExecutor = L && L->userdata && L->userdata->Identity >= 8;
    BOOLEAN* Bypass = nullptr;
    BOOLEAN Previous = FALSE;
    if (FromExecutor && g_RequireScriptContext && CheckMemory(g_RequireScriptContext))
    {
        Bypass = reinterpret_cast<BOOLEAN*>(g_RequireScriptContext + Offsets::ExtraSpace::RequireBypass);
        Previous = *Bypass;
        *Bypass = TRUE;
    }

    struct BypassRestore
    {
        BOOLEAN* ptr = nullptr;
        BOOLEAN previous = FALSE;
        ~BypassRestore()
        {
            if (ptr)
                *ptr = previous;
        }
    } restore{Bypass, Previous};

    return g_OriginalRequireFunction ? g_OriginalRequireFunction(L) : 0;
}

static void InstallScopedRequire(lua_State* L)
{
    if (!L || !L->gt)
        return;

    g_RequireScriptContext = task_scheduler::GetScriptContext(Shared::LastDataModel);

    const int Top = lua_gettop(L);
    lua_getglobal(L, "require");
    if (lua_isfunction(L, -1))
    {
        Closure* Require = clvalue(luaA_toobject(L, -1));
        if (Require && Require->isC && Require->c.f != ScopedRequireDispatch)
        {
            g_OriginalRequireFunction = Require->c.f;
            Require->c.f = ScopedRequireDispatch;
        }
    }
    lua_settop(L, Top);
}

lua_State* task_scheduler::GetLuaState(uintptr_t ScriptContext, uintptr_t Identity, uintptr_t Script)
{
    return Roblox::GetLuaStateForInstance(ScriptContext, &Identity, &Script);
}

static bool IsGameLoaded(uintptr_t Datamodel)
{
    if (!Datamodel)
        return 0;
    __try
    {
        return *reinterpret_cast<int64_t*>(Datamodel + ClientOffsets::DataModel::PlaceId) > 0;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return 0;
    }
}

static void InvokeExecutionCallback(const Execution::ResultCallback& Callback, const Execution::Result& Result)
{
    if (!Callback)
        return;
    try
    {
        Callback(Result);
    }
    catch (...)
    {
    }
}

// Whole queue per tick: handing out one script per step made a batch of N
// scripts cost N frames before the last one even loaded.
static void DrainExecutionQueue(lua_State* L)
{
    if (Shared::CurrentTeleportState.load(std::memory_order_acquire) != Shared::TeleportState::Ready ||
        !Shared::IsInitializedOnGame.load(std::memory_order_acquire))
        return;

    std::vector<std::string> PendingSource;
    std::vector<Shared::CompiledExecutionRequest> PendingBytecode;
    {
        std::lock_guard<std::mutex> lock(Shared::ExecutionRequestsMutex);
        if (!L || (Shared::ExecutionRequests.empty() && Shared::CompiledExecutionRequests.empty()))
            return;

        PendingSource.swap(Shared::ExecutionRequests);
        PendingBytecode.swap(Shared::CompiledExecutionRequests);
    }

    if (!PendingBytecode.empty() || !PendingSource.empty())
        g_LastUserScriptActivityMs.store(GetTickCount64(), std::memory_order_release);

    std::vector<std::pair<Execution::ResultCallback, Execution::Result>> Completions;
    Completions.reserve(PendingBytecode.size());
    const auto drainStart = std::chrono::steady_clock::now();
    constexpr auto kFrameBudget = std::chrono::milliseconds(8);
    size_t executedBytecode = 0;
    size_t nextBytecodeIdx = 0;
    for (; nextBytecodeIdx < PendingBytecode.size(); ++nextBytecodeIdx)
    {
        if (Shared::CurrentTeleportState.load(std::memory_order_acquire) != Shared::TeleportState::Ready)
            break;
        auto& Request = PendingBytecode[nextBytecodeIdx];
        if (Request.Bytecode.empty())
            continue;
        if (executedBytecode > 0 && ((executedBytecode & 3) == 0 || Request.Bytecode.size() > 4096) &&
            (std::chrono::steady_clock::now() - drainStart) >= kFrameBudget)
            break;
        if (!Request.Callback)
        {
            Execution::ExecuteBytecode(L, Request.Bytecode, Request.Compile);
        }
        else
        {
            Execution::Result Result = Execution::ExecuteBytecodeDetailed(L, Request.Bytecode, Request.Compile);
            Completions.emplace_back(std::move(Request.Callback), std::move(Result));
        }
        ++executedBytecode;
    }
    size_t nextSourceIdx = 0;
    for (; nextSourceIdx < PendingSource.size(); ++nextSourceIdx)
    {
        if (Shared::CurrentTeleportState.load(std::memory_order_acquire) != Shared::TeleportState::Ready)
            break;
        std::string& Script = PendingSource[nextSourceIdx];
        if (Script.empty())
            continue;
        if (executedBytecode > 0 && ((executedBytecode & 3) == 0 || Script.size() > 4096) &&
            (std::chrono::steady_clock::now() - drainStart) >= kFrameBudget)
            break;
        Execution::ExecuteScript(L, std::move(Script));
        ++executedBytecode;
    }
    if (nextBytecodeIdx < PendingBytecode.size() || nextSourceIdx < PendingSource.size())
    {
        std::lock_guard<std::mutex> lock(Shared::ExecutionRequestsMutex);
        if (nextBytecodeIdx < PendingBytecode.size())
        {
            std::vector<Shared::CompiledExecutionRequest> Remaining;
            Remaining.reserve((PendingBytecode.size() - nextBytecodeIdx) + Shared::CompiledExecutionRequests.size());
            for (size_t i = nextBytecodeIdx; i < PendingBytecode.size(); ++i)
                Remaining.push_back(std::move(PendingBytecode[i]));
            for (auto& queued : Shared::CompiledExecutionRequests)
                Remaining.push_back(std::move(queued));
            Shared::CompiledExecutionRequests.swap(Remaining);
        }
        if (nextSourceIdx < PendingSource.size())
        {
            std::vector<std::string> Remaining;
            Remaining.reserve((PendingSource.size() - nextSourceIdx) + Shared::ExecutionRequests.size());
            for (size_t i = nextSourceIdx; i < PendingSource.size(); ++i)
                Remaining.push_back(std::move(PendingSource[i]));
            for (auto& queued : Shared::ExecutionRequests)
                Remaining.push_back(std::move(queued));
            Shared::ExecutionRequests.swap(Remaining);
        }
    }
    for (auto& Completion : Completions)
        InvokeExecutionCallback(Completion.first, Completion.second);
}

static void RefreshInstanceSessionInfo(lua_State* L, uint64_t* outPlaceId = nullptr);

int ScriptsHandler(lua_State* L)
{
    lua_State* BoundExecutorThread = static_cast<lua_State*>(lua_touserdata(L, lua_upvalueindex(1)));
    if (!BoundExecutorThread || BoundExecutorThread != Shared::ExploitThread)
        return 0;

    static ULONGLONG s_lastSessionPollMs = 0;
    const ULONGLONG nowMs = GetTickCount64();
    if (nowMs - s_lastSessionPollMs >= 2000)
    {
        s_lastSessionPollMs = nowMs;
        const auto self = Instances::GetSelf();
        if (self.username.empty() || self.placeId == 0 || self.jobId.empty())
            RefreshInstanceSessionInfo(BoundExecutorThread, nullptr);
    }

    DrainExecutionQueue(BoundExecutorThread);

    Raknet::ProcessCallbacks(BoundExecutorThread);

    Yielding::RunYield();

    return 0;
}

static bool InstallJobVtableSafely()
{
    __try
    {
        if (!Shared::LastWaitingHybridScriptsJob || !Shared::HybridJobVtable ||
            !CheckMemory(Shared::LastWaitingHybridScriptsJob))
            return false;
        *reinterpret_cast<uintptr_t**>(Shared::LastWaitingHybridScriptsJob) =
            static_cast<uintptr_t*>(Shared::HybridJobVtable);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

static void RestoreJobVtableSafely()
{
    __try
    {
        if (Shared::LastWaitingHybridScriptsJob && Shared::OriginalHybridJobVtable &&
            CheckMemory(Shared::LastWaitingHybridScriptsJob) &&
            *reinterpret_cast<uintptr_t**>(Shared::LastWaitingHybridScriptsJob) == Shared::HybridJobVtable)
        {
            *reinterpret_cast<uintptr_t**>(Shared::LastWaitingHybridScriptsJob) = Shared::OriginalHybridJobVtable;
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
}

static std::mutex g_StepHookMutex;
static int g_InitExceptionCount = 0;
constexpr int kMaxInitExceptions = 3;

static std::atomic<uint64_t> g_LastStepTickMs{0};
static std::atomic<uint64_t> g_LoadingStartTickMs{0};
static std::atomic<DWORD> g_StepThreadId{0};
static std::atomic<const char*> g_StepPhase{"idle"};
static std::atomic<bool> g_InStepHook{false};
static std::atomic<bool> g_WatchdogStarted{false};

static void DescribeAddress(uintptr_t addr, char* out, size_t outSize)
{
    HMODULE mod = nullptr;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(addr), &mod) &&
        mod)
    {
        char path[MAX_PATH]{};
        GetModuleFileNameA(mod, path, MAX_PATH);
        const char* base = strrchr(path, '\\');
        base = base ? base + 1 : path;
        snprintf(out, outSize, "%s+0x%llX", base,
                 static_cast<unsigned long long>(addr - reinterpret_cast<uintptr_t>(mod)));
        return;
    }
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<const void*>(addr), &mbi, sizeof(mbi)) && mbi.AllocationBase)
    {
        snprintf(out, outSize, "alloc(0x%p)+0x%llX", mbi.AllocationBase,
                 static_cast<unsigned long long>(addr - reinterpret_cast<uintptr_t>(mbi.AllocationBase)));
        return;
    }
    snprintf(out, outSize, "unknown");
}

static bool TryDumpLuaStateStack(uintptr_t cand, char* out, size_t outSize)
{
    if (!CheckMemory(cand) || !CheckMemory(cand + sizeof(lua_State)))
        return false;
    __try
    {
        auto* L = reinterpret_cast<lua_State*>(cand);
        if (L->tt != LUA_TTHREAD)
            return false;
        if (!L->global || !CheckMemory(reinterpret_cast<uintptr_t>(L->global)))
            return false;
        if (!L->base_ci || !L->ci || L->ci < L->base_ci || (L->ci - L->base_ci) > 512)
            return false;
        if (!CheckMemory(reinterpret_cast<uintptr_t>(L->ci)))
            return false;

        size_t pos = 0;
        pos += static_cast<size_t>(snprintf(out + pos, outSize - pos, "L=%p depth=%td [", L, L->ci - L->base_ci));
        int frames = 0;
        for (CallInfo* ci = L->ci; ci >= L->base_ci && frames < 12 && pos + 64 < outSize; --ci, ++frames)
        {
            if (!CheckMemory(reinterpret_cast<uintptr_t>(ci)) || !ci->func ||
                !CheckMemory(reinterpret_cast<uintptr_t>(ci->func)))
                break;
            if (!ttisfunction(ci->func))
                continue;
            Closure* cl = clvalue(ci->func);
            if (!cl || !CheckMemory(reinterpret_cast<uintptr_t>(cl)))
                continue;
            if (cl->isC)
            {
                TString* dnTs = static_cast<TString*>(cl->c.debugname);
                const char* dn = (dnTs && CheckMemory(reinterpret_cast<uintptr_t>(dnTs))) ? getstr(dnTs) : "?";
                char fdesc[64]{};
                DescribeAddress(reinterpret_cast<uintptr_t>(static_cast<lua_CFunction>(cl->c.f)), fdesc, sizeof(fdesc));
                pos += static_cast<size_t>(snprintf(out + pos, outSize - pos, "C:%s(%s) <- ", dn, fdesc));
            }
            else
            {
                Proto* p = cl->l.p;
                if (p && CheckMemory(reinterpret_cast<uintptr_t>(p)))
                {
                    TString* srcTs = static_cast<TString*>(p->source);
                    const char* src = (srcTs && CheckMemory(reinterpret_cast<uintptr_t>(srcTs))) ? getstr(srcTs) : "?";
                    TString* dnTs = static_cast<TString*>(p->debugname);
                    const char* dn = (dnTs && CheckMemory(reinterpret_cast<uintptr_t>(dnTs))) ? getstr(dnTs) : "";
                    int pc = -1;
                    Instruction* code = static_cast<Instruction*>(p->code);
                    if (ci->savedpc && code && ci->savedpc >= code && (ci->savedpc - code) < p->sizecode)
                        pc = static_cast<int>(ci->savedpc - code);
                    pos += static_cast<size_t>(
                        snprintf(out + pos, outSize - pos, "L:%s:%d(%s)@pc=%d <- ", src, p->linedefined, dn, pc));
                }
            }
        }
        if (pos + 2 < outSize)
            snprintf(out + pos, outSize - pos, "]");
        if (L->ci && L->ci->base && L->top && L->top > L->ci->base && pos + 32 < outSize)
        {
            pos = strlen(out);
            pos += static_cast<size_t>(snprintf(out + pos, outSize - pos, " vals=["));
            int n = 0;
            for (TValue* v = L->ci->base; v < L->top && n < 10 && pos + 32 < outSize; ++v, ++n)
            {
                if (!CheckMemory(reinterpret_cast<uintptr_t>(v)))
                    break;
                if (v->tt == LUA_TNUMBER)
                    pos += static_cast<size_t>(snprintf(out + pos, outSize - pos, "%.4g,", v->value.n));
                else if (v->tt == LUA_TSTRING && v->value.gc && CheckMemory(reinterpret_cast<uintptr_t>(v->value.gc)))
                    pos += static_cast<size_t>(snprintf(out + pos, outSize - pos, "\"%.16s\",",
                                                        getstr(reinterpret_cast<TString*>(v->value.gc))));
                else
                    pos += static_cast<size_t>(snprintf(out + pos, outSize - pos, "t%d,", v->tt));
            }
            if (pos + 2 < outSize)
                snprintf(out + pos, outSize - pos, "]");
        }
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

// Captures stack text only; caller logs after ResumeThread so no log/heap lock is
// taken while the target thread is suspended.
static bool DumpLuaStackFromContext(const CONTEXT& ctx, char* out, size_t outSize)
{
    if (!out || outSize == 0)
        return false;
    out[0] = '\0';
    const uintptr_t regs[] = {
        ctx.Rax, ctx.Rbx, ctx.Rcx, ctx.Rdx, ctx.Rsi, ctx.Rdi, ctx.Rbp, ctx.Rsp,
        ctx.R8,  ctx.R9,  ctx.R10, ctx.R11, ctx.R12, ctx.R13, ctx.R14, ctx.R15,
    };
    char buf[1024]{};
    for (uintptr_t r : regs)
    {
        if (TryDumpLuaStateStack(r, buf, sizeof(buf)))
        {
            snprintf(out, outSize, "LuaStack(reg) %s", buf);
            return true;
        }
    }
    if (ctx.Rsp > 0x10000)
    {
        const uintptr_t* sp = reinterpret_cast<const uintptr_t*>(ctx.Rsp);
        for (int s = 0; s < 64; ++s)
        {
            uintptr_t val = 0;
            __try
            {
                val = sp[s];
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                break;
            }
            if (TryDumpLuaStateStack(val, buf, sizeof(buf)))
            {
                snprintf(out, outSize, "LuaStack(rsp+%d) %s", s * 8, buf);
                return true;
            }
        }
    }
    return false;
}

static void StartHangWatchdogOnce()
{
    if (g_WatchdogStarted.exchange(true))
        return;

    std::thread(
        []()
        {
            wchar_t watchdogMarker[MAX_PATH]{};
            {
                wchar_t appdata[MAX_PATH]{};
                const DWORD len = GetEnvironmentVariableW(L"APPDATA", appdata, MAX_PATH);
                if (len > 0 && len < MAX_PATH)
                    swprintf_s(watchdogMarker, L"%s\\Orion\\watchdog.on", appdata);
            }
            bool reported = false;
            while (true)
            {
                Sleep(1000);
                // Stack-sampling every process thread is diagnostic-only and can
                // stall a big game while it loads; require an explicit marker.
                if (watchdogMarker[0] == L'\0' || GetFileAttributesW(watchdogMarker) == INVALID_FILE_ATTRIBUTES ||
                    !FeatureGates::Logs() || !Shared::IsInitializedOnGame || Shared::JobStepLocked)
                {
                    reported = false;
                    continue;
                }
                const uint64_t last = g_LastStepTickMs.load(std::memory_order_acquire);
                const uint64_t now = GetTickCount64();
                if (last == 0 || now <= last)
                {
                    reported = false;
                    continue;
                }
                const uint64_t stalledMs = now - last;
                if (stalledMs < 3000)
                {
                    reported = false;
                    continue;
                }
                if (reported)
                    continue;
                reported = true;

                const DWORD tid = g_StepThreadId.load(std::memory_order_acquire);
                const char* phase = g_StepPhase.load(std::memory_order_acquire);
                const bool inHook = g_InStepHook.load(std::memory_order_acquire);

                uintptr_t rip = 0;
                uintptr_t rip2 = 0;
                uintptr_t rsp = 0;
                char ripDesc[128] = "unavailable";
                char rip2Desc[128] = "unavailable";
                if (tid != 0)
                {
                    HANDLE hThread =
                        OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, tid);
                    if (hThread)
                    {
                        auto sampleRip = [&](uintptr_t& outRip, uintptr_t& outRsp, char* desc, size_t descSz)
                        {
                            if (SuspendThread(hThread) != static_cast<DWORD>(-1))
                            {
                                CONTEXT ctx{};
                                ctx.ContextFlags = CONTEXT_CONTROL;
                                if (GetThreadContext(hThread, &ctx))
                                {
                                    outRip = static_cast<uintptr_t>(ctx.Rip);
                                    outRsp = static_cast<uintptr_t>(ctx.Rsp);
                                    DescribeAddress(outRip, desc, descSz);
                                }
                                ResumeThread(hThread);
                            }
                        };
                        sampleRip(rip, rsp, ripDesc, sizeof(ripDesc));
                        Sleep(200);
                        uintptr_t rsp2 = 0;
                        sampleRip(rip2, rsp2, rip2Desc, sizeof(rip2Desc));
                        CloseHandle(hThread);
                    }
                }

                LOGF("Watchdog",
                     "HANG DETECTED (%llums): phase=%s inStepHook=%d tid=%lu rip1=0x%llX (%s) rip2=0x%llX (%s) %s "
                     "rsp=0x%llX",
                     static_cast<unsigned long long>(stalledMs), phase ? phase : "null", inHook ? 1 : 0,
                     static_cast<unsigned long>(tid), static_cast<unsigned long long>(rip), ripDesc,
                     static_cast<unsigned long long>(rip2), rip2Desc,
                     (rip != 0 && rip == rip2) ? "[STUCK/BLOCKED]" : "[SPINNING]",
                     static_cast<unsigned long long>(rsp));

                // Dump any thread in this process that is spinning outside ntdll/win32u
                // OR has a return address inside Module.dll on its stack.
                HMODULE selfMod = nullptr;
                GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                       GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   reinterpret_cast<LPCSTR>(&DescribeAddress), &selfMod);
                uintptr_t selfStart = reinterpret_cast<uintptr_t>(selfMod);
                if (!selfStart)
                {
                    MEMORY_BASIC_INFORMATION mbi{};
                    if (VirtualQuery(reinterpret_cast<const void*>(&DescribeAddress), &mbi, sizeof(mbi)) &&
                        mbi.AllocationBase)
                    {
                        selfStart = reinterpret_cast<uintptr_t>(mbi.AllocationBase);
                    }
                }
                uintptr_t selfEnd = 0;
                if (selfStart)
                {
                    __try
                    {
                        auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(selfStart);
                        if (dos->e_magic == IMAGE_DOS_SIGNATURE)
                        {
                            auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(selfStart + dos->e_lfanew);
                            if (nt->Signature == IMAGE_NT_SIGNATURE)
                                selfEnd = selfStart + nt->OptionalHeader.SizeOfImage;
                        }
                    }
                    __except (EXCEPTION_EXECUTE_HANDLER)
                    {
                    }
                    if (!selfEnd)
                        selfEnd = selfStart + 0x600000;
                }

                const DWORD myPid = GetCurrentProcessId();
                const DWORD myTid = GetCurrentThreadId();
                HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
                if (snap != INVALID_HANDLE_VALUE)
                {
                    THREADENTRY32 te{};
                    te.dwSize = sizeof(te);
                    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te))
                    {
                        if (te.th32OwnerProcessID != myPid || te.th32ThreadID == myTid)
                            continue;
                        HANDLE hT = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION,
                                               FALSE, te.th32ThreadID);
                        if (!hT)
                            continue;
                        if (SuspendThread(hT) != static_cast<DWORD>(-1))
                        {
                            CONTEXT tctx{};
                            tctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
                            if (GetThreadContext(hT, &tctx))
                            {
                                const uintptr_t tRip = static_cast<uintptr_t>(tctx.Rip);
                                char tDesc[128]{};
                                DescribeAddress(tRip, tDesc, sizeof(tDesc));

                                char modHits[256]{};
                                size_t hitPos = 0;
                                if (selfStart && selfEnd && tctx.Rsp > 0x10000)
                                {
                                    const uintptr_t* sp = reinterpret_cast<const uintptr_t*>(tctx.Rsp);
                                    for (int s = 0; s < 512 && hitPos + 24 < sizeof(modHits); ++s)
                                    {
                                        uintptr_t val = 0;
                                        __try
                                        {
                                            val = sp[s];
                                        }
                                        __except (EXCEPTION_EXECUTE_HANDLER)
                                        {
                                            break;
                                        }
                                        if (val >= selfStart && val < selfEnd)
                                        {
                                            hitPos += static_cast<size_t>(
                                                snprintf(modHits + hitPos, sizeof(modHits) - hitPos, "+0x%llX ",
                                                         static_cast<unsigned long long>(val - selfStart)));
                                        }
                                    }
                                }

                                const bool inSystemWait = strstr(tDesc, "ntdll.dll") != nullptr ||
                                                          strstr(tDesc, "win32u.dll") != nullptr ||
                                                          strstr(tDesc, "KERNELBASE.dll") != nullptr;
                                if (!inSystemWait || hitPos > 0)
                                {
                                    if (!inSystemWait)
                                    {
                                        char luaStack1[1024]{};
                                        DumpLuaStackFromContext(tctx, luaStack1, sizeof(luaStack1));
                                        ResumeThread(hT);
                                        Sleep(50);
                                        uintptr_t tRip2 = tRip;
                                        char tDesc2[128]{};
                                        char luaStack2[1024]{};
                                        bool gotSecond = false;
                                        if (SuspendThread(hT) != static_cast<DWORD>(-1))
                                        {
                                            CONTEXT tctx2{};
                                            tctx2.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
                                            if (GetThreadContext(hT, &tctx2))
                                            {
                                                tRip2 = static_cast<uintptr_t>(tctx2.Rip);
                                                DescribeAddress(tRip2, tDesc2, sizeof(tDesc2));
                                                DumpLuaStackFromContext(tctx2, luaStack2, sizeof(luaStack2));
                                                gotSecond = true;
                                            }
                                            ResumeThread(hT);
                                        }
                                        if (gotSecond)
                                        {
                                            LOGF("Watchdog", "  Thread tid=%lu rip1=%s rip2=%s [%s] moduleStack=[%s]",
                                                 static_cast<unsigned long>(te.th32ThreadID), tDesc, tDesc2,
                                                 (tRip == tRip2) ? "STUCK/BLOCKED" : "SPINNING", modHits);
                                        }
                                        if (luaStack1[0])
                                        {
                                            LOGF("Watchdog", "  %s tid=%lu", luaStack1,
                                                 static_cast<unsigned long>(te.th32ThreadID));
                                        }
                                        if (luaStack2[0])
                                        {
                                            LOGF("Watchdog", "  %s tid=%lu", luaStack2,
                                                 static_cast<unsigned long>(te.th32ThreadID));
                                        }
                                    }
                                    else
                                    {
                                        LOGF("Watchdog", "  Thread tid=%lu rip=%s moduleStack=[%s]",
                                             static_cast<unsigned long>(te.th32ThreadID), tDesc, modHits);
                                    }
                                }
                            }
                            ResumeThread(hT);
                        }
                        CloseHandle(hT);
                    }
                    CloseHandle(snap);
                }
            }
        })
        .detach();
}

static std::mutex g_ArmedTpMutex;
static std::vector<std::string> g_ArmedTpScripts;

void Reset(const char* Reason = "unknown")
{
    const char* resetReason = Reason ? Reason : "unknown";
    Health::RecordReset(resetReason);
    {
        char resetDetail[192]{};
        snprintf(resetDetail, sizeof(resetDetail), "generation=%llu reason=%s",
                 static_cast<unsigned long long>(Health::Get().generation), resetReason);
        EventLog::Emit("Reset", resetDetail);
    }
    Shared::CurrentTeleportState.store(Shared::TeleportState::Leaving, std::memory_order_release);
    Shared::JobStepLocked.store(true, std::memory_order_release);
    Shared::IsInitializedOnGame.store(false, std::memory_order_release);
    Shared::AnyUserScriptRequested.store(false, std::memory_order_release);
    g_InitExceptionCount = 0;
    Shared::StateGeneration.fetch_add(1, std::memory_order_acq_rel);
    g_LastUserScriptActivityMs.store(0, std::memory_order_release);

    std::lock_guard<std::mutex> stepLock(g_StepHookMutex);

    RestoreJobVtableSafely();

    // A DataModel change can tear down the old Luau state before we observe it
    // here. Never call lua_unref() (or anything else that dereferences the old
    // lua_State*) during reset: drop the C++ side state and let the dying
    // registry release its own references. Clearing these pointers first makes
    // every ResetLibraryState() take its no-Lua release path.
    Shared::StoreExploitThread(nullptr);
    Shared::StoreRobloxState(nullptr);
    // These belong to the old DataModel's Luau global state. Clearing them
    // prevents a later lua_unref() from interpreting a stale registry index in
    // the new state (which faults at luaO_nilobject with 0xC0000005).
    Shared::RobloxPcallRef = LUA_NOREF;
    Shared::RobloxPcallGlobal = nullptr;
    Shared::LastWaitingHybridScriptsJob = 0;
    Shared::ScriptContext = 0;
    Shared::HiddenGuiPtr.store(0, std::memory_order_release);
    g_RequireScriptContext = 0;

    // Wait briefly in Leaving so fast in-flight workers observe the incremented
    // StateGeneration before per-library state is torn down.
    for (int waitMs = 0; waitMs < 150 && g_ActiveYieldResumptions.load(std::memory_order_acquire) > 0; ++waitMs)
        Sleep(1);
    g_ActiveYieldResumptions.store(0, std::memory_order_release);

    Websocket::teardown();
    Drawing::ResetLibraryState();
    Script::ResetLibraryState();
    Luaui::ResetLibraryState(nullptr);
    Closures::ResetLibraryState();
    Signals::ResetLibraryState();
    Reflection::ResetLibraryState();
    LuaStateProxy::ResetLibraryState();
    Actor::ResetLibraryState();
    Miscellaneous::ResetLibraryState();
    Oth::ResetLibrary();
    RemoteSpy::ResetLibraryState();
    Execution::ResetPerfState();
    Hooks::ResetHookState();

    {
        std::lock_guard<std::mutex> lock(Shared::YieldQueueMutex);
        std::queue<std::function<void()>> empty;
        Shared::YieldQueue.swap(empty);
    }
    std::vector<Execution::ResultCallback> CancelledCallbacks;
    {
        std::lock_guard<std::mutex> lock(Shared::ExecutionRequestsMutex);
        Shared::ExecutionRequests.clear();
        for (auto& Request : Shared::CompiledExecutionRequests)
        {
            if (Request.Callback)
                CancelledCallbacks.push_back(std::move(Request.Callback));
        }
        Shared::CompiledExecutionRequests.clear();
    }
    if (!CancelledCallbacks.empty())
    {
        Execution::Result Cancelled;
        Cancelled.code = Execution::ResultCode::Cancelled;
        Cancelled.error = "Execution cancelled because the game state reset";
        for (auto& Callback : CancelledCallbacks)
            InvokeExecutionCallback(Callback, Cancelled);
    }
    {
        std::vector<std::string> unrun;
        {
            std::lock_guard<std::mutex> lock(g_ArmedTpMutex);
            unrun.swap(g_ArmedTpScripts);
        }
        if (!unrun.empty())
        {
            std::lock_guard<std::mutex> tpLock(Shared::TeleportQueueMutex);
            Shared::TeleportQueue.insert(Shared::TeleportQueue.begin(), std::make_move_iterator(unrun.begin()),
                                         std::make_move_iterator(unrun.end()));
        }
    }
    {
        std::unique_lock<std::shared_mutex> lock(Shared::ExecutorClosuresMutex);
        Shared::ExecutorClosures.clear();
    }
    Raknet::ResetHook(false);
    Net::ResetLibraryState(nullptr);

    // ImGui belongs to the render thread; this runs on the game thread.
    module::core::graphics::ui::c_ui::queue_toast("Teleport Handler",
                                                  "Handler is working hard to keep this session running smoothly.");
}

static int RunArmedTeleportScripts(lua_State*)
{
    std::vector<std::string> scripts;
    {
        std::lock_guard<std::mutex> lock(g_ArmedTpMutex);
        scripts.swap(g_ArmedTpScripts);
    }
    for (std::string& script : scripts)
    {
        if (!script.empty())
            task_scheduler::RequestExecution(std::move(script));
    }
    return 0;
}

static void DispatchTeleportQueue()
{
    std::vector<std::string> pendingTeleportScripts;
    {
        std::lock_guard<std::mutex> lock(Shared::TeleportQueueMutex);
        pendingTeleportScripts.swap(Shared::TeleportQueue);
    }
    if (pendingTeleportScripts.empty())
        return;

    {
        std::lock_guard<std::mutex> lock(g_ArmedTpMutex);
        for (std::string& script : pendingTeleportScripts)
        {
            if (!script.empty())
                g_ArmedTpScripts.push_back(std::move(script));
        }
        if (g_ArmedTpScripts.empty())
            return;
    }

    if (Shared::ExploitThread)
    {
        std::string dispatchGlobal = XORSTR("__orion_dispatch_tp");
        lua_pushcclosure(Shared::ExploitThread, RunArmedTeleportScripts, dispatchGlobal.c_str(), 0);
        lua_setglobal(Shared::ExploitThread, dispatchGlobal.c_str());
    }

    LOGF("TaskScheduler", "Arming %zu queued teleport script(s) for post-load dispatch", pendingTeleportScripts.size());
    task_scheduler::RequestExecution(XORSTR("local t0 = os.clock()\n"
                                            "while not game:IsLoaded() and (os.clock() - t0) < 15 do task.wait() end\n"
                                            "local p = game:GetService('Players')\n"
                                            "local t1 = os.clock()\n"
                                            "while not p.LocalPlayer and (os.clock() - t1) < 15 do task.wait() end\n"
                                            "task.wait(0.25)\n"
                                            "if __orion_dispatch_tp then __orion_dispatch_tp() end"));
}

static void RefreshInstanceSessionInfo(lua_State* L, uint64_t* outPlaceId)
{
    if (!L)
        return;

    uint64_t placeId = 0;
    std::string jobId;
    std::string username;

    const int top = lua_gettop(L);
    lua_getglobal(L, "game");
    if (!lua_isnil(L, -1))
    {
        auto readField = [&](int objIdx, const char* name) -> bool
        {
            lua_pushcfunction(
                L,
                [](lua_State* S) -> int
                {
                    lua_getfield(S, 1, lua_tostring(S, 2));
                    return 1;
                },
                "__orion_session_get");
            lua_pushvalue(L, objIdx);
            lua_pushstring(L, name);
            if (lua_pcall(L, 2, 1, 0) != LUA_OK)
            {
                lua_pop(L, 1);
                return false;
            }
            return true;
        };

        const int gameIdx = lua_gettop(L);
        if (readField(gameIdx, "PlaceId"))
        {
            if (lua_isnumber(L, -1))
                placeId = static_cast<uint64_t>(lua_tonumber(L, -1));
            lua_pop(L, 1);
        }
        if (readField(gameIdx, "JobId"))
        {
            if (lua_isstring(L, -1))
                jobId = lua_tostring(L, -1);
            lua_pop(L, 1);
        }
        if (readField(gameIdx, "Players"))
        {
            if (!lua_isnil(L, -1))
            {
                const int playersIdx = lua_gettop(L);
                if (readField(playersIdx, "LocalPlayer"))
                {
                    if (!lua_isnil(L, -1))
                    {
                        const int lpIdx = lua_gettop(L);
                        if (readField(lpIdx, "Name"))
                        {
                            if (lua_isstring(L, -1))
                                username = lua_tostring(L, -1);
                            lua_pop(L, 1);
                        }
                    }
                    lua_pop(L, 1);
                }
            }
            lua_pop(L, 1);
        }
    }
    lua_settop(L, top);

    if (outPlaceId)
        *outPlaceId = placeId;
    Instances::UpdateSelfSession(username, placeId, jobId);
}

// Health helpers keep std::string temporaries out of the SEH guarded
// initialization functions (MSVC C2712: __try + object unwinding).
static bool CheckVersionGuard()
{
    Health::SetPhase("version guard");
    const VersionGuard::Result& version = VersionGuard::Evaluate();
    if (version.supported)
        return true;

    Health::MarkUnsupported(version.actualVersion);
    char message[320]{};
    snprintf(message, sizeof(message), "Unsupported Roblox client '%s' (expected %s): initialization blocked",
             version.actualVersion.empty() ? "unknown" : version.actualVersion.c_str(),
             version.supportedVersion.c_str());
    ReportSchedulerError(message);
    Health::SetComponent("Scheduler", false, message);
    // Keep retries off for this DataModel; Reset() clears the lock when the
    // player joins another game and the guard is re-evaluated.
    Shared::JobStepLocked = true;
    return false;
}

static void BeginGameInitializing()
{
    Health::SetState(Health::State::Initializing, "environment initialization");
}

static void MarkGameReady(const std::string& clientVersion)
{
    Health::MarkReady(clientVersion);
    Health::SetComponent("Scheduler", true, "initialized");
}

static void MarkInitFailed(const char* message)
{
    Health::SetState(Health::State::Failed, message ? message : "initialization failed");
    Health::SetComponent("Scheduler", false, message ? message : "initialization failed");
}

static void EmitGameInitEvent(uint64_t placeId)
{
    const Health::Snapshot snapshot = Health::Get();
    std::string detail = "place_id=" + std::to_string(placeId) + " client=" + snapshot.clientVersion;
    EventLog::Emit("GameInit", detail);
}

static void FinishResetToWaiting()
{
    Shared::LastDataModel = 0;
    Shared::CurrentTeleportState.store(Shared::TeleportState::Waiting, std::memory_order_release);
}

static bool ProbeDataModelIsLoaded(lua_State* mainThread)
{
    if (!mainThread || !CheckMemory(reinterpret_cast<uintptr_t>(mainThread)))
        return false;

    bool loaded = false;
    const int savedTop = lua_gettop(mainThread);
    lua_State* probe = lua_newthread(mainThread);
    if (!probe)
    {
        lua_settop(mainThread, savedTop);
        return false;
    }
    luaL_sandboxthread(probe);
    task_scheduler::SetThreadCapabilities(probe, 8, MaxCapabilities);
    lua_getglobal(probe, "game");
    if (lua_isuserdata(probe, -1))
    {
        lua_getfield(probe, -1, "IsLoaded");
        if (lua_isfunction(probe, -1))
        {
            lua_pushvalue(probe, -2);
            if (lua_pcall(probe, 1, 1, 0) == LUA_OK)
                loaded = lua_toboolean(probe, -1) != 0;
        }
    }
    lua_settop(mainThread, savedTop);
    return loaded;
}

static bool InitializeGameImpl()
{
    if (Shared::IsInitializedOnGame.load(std::memory_order_acquire))
        return true;

    if (!CheckVersionGuard())
        return false;

    BeginGameInitializing();

    if (!g_crashShieldInstalled.exchange(true))
        AddVectoredExceptionHandler(1, SkipExecuteFault);

    InitializationPhase = "ScriptContext lookup";
    Health::SetPhase("ScriptContext lookup");
    uintptr_t ScriptContext = task_scheduler::GetScriptContext(Shared::LastDataModel);

    if (!ScriptContext)
        return false;
    Shared::ScriptContext = ScriptContext;
    InitializationPhase = "native Lua state lookup";
    Health::SetPhase("native Lua state lookup");
    lua_State* MainThread = nullptr;
    __try
    {
        MainThread = GetLuaStateForInstance(ScriptContext);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }

    if (!MainThread)
    {
        ReportSchedulerError("Native Lua state lookup returned no valid thread");
        return false;
    }

    constexpr uint64_t kGameLoadedWaitCapMs = 10000;
    const uint64_t loadingStarted = g_LoadingStartTickMs.load(std::memory_order_acquire);
    const uint64_t elapsedLoadingMs = loadingStarted ? (GetTickCount64() - loadingStarted) : kGameLoadedWaitCapMs;
    if (elapsedLoadingMs < kGameLoadedWaitCapMs && !ProbeDataModelIsLoaded(MainThread))
    {
        Health::SetPhase("waiting game:IsLoaded()");
        return false;
    }

    Shared::StoreRobloxState(MainThread);

    InitializationPhase = "sync Luau flags";
    Health::SetPhase("sync Luau flags");
    SyncClientLuauFlags();

    InitializationPhase = "lua_newthread";
    Health::SetPhase("lua_newthread");
    lua_State* newExploitThread = lua_newthread(MainThread);
    if (!newExploitThread)
    {
        Shared::StoreRobloxState(nullptr);
        ReportSchedulerError("lua_newthread returned null");
        return false;
    }
    lua_ref(MainThread, -1);
    lua_pop(MainThread, 1);
    Shared::StoreExploitThread(newExploitThread);

    InitializationPhase = "sandbox thread";
    Health::SetPhase("sandbox thread");
    luaL_sandboxthread(newExploitThread);
    task_scheduler::SetThreadCapabilities(newExploitThread, 8, MaxCapabilities);
    InitializationPhase = "environment initialization";
    Health::SetPhase("environment initialization");
    Environment->initalizeEnvironment(newExploitThread);

    InitializationPhase = "scoped require hook";
    Health::SetPhase("scoped require hook");
    InstallScopedRequire(newExploitThread);

    Shared::CurrentTeleportState.store(Shared::TeleportState::Ready, std::memory_order_release);
    Shared::IsInitializedOnGame.store(true, std::memory_order_release);
    g_InitExceptionCount = 0;
    LastSchedulerError.clear();
    MarkGameReady(VersionGuard::Evaluate().actualVersion);
    LOGF("TaskScheduler", "Execution initialized: context=%p main=%p executor=%p",
         reinterpret_cast<void*>(ScriptContext), MainThread, newExploitThread);

    DispatchTeleportQueue();

    uint64_t currentPlaceId = 0;
    RefreshInstanceSessionInfo(newExploitThread, &currentPlaceId);
    EmitGameInitEvent(currentPlaceId);

    // Run auto-exec files only after the environment and any queued init
    // scripts are in place. This happens once per game/DataModel.
    AutoExec::RunForCurrentGame(currentPlaceId);

    return true;
}

static bool InitializeGame()
{
    __try
    {
        return InitializeGameImpl();
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        Shared::CurrentTeleportState.store(Shared::TeleportState::Loading, std::memory_order_release);
        Shared::IsInitializedOnGame.store(false, std::memory_order_release);
        Shared::StoreRobloxState(nullptr);
        Shared::StoreExploitThread(nullptr);
        ++g_InitExceptionCount;
        char Message[256]{};
        if (g_InitExceptionCount >= kMaxInitExceptions)
        {
            Shared::JobStepLocked.store(true, std::memory_order_release);
            snprintf(Message, sizeof(Message),
                     "Initialization exception 0x%08lX during %s (%d/%d) — locking step hook to stop retries",
                     GetExceptionCode(), InitializationPhase, g_InitExceptionCount, kMaxInitExceptions);
            MarkInitFailed(Message);
        }
        else
        {
            snprintf(Message, sizeof(Message), "Initialization exception 0x%08lX during %s (%d/%d)", GetExceptionCode(),
                     InitializationPhase, g_InitExceptionCount, kMaxInitExceptions);
        }
        ReportSchedulerError(Message);
        return false;
    }
}

static bool ExecuteGameImpl()
{
    if (Shared::CurrentTeleportState.load(std::memory_order_acquire) != Shared::TeleportState::Ready ||
        !Shared::IsInitializedOnGame.load(std::memory_order_acquire))
        return false;

    lua_State* exploitThread = Shared::LoadExploitThread();
    lua_State* robloxState = Shared::LoadRobloxState();
    if (!exploitThread || !robloxState)
        return false;

    g_StepPhase.store("DrainExecutionQueue", std::memory_order_release);
    DrainExecutionQueue(exploitThread);

    // UI callbacks are queued by the render thread and run here, on the thread
    // that owns the Lua state.
    g_StepPhase.store("RunPendingCallbacks", std::memory_order_release);
    module::core::graphics::ui::c_ui::run_pending_callbacks(exploitThread);

    // Immediate-mode ImGui: the Lua callback rebuilds this frame's widgets.
    Luaui::run_on_render(exploitThread);

    g_StepPhase.store("DrawingImmediate::Render", std::memory_order_release);
    DrawingImmediate::Render(exploitThread);
    g_StepPhase.store("Raknet", std::memory_order_release);
    if (FeatureGates::RaknetEnabled() || FeatureGates::NetEnabled())
    {
        // Job lookups walk every task job and VirtualQuery each one, so retry the
        // hook / diagnostic scan at most twice a second instead of every frame.
        static ULONGLONG s_lastRaknetProbeTick = 0;
        const ULONGLONG probeNow = GetTickCount64();
        if (probeNow - s_lastRaknetProbeTick >= 500)
        {
            s_lastRaknetProbeTick = probeNow;
            if (!Raknet::hooked)
            {
                if (uintptr_t peerJob = task_scheduler::GetJobByTypeName(ClientOffsets::RakNet::JobNameSend, 0))
                    Raknet::InitializeHook(peerJob);
            }
            if (Raknet::NeedsDiagScan())
                Raknet::DiagScan(exploitThread,
                                 task_scheduler::GetJobByTypeName(ClientOffsets::RakNet::JobNameRecv, 0));
        }
        Raknet::ProcessCallbacks(exploitThread);
    }
    RemoteSpy::Tick(exploitThread);
    g_StepPhase.store("Yielding::RunYield", std::memory_order_release);
    Yielding::RunYield();
    Script::TickGCPause();
    g_StepPhase.store("ExecuteGameImpl_done", std::memory_order_release);
    return true;
}

static bool ExecuteGame()
{
    __try
    {
        return ExecuteGameImpl();
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        ReportSchedulerError("Script dispatch raised a memory exception");
        return false;
    }
}

static uintptr_t stepHook(uintptr_t Job, uintptr_t Stats)
{
    const Shared::JobStep_t origStep =
        std::atomic_ref<Shared::JobStep_t>(Shared::OriginalStepFunction).load(std::memory_order_acquire);
    if (!origStep || origStep == &stepHook)
        return 0;

    g_StepThreadId.store(GetCurrentThreadId(), std::memory_order_release);
    g_LastStepTickMs.store(GetTickCount64(), std::memory_order_release);
    g_InStepHook.store(true, std::memory_order_release);

    if (!Shared::JobStepLocked.load(std::memory_order_acquire))
    {
        ScopedExecuteFaultSkip executeFaultSkip;
        g_StepPhase.store("wait_StepHookMutex", std::memory_order_release);
        std::lock_guard<std::mutex> stepLock(g_StepHookMutex);
        const Shared::TeleportState tpState = Shared::CurrentTeleportState.load(std::memory_order_acquire);
        const uintptr_t currentDm = task_scheduler::GetDataModel();
        if (!Shared::JobStepLocked.load(std::memory_order_acquire) &&
            (tpState == Shared::TeleportState::Loading || tpState == Shared::TeleportState::Ready) && currentDm &&
            currentDm == Shared::LastDataModel && IsGameLoaded(currentDm) &&
            Job == Shared::LastWaitingHybridScriptsJob && CheckMemory(Job))
        {
            if (tpState == Shared::TeleportState::Loading &&
                !Shared::IsInitializedOnGame.load(std::memory_order_acquire))
            {
                g_StepPhase.store("InitializeGame", std::memory_order_release);
                InitializeGame();
            }
            else if (tpState == Shared::TeleportState::Ready &&
                     Shared::IsInitializedOnGame.load(std::memory_order_acquire))
            {
                static FramePerf::Section s_stepPerf("Scheduler step (script dispatch on the game thread)");
                const uint64_t stepPerfStart = FramePerf::Now();
                ExecuteGame();
                s_stepPerf.Add(stepPerfStart);
            }
        }
        Health::Heartbeat("Scheduler");
    }

    g_StepPhase.store("OriginalStepFunction", std::memory_order_release);
    g_InStepHook.store(false, std::memory_order_release);
    const uintptr_t res = origStep(Job, Stats);
    g_LastStepTickMs.store(GetTickCount64(), std::memory_order_release);
    g_StepPhase.store("between_steps", std::memory_order_release);
    return res;
}

void task_scheduler::TeleportHandler()
{
    StartHangWatchdogOnce();
    constexpr size_t kJobVtableSlots = 9;
    uint64_t lastHeartbeatMs = 0;
    const auto beat = [&lastHeartbeatMs]()
    {
        const uint64_t now = GetTickCount64();
        if (now - lastHeartbeatMs >= 1000 || now < lastHeartbeatMs)
        {
            lastHeartbeatMs = now;
            Health::Heartbeat("Scheduler");
        }
    };

    while (true)
    {
        LOGF("TaskScheduler", "Waiting for a loaded DataModel");
        Health::SetPhase("waiting DataModel");
        Shared::CurrentTeleportState.store(Shared::TeleportState::Waiting, std::memory_order_release);
        Shared::JobStepLocked.store(true, std::memory_order_release);
        Shared::IsInitializedOnGame.store(false, std::memory_order_release);

        uintptr_t DataModel = task_scheduler::GetDataModel();
        while (!IsGameLoaded(DataModel))
        {
            beat();
            Sleep(100);
            DataModel = task_scheduler::GetDataModel();
        }

        Shared::LastDataModel = DataModel;
        Shared::CurrentTeleportState.store(Shared::TeleportState::Loading, std::memory_order_release);

        uintptr_t GameWHSJ = 0;
        Health::SetPhase("waiting hybrid job");
        LOGF("TaskScheduler", "Loaded DataModel=%p; waiting for hybrid script job",
             reinterpret_cast<void*>(Shared::LastDataModel));
        while (!(GameWHSJ = task_scheduler::GetJobByTypeName("WaitingHybridScriptsJob", Shared::LastDataModel)) ||
               !task_scheduler::GetScriptContext(Shared::LastDataModel))
        {
            beat();
            if (task_scheduler::GetDataModel() != Shared::LastDataModel || !IsGameLoaded(Shared::LastDataModel))
                break;
            Sleep(50);
        }

        if (!GameWHSJ)
        {
            Reset("hybrid job missing");
            FinishResetToWaiting();
            continue;
        }

        Shared::LastWaitingHybridScriptsJob = GameWHSJ;
        LOGF("TaskScheduler", "Hybrid script job=%p", reinterpret_cast<void*>(GameWHSJ));

        if (!CheckMemory(Shared::LastWaitingHybridScriptsJob))
        {
            Reset("hybrid job unreadable");
            FinishResetToWaiting();
            continue;
        }
        const auto jobVFtable = *reinterpret_cast<uintptr_t**>(Shared::LastWaitingHybridScriptsJob);
        if (!jobVFtable)
        {
            Reset("hybrid job vtable null");
            FinishResetToWaiting();
            continue;
        }
        if (jobVFtable != Shared::HybridJobVtable &&
            (Shared::HybridJobVtable == nullptr || Shared::OriginalHybridJobVtable != jobVFtable))
        {
            auto* newVFtable = new uintptr_t[kJobVtableSlots]{};
            bool copiedAll = true;
            for (size_t i = 0; i < kJobVtableSlots; ++i)
            {
                if (!CheckMemory(reinterpret_cast<uintptr_t>(jobVFtable + i)))
                {
                    copiedAll = false;
                    break;
                }
                newVFtable[i] = jobVFtable[i];
            }
            if (!copiedAll || newVFtable[8] == 0 || newVFtable[8] == reinterpret_cast<uintptr_t>(&stepHook))
            {
                delete[] newVFtable;
                Reset("hybrid job vtable unreadable");
                FinishResetToWaiting();
                continue;
            }

            Shared::OriginalHybridJobVtable = jobVFtable;
            std::atomic_ref<Shared::JobStep_t>(Shared::OriginalStepFunction)
                .store(reinterpret_cast<Shared::JobStep_t>(newVFtable[8]), std::memory_order_release);
            newVFtable[8] = reinterpret_cast<uintptr_t>(&stepHook);

            Shared::HybridJobVtable = newVFtable;
        }

        if (task_scheduler::GetDataModel() != Shared::LastDataModel ||
            !CheckMemory(Shared::LastWaitingHybridScriptsJob))
        {
            Reset("hybrid job invalidated before hook");
            Shared::LastWaitingHybridScriptsJob = 0;
            FinishResetToWaiting();
            continue;
        }

        if (!InstallJobVtableSafely())
        {
            Reset("hybrid job vtable swap failed");
            Shared::LastWaitingHybridScriptsJob = 0;
            FinishResetToWaiting();
            continue;
        }

        g_LoadingStartTickMs.store(GetTickCount64(), std::memory_order_release);
        Shared::JobStepLocked.store(false, std::memory_order_release);
        Health::SetPhase("job hooked");
        LOGF("TaskScheduler", "Installed job step callback; original=%p", Shared::OriginalStepFunction);

        while (true)
        {
            beat();
            uintptr_t currentDatamodel = task_scheduler::GetDataModel();

            if (currentDatamodel != Shared::LastDataModel || !IsGameLoaded(currentDatamodel) ||
                !CheckMemory(Shared::LastWaitingHybridScriptsJob) ||
                (Shared::ScriptContext && !CheckMemory(Shared::ScriptContext)))
            {
                LOGF("TaskScheduler", "DataModel changed/left (old=%p new=%p); resetting",
                     reinterpret_cast<void*>(Shared::LastDataModel), reinterpret_cast<void*>(currentDatamodel));
                char reason[160]{};
                snprintf(reason, sizeof(reason), "DataModel changed or unloaded (old=%p new=%p)",
                         reinterpret_cast<void*>(Shared::LastDataModel), reinterpret_cast<void*>(currentDatamodel));
                Reset(reason);
                Shared::LastWaitingHybridScriptsJob = 0;
                FinishResetToWaiting();
                break;
            }

            Sleep(5);
        }
    }
}

namespace
{
class CompileWorkerPool
{
  public:
    void Enqueue(std::function<void()> work)
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (!m_started)
            {
                m_started = true;
                const unsigned hw = std::thread::hardware_concurrency();
                const unsigned workers = (hw >= 8) ? 4u : ((hw >= 4) ? 3u : 2u);
                for (unsigned i = 0; i < workers; ++i)
                    m_workers.emplace_back([this]() { WorkerLoop(); });
            }
            m_queue.push_back(std::move(work));
        }
        m_cv.notify_one();
    }

  private:
    void WorkerLoop()
    {
        for (;;)
        {
            std::function<void()> work;
            {
                std::unique_lock<std::mutex> lock(m_mutex);
                m_cv.wait(lock, [this]() { return !m_queue.empty(); });
                work = std::move(m_queue.front());
                m_queue.pop_front();
            }
            try
            {
                work();
            }
            catch (...)
            {
            }
        }
    }

    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::deque<std::function<void()>> m_queue;
    std::vector<std::thread> m_workers;
    bool m_started = false;
};

CompileWorkerPool& CompilePool()
{
    // Heap singleton intentionally never destroyed: static destruction would
    // destroy joinable worker threads and call std::terminate during DLL/process
    // teardown. The OS reclaims the pool and its threads on exit.
    static CompileWorkerPool* pool = new CompileWorkerPool();
    return *pool;
}
} // namespace

void task_scheduler::RequestExecution(std::string Script)
{
    if (Script.empty())
        return;

    Shared::AnyUserScriptRequested.store(true, std::memory_order_release);
    g_LastUserScriptActivityMs.store(GetTickCount64(), std::memory_order_release);
    // Compile off the game thread so large scripts never stall a render/step frame.
    const uint64_t gen = Shared::StateGeneration.load(std::memory_order_acquire);
    auto payload = std::make_shared<std::pair<std::string, uint64_t>>(std::move(Script), gen);
    CompilePool().Enqueue(
        [payload]()
        {
            Execution::CompileInfo info;
            std::string bytecode = Execution::CompileScriptTracked(std::move(payload->first), 1, info);
            std::lock_guard<std::mutex> lock(Shared::ExecutionRequestsMutex);
            if (payload->second != Shared::StateGeneration.load(std::memory_order_acquire))
                return;
            Shared::CompiledExecutionRequests.push_back(
                Shared::CompiledExecutionRequest{std::move(bytecode), {}, info});
        });
}

void task_scheduler::RequestExecutionSync(std::string Script)
{
    if (Script.empty())
        return;

    // Synchronous variant for environment init scripts: enqueue order must
    // match call order and precede any user payload, otherwise a payload
    // whose compile finishes first overtakes still-compiling init scripts
    // and runs against a half-initialized environment.
    Execution::CompileInfo info;
    std::string bytecode = Execution::CompileScriptTracked(std::move(Script), 1, info);
    std::lock_guard<std::mutex> lock(Shared::ExecutionRequestsMutex);
    Shared::CompiledExecutionRequests.push_back(Shared::CompiledExecutionRequest{std::move(bytecode), {}, info});
}

void task_scheduler::RequestExecutionTracked(std::string Script, Execution::ResultCallback Callback)
{
    if (Script.empty())
    {
        Execution::Result Result;
        Result.code = Execution::ResultCode::CompileFailed;
        Result.error = "Script is empty";
        InvokeExecutionCallback(Callback, Result);
        return;
    }

    Shared::AnyUserScriptRequested.store(true, std::memory_order_release);
    g_LastUserScriptActivityMs.store(GetTickCount64(), std::memory_order_release);
    const uint64_t gen = Shared::StateGeneration.load(std::memory_order_acquire);
    struct TrackedCompileJob
    {
        std::string script;
        uint64_t gen;
        Execution::ResultCallback callback;
    };
    auto job = std::make_shared<TrackedCompileJob>(TrackedCompileJob{std::move(Script), gen, std::move(Callback)});
    CompilePool().Enqueue(
        [job]() mutable
        {
            std::string& src = job->script;
            const uint64_t gen = job->gen;
            Execution::ResultCallback& callback = job->callback;
            // A compiler allocation failure must not terminate the process:
            // every dispatcher target owns its own result callback.
            try
            {
                Execution::CompileInfo info;
                std::string bytecode = Execution::CompileScriptTracked(std::move(src), 1, info);
                if (bytecode.empty() || static_cast<unsigned char>(bytecode[0]) == 0)
                {
                    Execution::Result Result;
                    Result.code = Execution::ResultCode::CompileFailed;
                    Result.error = bytecode.size() > 1
                                       ? bytecode.substr(1)
                                       : (bytecode.empty() ? "compiler returned empty bytecode" : "compilation failed");
                    InvokeExecutionCallback(callback, Result);
                    return;
                }

                {
                    std::lock_guard<std::mutex> lock(Shared::ExecutionRequestsMutex);
                    if (gen == Shared::StateGeneration.load(std::memory_order_acquire))
                    {
                        Shared::CompiledExecutionRequests.push_back(
                            Shared::CompiledExecutionRequest{std::move(bytecode), std::move(callback), info});
                        return;
                    }
                }

                Execution::Result Result;
                Result.code = Execution::ResultCode::Cancelled;
                Result.error = "Execution cancelled because the game state reset";
                InvokeExecutionCallback(callback, Result);
            }
            catch (const std::exception& error)
            {
                Execution::Result Result;
                Result.code = Execution::ResultCode::CompileFailed;
                Result.error = std::string("compiler exception: ") + error.what();
                InvokeExecutionCallback(callback, Result);
            }
            catch (...)
            {
                Execution::Result Result;
                Result.code = Execution::ResultCode::CompileFailed;
                Result.error = "compiler raised an unknown exception";
                InvokeExecutionCallback(callback, Result);
            }
        });
}

uintptr_t task_scheduler::GetJobByTypeName(const std::string& TypeName, uintptr_t DataModel)
{
    __try
    {
        uintptr_t task_scheduler = *reinterpret_cast<uintptr_t*>(Offsets::Scheduler::TaskScheduler);

        if (!task_scheduler)
            return 0;

        uintptr_t JobsStart = *reinterpret_cast<uintptr_t*>(task_scheduler + Offsets::Scheduler::JobStart);

        uintptr_t JobsEnd = *reinterpret_cast<uintptr_t*>(task_scheduler + Offsets::Scheduler::JobEnd);

        if (!JobsStart || !JobsEnd || JobsStart >= JobsEnd || (JobsEnd - JobsStart) % 0x10 != 0 ||
            (JobsEnd - JobsStart) / 0x10 > 65536)
            return 0;

        const size_t nameLen = TypeName.size();
        if (nameLen == 0 || nameLen >= 0x100)
            return 0;

        for (uintptr_t Current = JobsStart; Current < JobsEnd; Current += 0x10)
        {
            uintptr_t Job = *reinterpret_cast<uintptr_t*>(Current);

            if (!Job)
                continue;

            const uintptr_t nameAddress = Job + Offsets::Scheduler::JobTypeName;
            if (!CheckMemory(nameAddress + 0x18))
                continue;
            const size_t size = *reinterpret_cast<const size_t*>(nameAddress + 0x10);
            const size_t capacity = *reinterpret_cast<const size_t*>(nameAddress + 0x18);
            if (size != nameLen || capacity < size)
                continue;
            const char* candidate = capacity < 16 ? reinterpret_cast<const char*>(nameAddress)
                                                  : *reinterpret_cast<const char* const*>(nameAddress);
            if (candidate && CheckMemory(reinterpret_cast<uintptr_t>(candidate)) &&
                CheckMemory(reinterpret_cast<uintptr_t>(candidate) + nameLen))
            {
                if (memcmp(candidate, TypeName.c_str(), nameLen) != 0)
                    continue;
                if (DataModel)
                {
                    const uintptr_t Context =
                        *reinterpret_cast<uintptr_t*>(Job + ClientOffsets::jobs_offsets::scriptContext);
                    if (!Context || !CheckMemory(Context + ClientOffsets::ScriptContext::DataModel))
                        continue;
                    const uintptr_t Owner =
                        *reinterpret_cast<uintptr_t*>(Context + ClientOffsets::ScriptContext::DataModel);
                    if (Owner != DataModel && Owner + ClientOffsets::DataModel::InstanceSubobject != DataModel)
                        continue;
                }
                return Job;
            }
        }

        return 0;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return 0;
    }
}
