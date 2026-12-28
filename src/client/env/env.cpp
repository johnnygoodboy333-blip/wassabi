#include "client/env/env.hpp"

#include "client/env/hooks/hooks.hpp"
#include "client/env/libs/drawing/helpers/immediate.hpp"
#include "core/diagnostics/log.hpp"
#include "core/embed/embedded_scripts.hpp"
#include "core/features/feature_gates.hpp"
#include "core/globals.hpp"
#include "core/remotespy/remotespy.hpp"
#include "core/roblox/offsets/update.hpp"
#include "handler/tp_handler.hpp"
#include "utils/utils.hpp"

#include <cstring>
#include <string>
#include <unordered_map>

// Global EnvironmentAPI instance
EnvironmentAPI _g_Environment;
EnvironmentAPI* Environment = &_g_Environment;
void EnvironmentAPI::TrackClosure(Closure* c)
{
    if (!c)
        return;
    {
        std::unique_lock<std::shared_mutex> lk(Shared::ExecutorClosuresMutex);
        Shared::ExecutorClosures.insert(c);
    }
    if (c->isC && c->c.f)
    {
        std::unique_lock<std::shared_mutex> lk(c_functions_mutex);
        c_functions.insert(c->c.f);
    }
}

bool EnvironmentAPI::IsTrackedCFunction(lua_CFunction f)
{
    if (!f)
        return false;
    std::shared_lock<std::shared_mutex> lk(c_functions_mutex);
    return c_functions.contains(f);
}
static void PushNativeFunction(lua_State* L, lua_CFunction func, const char* debugname)
{
    lua_pushcclosure(L, func, debugname, 0);

    // Native exports use thread globals through the API, not their own
    // environment. Keep that metadata separate from both script sandboxes
    // and the mutable client globals.
    lua_newtable(L);
    lua_setfenv(L, -2);
}
void EnvironmentAPI::make_global(lua_State* L, const char* name, lua_CFunction func, int id)
{
    PushNativeFunction(L, func, name);
    TrackClosure(clvalue(index2addr(L, -1)));
    lua_setglobal(L, name);
}
void EnvironmentAPI::make_table_function(lua_State* L, const char* name, lua_CFunction func, int id)
{
    PushNativeFunction(L, func, name);
    TrackClosure(clvalue(index2addr(L, -1)));
    lua_setfield(L, -2, name);
}
// Signal and other environment libraries used to be assigned through
// getgenv(), which now returns the calling script's sandbox. Write them into
// the executor's shared globals so every script sees the same library.

// Scoped ScriptContext require bypass: enabled only while one of our own
// scripts is inside require(), so the client-wide byte reads clear to
// integrity scanners between calls.
static int SetRequireBypass(lua_State* L)
{
    const bool Enable = lua_toboolean(L, 1) != 0;
    const uintptr_t ScriptContext = task_scheduler::GetScriptContext(Shared::LastDataModel);
    if (ScriptContext)
        *reinterpret_cast<BOOLEAN*>(ScriptContext + Offsets::ExtraSpace::RequireBypass) = Enable ? TRUE : FALSE;
    return 0;
}
static int SetSharedGlobal(lua_State* L)
{
    const char* Name = luaL_checkstring(L, 1);
    lua_State* Owner = Shared::ExploitThread;
    if (!Owner || !Owner->gt || Owner->global != L->global)
        return 0;
    lua_pushvalue(Owner, LUA_GLOBALSINDEX);
    lua_xmove(Owner, L, 1);
    lua_pushvalue(L, 2);
    lua_setfield(L, -2, Name);
    lua_pop(L, 1);
    return 0;
}
// LogService output is shown in the editor Console panel (MCP get_console),
// not in the module Console tab, which must only carry module logs.
void EnvironmentAPI::make_aliases(lua_State* L, lua_CFunction func, int id, std::initializer_list<const char*> aliases)
{
    for (const char* alias : aliases)
    {
        PushNativeFunction(L, func, alias);
        TrackClosure(clvalue(index2addr(L, -1)));
        lua_setglobal(L, alias);
    }
}
void EnvironmentAPI::ResetState()
{
    {
        std::unique_lock<std::shared_mutex> lk(Shared::ExecutorClosuresMutex);
        Shared::ExecutorClosures.clear();
    }
    function_array.clear();
    {
        std::unique_lock<std::shared_mutex> lk(c_functions_mutex);
        c_functions.clear();
    }
    {
        std::lock_guard<std::mutex> lock(Shared::YieldQueueMutex);
        std::queue<std::function<void()>> empty;
        Shared::YieldQueue.swap(empty);
    }
    {
        std::lock_guard<std::mutex> lock(Shared::ExecutionRequestsMutex);
        Shared::ExecutionRequests.clear();
    }
    DrawingImmediate::ClearAll();
}

#include "client/env/libs/actor/actor.hpp"
#include "client/env/libs/bit/bit.hpp"
#include "client/env/libs/cache/cache.hpp"
#include "client/env/libs/closures/closures.hpp"
#include "client/env/libs/crypt/crypt.hpp"
#include "client/env/libs/debug/debug.hpp"
#include "client/env/libs/drawing/drawing.hpp"
#include "client/env/libs/drawing/helpers/immediate.hpp"
#include "client/env/libs/emu/emu.hpp"
#include "client/env/libs/file_dialog/file_dialog.hpp"
#include "client/env/libs/filesystem/filesystem.hpp"
#include "client/env/libs/http/http.hpp"
#include "client/env/libs/input/input.hpp"
#include "client/env/libs/instance/instance.hpp"
#include "client/env/libs/lua_state_proxy/lua_state_proxy.hpp"
#include "client/env/libs/luaui/luaui.hpp"
#include "client/env/libs/metatable/metatable.hpp"
#include "client/env/libs/misc/misc.hpp"
#include "client/env/libs/net/net.hpp"
#include "client/env/libs/oth/oth.hpp"
#include "client/env/libs/raknet/raknet.hpp"
#include "client/env/libs/rconsole/rconsole.hpp"
#include "client/env/libs/reflection/reflection.hpp"
#include "client/env/libs/regex/regex.hpp"
#include "client/env/libs/script/script.hpp"
#include "client/env/libs/signals/signals.hpp"
#include "client/env/libs/websocket/websocket.hpp"

#define LuaState L
namespace module::core::environment
{
namespace Bit = ::Bit;
namespace Cache = ::Cache;
namespace Closures = ::Closures;
namespace Crypt = ::Crypt;
namespace Debug = ::Debug;
namespace Drawing = ::Drawing;
namespace DrawingImmediate = ::DrawingImmediate;
namespace FileDialog = ::FileDialog;
namespace Filesystem = ::Filesystem;
namespace Emu = ::Emu;
namespace Input = ::Input;
namespace Instance = ::Instance;
namespace LuaStateProxy = ::LuaStateProxy;
namespace Metatable = ::Metatable;
namespace Miscellaneous = ::Miscellaneous;
namespace Net = ::Net;
namespace Oth = ::Oth;
namespace Raknet = ::Raknet;
namespace RConsole = ::RConsole;
namespace Reflection = ::Reflection;
namespace Regex = ::Regex;
namespace Script = ::Script;
namespace Signals = ::Signals;
namespace Websocket = ::Websocket;
namespace Luaui = ::Luaui;
namespace Actor = ::Actor;
} // namespace module::core::environment
LUAU_FASTFLAG(LuauCIProto)
LUAU_FASTFLAG(LuauExperimentalIfLocalSyntax)
LUAU_FASTFLAG(LuauExperimentalWhileLocalSyntax)
void ApplyLuauFlags()
{
    // The dump marks its FFlags read-only, so writing is only legal when the
    // vendored Luau was built with writable flags.
#if defined(LUAU_FFLAG_WRITABLE)
    FFlag::LuauCIProto.value = true;
#endif
    // Current Luau syntax: if/while bindings with local/const.
    FFlag::LuauExperimentalIfLocalSyntax.value = true;
    FFlag::LuauExperimentalWhileLocalSyntax.value = true;
}
// Client Luau FFlag mirror
LUAU_FASTFLAG(LuauBufferCage)
LUAU_FASTFLAG(LuauBufferSweep)
LUAU_FASTFLAG(LuauCageSplitData)
LUAU_FASTFLAG(LuauCoroutineFinally)
LUAU_FASTFLAG(LuauGcTraceUdata)
LUAU_FASTFLAG(LuauIsYieldableSimplify)
LUAU_FASTFLAG(LuauLoadExplicitGcDisable)
LUAU_FASTFLAG(LuauPcallErrorContinuationReentry)
LUAU_FASTFLAG(LuauPromoteProto)
LUAU_FASTFLAG(LuauRuntimeFeedback)
LUAU_FASTFLAG(LuauSaltedInterningTable)
LUAU_FASTFLAG(LuauSandboxFreezesVectorMetatable)
LUAU_FASTFLAG(LuauSkipDebugLocked)
LUAU_FASTFLAG(DebugLuauBufferVectorLibrary)
LUAU_FASTFLAG(DebugLuauUserDefinedClassesRuntime)
LUAU_FASTFLAG(FixMathNoisePrecision)
LUAU_DYNAMIC_FASTFLAG(LuauGcHeapShrinkFix)
LUAU_DYNAMIC_FASTFLAG(LuauOptimizeStringGsub)
LUAU_DYNAMIC_FASTFLAG(LuauOptimizeStringSplit)
LUAU_FASTINT(LuauInlineHitsThreshold)
namespace
{
enum class ClientFlagKind
{
    Unknown,
    Boolean,
    Integer,
};
// Small POD-only readers: MSVC forbids __try in functions that need object	// unwinding, so nothing here may hold a
// std::string or other RAII type.
bool SafeReadFlag(uintptr_t Address, void* Out, size_t Size)
{
    if (!Address || !Out || !Size)
        return false;
    MEMORY_BASIC_INFORMATION Info{};
    if (VirtualQuery(reinterpret_cast<void*>(Address), &Info, sizeof(Info)) == 0)
        return false;
    if (Info.State != MEM_COMMIT || (Info.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
        return false;
    __try
    {
        memcpy(Out, reinterpret_cast<void*>(Address), Size);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

// Hot-path variant for walking the FFlag registry: VirtualQuery is a kernel
// transition and doing it several times per node across ~37k nodes stalled
// the game thread for ~17 seconds. SEH handles the rare bad pointer instead.
bool FastReadFlag(uintptr_t Address, void* Out, size_t Size)
{
    if (!Address || !Out || !Size)
        return false;
    __try
    {
        memcpy(Out, reinterpret_cast<void*>(Address), Size);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}
// The registry stores each flag name as an MSVC std::string at NodeKey.
bool ReadFlagKey(uintptr_t Node, char* Out, size_t OutSize)
{
    if (!Out || OutSize < 2)
        return false;
    const uintptr_t Key = Node + ClientOffsets::Flags::Reg::NodeKey;
    size_t Size = 0;
    size_t Capacity = 0;
    if (!FastReadFlag(Key + 16, &Size, sizeof(Size)) || !FastReadFlag(Key + 24, &Capacity, sizeof(Capacity)))
        return false;
    if (Size == 0 || Size >= OutSize || Size > 0x10000 || Capacity > 0x10000 || Size > Capacity)
        return false;
    uintptr_t Data = Key;
    if (Capacity >= 16 && (!FastReadFlag(Key, &Data, sizeof(Data)) || !Data))
        return false;
    if (!FastReadFlag(Data, Out, Size))
        return false;
    Out[Size] = '\0';
    return true;
}
struct ClientFlagLocation
{
    uintptr_t Storage;
    ClientFlagKind Kind;
};

// The client FFlag registry holds tens of thousands of nodes. Walking it from
// scratch for every lookup froze the game for ~30 seconds during environment
// startup (18 flags x ~37k nodes, each read validated through VirtualQuery).
// Walk it once and cache name -> value storage instead.
const std::unordered_map<std::string, ClientFlagLocation>& ClientFlagMap()
{
    static const auto* map = []()
    {
        auto* result = new std::unordered_map<std::string, ClientFlagLocation>();
        result->reserve(40000);

        uintptr_t IndirectRegistry = 0;
        FastReadFlag(ClientOffsets::Flags::Registry, &IndirectRegistry, sizeof(IndirectRegistry));
        const uintptr_t Registries[2] = {ClientOffsets::Flags::Registry, IndirectRegistry};
        for (uintptr_t Registry : Registries)
        {
            uintptr_t Head = 0;
            if (!Registry || !FastReadFlag(Registry + ClientOffsets::Flags::Reg::ListHead, &Head, sizeof(Head)) ||
                !Head)
                continue;
            uintptr_t Node = 0;
            if (!FastReadFlag(Head + ClientOffsets::Flags::Reg::NodeNext, &Node, sizeof(Node)))
                continue;
            for (size_t Step = 0; Node && Node != Head && Step < ClientOffsets::Flags::Reg::MaxFlags; ++Step)
            {
                char Key[128]{};
                if (ReadFlagKey(Node, Key, sizeof(Key)))
                {
                    uintptr_t Entry = 0;
                    uintptr_t Storage = 0;
                    uintptr_t Vtable = 0;
                    if (FastReadFlag(Node + ClientOffsets::Flags::Reg::NodeEntry, &Entry, sizeof(Entry)) && Entry &&
                        FastReadFlag(Entry, &Vtable, sizeof(Vtable)) &&
                        FastReadFlag(Entry + ClientOffsets::Flags::Reg::EntryStorage, &Storage, sizeof(Storage)) &&
                        Storage)
                    {
                        ClientFlagKind Kind = ClientFlagKind::Unknown;
                        if (Vtable == ClientOffsets::Flags::ValueGetSetBoolVftable ||
                            Vtable == ClientOffsets::Flags::ValueGetSetDynamicBoolVftable)
                            Kind = ClientFlagKind::Boolean;
                        else if (Vtable == ClientOffsets::Flags::ValueGetSetIntVftable ||
                                 Vtable == ClientOffsets::Flags::ValueGetSetDynamicIntVftable)
                            Kind = ClientFlagKind::Integer;
                        if (result->find(Key) == result->end())
                            result->emplace(Key, ClientFlagLocation{Storage, Kind});
                    }
                }
                uintptr_t Next = 0;
                if (!FastReadFlag(Node + ClientOffsets::Flags::Reg::NodeNext, &Next, sizeof(Next)) || Next == Node)
                    break;
                Node = Next;
            }
        }
        return result;
    }();
    return *map;
}

// Resolves a client FFlag name to the address of its value storage.
uintptr_t FindClientFlagStorage(const char* Name, ClientFlagKind& Kind)
{
    Kind = ClientFlagKind::Unknown;
    if (!Name)
        return 0;
    const auto& map = ClientFlagMap();
    const auto it = map.find(Name);
    if (it == map.end())
        return 0;
    Kind = it->second.Kind;
    return it->second.Storage;
}
} // namespace
// Direct flag storage in the client image. The registry scan below cannot
// see every flag (some are optimised out of the FFlag registry), so the VM-
// critical ones are read from their storage bytes instead.
namespace LuauClientFlags
{
// 0.751.0.7511605 (version-52ce6b53b208434f) Luau fast-flag storage bytes.
// In this build each flag value sits at the start of its record with the name
// pointer at +0x8. The registry lookup above is preferred; these addresses are
// only a fallback when a flag is missing from the registry.
// SaltedInterningTable is enabled in the client; the module's string code must
// use the same salted string-table path or name lookups against client-created
// tables (globals such as task/game) fail nondeterministically.
// IsYieldableSimplify / LoadExplicitGcDisable are not exposed by the 0.751
// dumps; keep them at their compile defaults instead of reading stale 0.750
// addresses.
static uintptr_t SaltedInterningTable = REBASE(0x872A9C0);
static uintptr_t BufferCage = REBASE(0x8729B30);
static uintptr_t IsYieldableSimplify = 0;
static uintptr_t LoadExplicitGcDisable = 0;
static uintptr_t GcTraceUdata = REBASE(0x8729B90);
static uintptr_t RuntimeFeedback = REBASE(0x8729B70);
static uintptr_t GcHeapShrinkFix = REBASE(0x8729B50);
} // namespace LuauClientFlags

static bool ReadLuauClientFlag(uintptr_t Address)
{
    __try
    {
        return *reinterpret_cast<const std::uint8_t*>(Address) != 0;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

void SyncClientLuauFlags()
{
    static bool AlreadySynced = false;
    if (AlreadySynced)
        return;
    AlreadySynced = true;

    auto Resolve = [](const char* name, uintptr_t fallback) -> uintptr_t
    {
        ClientFlagKind kind = ClientFlagKind::Unknown;
        const uintptr_t storage = FindClientFlagStorage(name, kind);
        if (storage && kind == ClientFlagKind::Boolean)
            return storage;
        return fallback;
    };
    const uintptr_t fSalted = Resolve("LuauSaltedInterningTable", LuauClientFlags::SaltedInterningTable);
    const uintptr_t fBufferCage = Resolve("LuauBufferCage", LuauClientFlags::BufferCage);
    const uintptr_t fYieldable = Resolve("LuauIsYieldableSimplify", LuauClientFlags::IsYieldableSimplify);
    const uintptr_t fLoadGc = Resolve("LuauLoadExplicitGcDisable", LuauClientFlags::LoadExplicitGcDisable);
    const uintptr_t fGcTrace = Resolve("LuauGcTraceUdata5", LuauClientFlags::GcTraceUdata);
    const uintptr_t fFeedback = Resolve("LuauRuntimeFeedback2", LuauClientFlags::RuntimeFeedback);
    const uintptr_t fGcShrink = Resolve("LuauGcHeapShrinkFix", LuauClientFlags::GcHeapShrinkFix);
    FFlag::LuauSaltedInterningTable.value = ReadLuauClientFlag(fSalted);
    FFlag::LuauBufferCage.value = ReadLuauClientFlag(fBufferCage);
    FFlag::LuauIsYieldableSimplify.value = ReadLuauClientFlag(fYieldable);
    FFlag::LuauLoadExplicitGcDisable.value = ReadLuauClientFlag(fLoadGc);
    FFlag::LuauGcTraceUdata.value = ReadLuauClientFlag(fGcTrace);
    FFlag::LuauRuntimeFeedback.value = ReadLuauClientFlag(fFeedback);
    DFFlag::LuauGcHeapShrinkFix.value = ReadLuauClientFlag(fGcShrink);

    LOGF("Environment",
         "Luau VM flags: salted=%d buffcage=%d yieldable=%d gcdisable=%d gcudata=%d feedback=%d gcshrink=%d",
         FFlag::LuauSaltedInterningTable.value ? 1 : 0, FFlag::LuauBufferCage.value ? 1 : 0,
         FFlag::LuauIsYieldableSimplify.value ? 1 : 0, FFlag::LuauLoadExplicitGcDisable.value ? 1 : 0,
         FFlag::LuauGcTraceUdata.value ? 1 : 0, FFlag::LuauRuntimeFeedback.value ? 1 : 0,
         DFFlag::LuauGcHeapShrinkFix.value ? 1 : 0);

    struct BoolFlagBinding
    {
        const char* Name;
        Luau::FValue<bool>* Local;
    };
    struct IntFlagBinding
    {
        const char* Name;
        Luau::FValue<int>* Local;
    };
    static const BoolFlagBinding kBoolFlags[] = {
        {"LuauPcallErrorContinuationReentry", &FFlag::LuauPcallErrorContinuationReentry},
        {"LuauPromoteProto", &FFlag::LuauPromoteProto},
        {"LuauSandboxFreezesVectorMetatable", &FFlag::LuauSandboxFreezesVectorMetatable},
        {"LuauSkipDebugLocked", &FFlag::LuauSkipDebugLocked},
        {"DebugLuauBufferVectorLibrary", &FFlag::DebugLuauBufferVectorLibrary},
        {"DebugLuauUserDefinedClassesRuntime", &FFlag::DebugLuauUserDefinedClassesRuntime},
        {"FixMathNoisePrecision", &FFlag::FixMathNoisePrecision},
        {"LuauOptimizeStringGsub", &DFFlag::LuauOptimizeStringGsub},
        {"LuauOptimizeStringSplit", &DFFlag::LuauOptimizeStringSplit},

    };
    static const IntFlagBinding kIntFlags[] = {
        {"LuauInlineHitsThreshold", &FInt::LuauInlineHitsThreshold},

    };

    int Matched = 0;
    int Changed = 0;
    int Missing = 0;
    for (const BoolFlagBinding& Binding : kBoolFlags)
    {
        ClientFlagKind Kind = ClientFlagKind::Unknown;
        const uintptr_t Storage = FindClientFlagStorage(Binding.Name, Kind);
        unsigned char ClientValue = 0;
        if (Kind != ClientFlagKind::Boolean || !SafeReadFlag(Storage, &ClientValue, sizeof(ClientValue)))
        {
            ++Missing;
            continue;
        }
        ++Matched;
        const bool ClientBool = ClientValue != 0;
        if (Binding.Local->value != ClientBool)
        {
            ++Changed;
            Binding.Local->value = ClientBool;
        }
    }
    for (const IntFlagBinding& Binding : kIntFlags)
    {
        ClientFlagKind Kind = ClientFlagKind::Unknown;
        const uintptr_t Storage = FindClientFlagStorage(Binding.Name, Kind);
        int ClientValue = 0;
        if (Kind != ClientFlagKind::Integer || !SafeReadFlag(Storage, &ClientValue, sizeof(ClientValue)))
        {
            ++Missing;
            continue;
        }
        ++Matched;
        if (Binding.Local->value != ClientValue)
        {
            ++Changed;
            Binding.Local->value = ClientValue;
        }
    }
    LOGF("Environment", "Luau flags: %d matched, %d changed, %d unavailable", Matched, Changed, Missing);
}

struct InstanceFastPathInfo
{
    int Tag = -1;
    void* Index = nullptr;
    void* NewIndex = nullptr;
    void* Namecall = nullptr;
    bool Cleared = false;
    unsigned long FaultCode = 0;
};
// POD-only helper: MSVC forbids C++ unwinding in a function that uses __try.
static void ClearInstanceFastPathsImpl(lua_State* L, InstanceFastPathInfo* Info)
{
    lua_getglobal(L, "game");
    Info->Tag = lua_userdatatag(L, -1);
    lua_pop(L, 1);
    if (Info->Tag < 0 || Info->Tag >= UTAG_INTERNAL_LIMIT)
        return;
    __try
    {

        // Keep the VM's rooted metamethod values and native property paths.
        // Instance method calls need metatable dispatch for explicit hooks.
        auto& direct = L->global->udatadirect[Info->Tag];
        Info->Index = reinterpret_cast<void*>(direct.index);
        Info->NewIndex = reinterpret_cast<void*>(direct.newindex);
        Info->Namecall = reinterpret_cast<void*>(direct.namecall);
        direct.index = nullptr;
        direct.newindex = nullptr;
        direct.namecall = nullptr;
        Info->Cleared = true;
    }
    __except ((Info->FaultCode = GetExceptionCode()), EXCEPTION_EXECUTE_HANDLER)
    {
    }
}
static void ClearInstanceFastPaths(lua_State* L)
{
    InstanceFastPathInfo Info{};
    ClearInstanceFastPathsImpl(L, &Info);
    LOGF("Environment", "ClearInstanceFastPaths: game tag=%d (limit=%d)", Info.Tag, UTAG_INTERNAL_LIMIT);
    if (Info.FaultCode)
        LOGF("Environment", "ClearInstanceFastPaths: faulted 0x%08lX", Info.FaultCode);
    else if (Info.Cleared)
        LOGF("Environment", "ClearInstanceFastPaths: cleared tag %d index=%p newindex=%p namecall=%p", Info.Tag,
             Info.Index, Info.NewIndex, Info.Namecall);
}
// twice (writefile and write_file, mouse1click and mouse1_click). Scripts written against those names simply fail here,
// so each existing global is mirrored under its snake_case spelling.
static void RegisterSnakeCaseAliases(lua_State* L)
{
    static const char* kAliases[][2] = {
        {"append_file", "appendfile"},
        {"append_file_async", "appendfileasync"},
        {"can_signal_replicate", "cansignalreplicate"},
        {"check_caller", "checkcaller"},
        {"check_closure", "checkclosure"},
        {"check_parallel", "checkparallel"},
        {"clear_tp_queue", "clearteleportqueue"},
        {"console_clear", "rconsoleclear"},
        {"console_create", "rconsolecreate"},
        {"console_destroy", "rconsoledestroy"},
        {"console_err", "rconsoleerror"},
        {"console_hide", "rconsolehide"},
        {"console_info", "rconsoleinfo"},
        {"console_input", "rconsoleinput"},
        {"console_name", "rconsolename"},
        {"console_print", "rconsoleprint"},
        {"printconsole", "rconsoleprint"},
        {"clearconsole", "rconsoleclear"},
        {"getluaufflag", "getfflag"},
        {"setluaufflag", "setfflag"},
        {"console_show", "rconsoleshow"},
        {"console_warn", "rconsolewarn"},
        {"clone_ref", "cloneref"},
        {"clone_reference", "clonereference"},
        {"compare_function", "comparefunction"},
        {"compare_functions", "comparefunctions"},
        {"compare_instances", "compareinstances"},
        {"consoleerror", "rconsoleerror"},
        {"consolewarn", "rconsolewarn"},
        {"del_file", "delfile"},
        {"deletefile", "delfile"},
        {"delete_file", "delfile"},
        {"detour_function", "hookfunction"},
        {"del_folder", "delfolder"},
        {"do_file", "dofile"},
        {"dumpbytecode", "getfunctionbytecode"},
        {"filter_gc", "filtergc"},
        {"fire_click_detector", "fireclickdetector"},
        {"fire_proximity_prompt", "fireproximityprompt"},
        {"fire_signal", "firesignal"},
        {"fire_touch_interest", "firetouchinterest"},
        {"get_actor_states", "getactorstates"},
        {"get_actor_from_thread", "getactorfromthread"},
        {"get_actors", "getactors"},
        {"get_actor_threads", "getactorthreads"},
        {"get_all_threads", "getallthreads"},
        {"get_calling_script", "getcallingscript"},
        {"get_clipboard", "getclipboard"},
        {"get_connections", "getconnections"},
        {"get_custom_asset", "getcustomasset"},
        {"get_executor_name", "getexecutorname"},
        {"get_executor_version", "getexecutorversion"},
        {"get_fps_cap", "getfpscap"},
        {"getfastflag", "getfflag"},
        {"get_function_hash", "getfunctionhash"},
        {"get_gc", "getgc"},
        {"get_gc_objects", "getgc"},
        {"get_hui", "gethui"},
        {"gethiddengui", "gethui"},
        {"gethiddenui", "gethui"},
        {"gethiddenprops", "gethiddenproperties"},
        {"get_pid", "get_process_identifier"},
        {"getpid", "get_process_identifier"},
        {"getprocessidentifier", "get_process_identifier"},
        {"get_hwid", "gethwid"},
        {"get_user_identifier", "gethwid"},
        {"get_instances", "getinstances"},
        {"get_loaded_modules", "getloadedmodules"},
        {"get_modules", "getloadedmodules"},
        {"get_menv", "getmenv"},
        {"get_metafield", "getmetafield"},
        {"get_namecall_method", "getnamecallmethod"},
        {"get_nil_instances", "getnilinstances"},
        {"get_object_references", "getobjectreferences"},
        {"get_raw_metatable", "getrawmetatable"},
        {"get_reg", "getreg"},
        {"get_render_stepped_list", "getrendersteppedlist"},
        {"get_running_scripts", "getrunningscripts"},
        {"get_script_bytecode", "getscriptbytecode"},
        {"get_script_closure", "getscriptclosure"},
        {"get_script_from_thread", "getscriptfromthread"},
        {"get_script_function", "getscriptfunction"},
        {"get_script_globals", "getscriptglobals"},
        {"get_script_hash", "getscripthash"},
        {"get_script_thread", "getscriptthread"},
        {"get_scripts", "getscripts"},
        {"get_senv", "getsenv"},
        {"get_signal_arguments", "getsignalarguments"},
        {"get_signal_arguments_info", "getsignalargumentsinfo"},
        {"get_signal_whitelist", "getsignalwhitelist"},
        {"get_simulation_radius", "getsimulationradius"},
        {"get_syn_asset", "getcustomasset"},
        {"getsynasset", "getcustomasset"},
        {"getthreadcaps", "getthreadidentity"},
        {"get_tenv", "gettenv"},
        {"get_state_env", "gettenv"},
        {"getstateenv", "gettenv"},
        {"get_thread_context", "getthreadcontext"},
        {"has_metafield", "hasmetafield"},
        {"has_metatable", "hasmetatable"},
        {"hook_func", "hookfunc"},
        {"hook_function", "hookfunction"},
        {"hook_meta_method", "hookmetamethod"},
        {"hook_metamethod", "hookmetamethod"},
        {"hook_signal", "hooksignal"},
        {"identify_executor", "identifyexecutor"},
        {"is_c_closure", "iscclosure"},
        {"is_cclosure", "iscclosure"},
        {"is_executor_closure", "isexecutorclosure"},
        {"is_executor_function", "isexecutorfunction"},
        {"is_executor_thread", "isexecutorthread"},
        {"is_exploit_function", "isexecutorclosure"},
        {"is_func_hooked", "isfunctionhooked"},
        {"is_file", "isfile"},
        {"is_folder", "isfolder"},
        {"is_function_hooked", "isfunctionhooked"},
        {"is_game_active", "isgameactive"},
        {"is_hidden_stack", "ishiddenstack"},
        {"is_l_closure", "islclosure"},
        {"is_lclosure", "islclosure"},
        {"is_network_owner", "isnetworkowner"},
        {"is_new_c_closure", "isnewcclosure"},
        {"is_newc_closure", "isnewcclosure"},
        {"is_newcclosure", "isnewcclosure"},
        {"is_our_closure", "isourclosure"},
        {"is_parallel", "isparallel"},
        {"is_rbx_active", "isrbxactive"},
        {"is_readonly", "isreadonly"},
        {"is_untouched", "isuntouched"},
        {"is_valid_level", "isvalidlevel"},
        {"key_click", "keyclick"},
        {"key_press", "keypress"},
        {"key_release", "keyrelease"},
        {"list_files", "listfiles"},
        {"load_file", "loadfile"},
        {"load_file_async", "loadfileasync"},
        {"lz4_compress", "lz4compress"},
        {"lz4_decompress", "lz4decompress"},
        {"make_folder", "makefolder"},
        {"make_readonly", "makereadonly"},
        {"make_writeable", "makewriteable"},
        {"message_box", "messagebox"},
        {"messageboxasync", "messagebox"},
        {"mouse1_click", "mouse1click"},
        {"mouse1_press", "mouse1press"},
        {"mouse1_release", "mouse1release"},
        {"mouse2_click", "mouse2click"},
        {"mouse2_press", "mouse2press"},
        {"mouse2_release", "mouse2release"},
        {"mouse_move_abs", "mousemoveabs"},
        {"mouse_move_rel", "mousemoverel"},
        {"mouse_scroll", "mousescroll"},
        {"new_c_closure", "newcclosure"},
        {"new_cclosure", "newcclosure"},
        {"new_l_closure", "newlclosure"},
        {"new_lclosure", "newlclosure"},
        {"read_file", "readfile"},
        {"queue_on_tp", "queueonteleport"},
        {"read_file_async", "readfileasync"},
        {"replace_closure", "replaceclosure"},
        {"restore_closure", "restorefunction"},
        {"replicate_signal", "replicatesignal"},
        {"restore_signal", "restoresignal"},
        {"restore_func", "restorefunc"},
        {"restore_function", "restorefunction"},
        {"save_instance", "saveinstance"},
        {"save_place", "saveinstance"},
        {"set_clipboard", "setclipboard"},
        {"set_fps_cap", "setfpscap"},
        {"setfastflag", "setfflag"},
        {"setthreadcaps", "setthreadidentity"},
        {"set_hidden_stack", "sethiddenstack"},
        {"set_namecall_method", "setnamecallmethod"},
        {"set_raw_metatable", "setrawmetatable"},
        {"set_rbx_clipboard", "setrbxclipboard"},
        {"set_readonly", "setreadonly"},
        {"set_simulation_radius", "setsimulationradius"},
        {"set_thread_context", "setthreadcontext"},
        {"set_untouched", "setuntouched"},
        {"write_file", "writefile"},
        {"write_custom_asset", "writecustomasset"},
        {"write_syn_asset", "writecustomasset"},
        {"write_file_async", "writefileasync"},
    };
    for (const auto& alias : kAliases)
    {
        lua_getglobal(L, alias[1]);
        if (lua_isnil(L, -1))
        {
            lua_pop(L, 1);
            continue;
        }
        lua_setglobal(L, alias[0]);
    }
}
// The sandbox proxy created by luaL_sandboxthread only reaches the client's
// globals through its __index metatable. Copying the keys over makes the
// executor environment independent of that chain (and survives hashing
/// atom differences between our VM build and the client's).
int EnvironmentAPI::ImportClientGlobals(lua_State* L, LuaTable* Source)
{
    if (!L || !Source || L->gt == Source)
        return 0;
    luaC_threadbarrier(L);
    lua_checkstack(L, 4);

    // Push the real client global table: LUA_GLOBALSINDEX is the proxy now.
    sethvalue(L, L->top, Source);
    L->top++;
    int Imported = 0;
    int Skipped = 0;
    lua_pushnil(L);
    while (lua_next(L, -2) != 0)
    {

        // stack: source, key, value
        const char* KeyName = (lua_type(L, -2) == LUA_TSTRING) ? lua_tostring(L, -2) : nullptr;
        const bool Excluded =
            KeyName && (strcmp(KeyName, "_G") == 0 || strcmp(KeyName, "_ENV") == 0 || strcmp(KeyName, "script") == 0);
        const bool ValueIsSource =
            (lua_type(L, -1) == LUA_TTABLE) && (lua_topointer(L, -1) == reinterpret_cast<const void*>(Source));
        lua_pushvalue(L, -2);
        const int ExistingType = lua_rawget(L, LUA_GLOBALSINDEX);
        if (ExistingType == LUA_TNIL && !Excluded && !ValueIsSource)
        {
            lua_pop(L, 1);

            // drop nil result
            lua_pushvalue(L, -2);

            // key
            lua_insert(L, -2);

            // key, value
            lua_rawset(L, LUA_GLOBALSINDEX);
            Imported++;
        }
        else
        {
            lua_pop(L, 2);

            // drop result and value, keep key for lua_next
            Skipped++;
        }
    }
    lua_pop(L, 1);

    // drop source table
    LOGF("Environment", "Imported %d client global(s) into executor proxy (skipped %d)", Imported, Skipped);
    return Imported;
}
void EnvironmentAPI::initalizeEnvironment(lua_State* L)
{
    SyncClientLuauFlags();
    LOGF("Environment", "initalizeEnvironment stage=%d (fastpaths=%d hooks=%d)", Shared::InitStage,
         Shared::InitStage >= 5 ? 1 : 0, Shared::InitStage >= 6 ? 1 : 0);
    if (Shared::InitStage >= 5)
        ClearInstanceFastPaths(L);
    Closures::ResetLibraryState();
    Signals::ResetLibraryState();
    Reflection::ResetLibraryState();
    LuaStateProxy::ResetLibraryState();
    Oth::ResetLibrary();
    Websocket::teardown();
    if (Shared::RobloxPcallRef > LUA_REFNIL && L && Shared::RobloxPcallGlobal == L->global)
        lua_unref(L, Shared::RobloxPcallRef);
    Shared::RobloxPcallRef = LUA_NOREF;
    Shared::RobloxPcallGlobal = nullptr;
    lua_getglobal(L, "pcall");
    if (lua_isfunction(L, -1))
    {
        Shared::RobloxPcallRef = lua_ref(L, -1);
        Shared::RobloxPcallGlobal = L->global;
    }
    lua_pop(L, 1);
    ResetState();
    module::core::environment::c_http::register_lib(LuaState);
    module::core::environment::Crypt::register_lib(LuaState);
    module::core::environment::Input::register_lib(LuaState);
    module::core::environment::Debug::register_lib(LuaState);
    module::core::environment::Cache::register_lib(LuaState);
    module::core::environment::Signals::register_lib(LuaState);
    module::core::environment::Script::register_lib(LuaState);
    module::core::environment::Drawing::register_lib(LuaState);
    module::core::environment::Closures::register_lib(LuaState);
    module::core::environment::Instance::register_lib(LuaState);
    module::core::environment::Metatable::register_lib(LuaState);
    module::core::environment::Filesystem::register_lib(LuaState);
    module::core::environment::Miscellaneous::register_lib(LuaState);
    LOGF("Environment", "initalizeEnvironment: Miscellaneous done");
    module::core::environment::Regex::register_lib(LuaState);
    module::core::environment::FileDialog::register_lib(LuaState);
    module::core::environment::Bit::register_lib(LuaState);
    module::core::environment::Emu::register_lib(LuaState);
    module::core::environment::Reflection::register_lib(LuaState);
    if (FeatureGates::OthEnabled())
        module::core::environment::Oth::register_lib(LuaState);
    module::core::environment::Raknet::register_lib(LuaState);
    module::core::environment::Net::register_lib(LuaState);
    module::core::environment::DrawingImmediate::register_lib(LuaState);
    module::core::environment::LuaStateProxy::register_lib(LuaState);
    module::core::environment::Actor::register_lib(LuaState);
    module::core::environment::RConsole::register_lib(LuaState);
    module::core::environment::Websocket::register_lib(LuaState);
    module::core::environment::Luaui::register_lib(LuaState);
    if (Shared::InitStage >= 6)
        initialize_hooks(LuaState);
    else
        LOGF("Environment", "initialize_hooks skipped (stage %d)", Shared::InitStage);
    RemoteSpy::RegisterLua(LuaState);
    LOGF("Environment", "initalizeEnvironment: hooks done");

    // debug.info must recognize ProtoProxy inactive protos; patch native db_info.
    Closures::ensure_debug_info_hook(LuaState);
    // getfenv/setfenv must resolve loadstring chunks from the first call, not
    // only after hookfunction/newcclosure happens to install them.
    Closures::ensure_fenv_globals(LuaState);
    // _G is its own shared table, not the executor environment itself.
    lua_newtable(L);
    lua_setglobal(L, ("_G"));
    lua_newtable(L);
    lua_setglobal(L, ("shared"));
    lua_pushcclosure(L, SetSharedGlobal, ("__orion_set_shared"), 0);
    lua_setglobal(L, ("__orion_set_shared"));
    lua_pushcclosure(L, SetRequireBypass, ("__orion_require_bypass"), 0);
    lua_setglobal(L, ("__orion_require_bypass"));
    // Signal library (Lua bootstrap)
    // Embedded Lua source: EmbeddedScripts::Id::EnvSignal
    // Embedded Lua source: EmbeddedScripts::Id::EnvWebsocket

    // Embedded Lua source: EmbeddedScripts::Id::EnvJson

    // Embedded Lua source: EmbeddedScripts::Id::EnvActorEvents

    // Embedded Lua source: EmbeddedScripts::Id::EnvTimeFilter

    // Game (LogService) output is read by the editor Console panel through
    // MCP get_console; it is not mirrored into the module Console tab.

    // Injected last so it runs after the libraries above exist: prints a
    // one-line banner whenever the module (re)initialises on a place, so the
    // console shows the executor is alive without needing to run a script.
    // Embedded Lua source: EmbeddedScripts::Id::EnvBanner

    // Input through Roblox's own VirtualInputManager. Raw SendInput can only
    // reach a foreground window, and Windows refuses to let a background
    // process steal focus (SetForegroundWindow returns FALSE), so every click
    // and key press landed in whatever app the user had in front. VirtualInput-
    // Manager feeds the client's input pipeline directly: IsMouseButtonPressed
    // turns true, InputBegan fires and GetMouseLocation reports the exact
    // position, all while the client sits behind another window.
    // Embedded Lua source: EmbeddedScripts::Id::EnvInput

    // getloadedmodules' GCO pass only sees modules with an executor closure.
    // Add the engine-loaded PlayerModule at call time. Do NOT keep a table of
    // every ModuleScript in _G: that roots thousands of instances from the old
    // DataModel across a teleport and turns the next teardown into a UAF crash.
    // Embedded Lua source: EmbeddedScripts::Id::EnvLoadedModules
    RegisterSnakeCaseAliases(L);
    LOGF("Environment", "initalizeEnvironment: aliases done");
    task_scheduler::RequestExecutionSync(EmbeddedScripts::Get(EmbeddedScripts::Id::EnvInput));
    task_scheduler::RequestExecutionSync(EmbeddedScripts::Get(EmbeddedScripts::Id::EnvLoadedModules));
    task_scheduler::RequestExecutionSync(EmbeddedScripts::Get(EmbeddedScripts::Id::EnvSignal));
    task_scheduler::RequestExecutionSync(EmbeddedScripts::Get(EmbeddedScripts::Id::EnvWebsocket));
    task_scheduler::RequestExecutionSync(EmbeddedScripts::Get(EmbeddedScripts::Id::EnvTimeFilter));
    task_scheduler::RequestExecutionSync(EmbeddedScripts::Get(EmbeddedScripts::Id::EnvJson));
    task_scheduler::RequestExecutionSync(EmbeddedScripts::Get(EmbeddedScripts::Id::EnvActorEvents));
    task_scheduler::RequestExecutionSync(EmbeddedScripts::Get(EmbeddedScripts::Id::EnvBanner));
    ApplyLuauFlags();
}
