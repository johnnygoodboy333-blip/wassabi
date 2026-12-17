#include "client/env/env.hpp"

#include "client/env/hooks/hooks.hpp"
#include "client/env/libs/drawing/helpers/immediate.hpp"
#include "core/diagnostics/log.hpp"
#include "core/features/feature_gates.hpp"
#include "core/globals.hpp"
#include "core/roblox/offsets/update.hpp"
#include "handler/tp_handler.hpp"
#include "utils/utils.hpp"

#include <cstring>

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
// The registry stores each flag name as an MSVC std::string at NodeKey.
bool ReadFlagKey(uintptr_t Node, char* Out, size_t OutSize)
{
    if (!Out || OutSize < 2)
        return false;
    const uintptr_t Key = Node + ClientOffsets::Flags::Reg::NodeKey;
    size_t Size = 0;
    size_t Capacity = 0;
    if (!SafeReadFlag(Key + 16, &Size, sizeof(Size)) || !SafeReadFlag(Key + 24, &Capacity, sizeof(Capacity)))
        return false;
    if (Size == 0 || Size >= OutSize || Size > 0x10000 || Capacity > 0x10000 || Size > Capacity)
        return false;
    uintptr_t Data = Key;
    if (Capacity >= 16 && (!SafeReadFlag(Key, &Data, sizeof(Data)) || !Data))
        return false;
    if (!SafeReadFlag(Data, Out, Size))
        return false;
    Out[Size] = '\0';
    return true;
}
// Walks the client's FFlag registry (the same structure getfflag reads) and
// resolves a flag name to the address of its value storage.
uintptr_t FindClientFlagStorage(const char* Name, ClientFlagKind& Kind)
{
    Kind = ClientFlagKind::Unknown;
    const size_t NameLength = strlen(Name);
    uintptr_t IndirectRegistry = 0;
    SafeReadFlag(ClientOffsets::Flags::Registry, &IndirectRegistry, sizeof(IndirectRegistry));
    const uintptr_t Registries[2] = {ClientOffsets::Flags::Registry, IndirectRegistry};
    for (uintptr_t Registry : Registries)
    {
        uintptr_t Head = 0;
        if (!Registry || !SafeReadFlag(Registry + ClientOffsets::Flags::Reg::ListHead, &Head, sizeof(Head)) || !Head)
            continue;
        uintptr_t Node = 0;
        if (!SafeReadFlag(Head + ClientOffsets::Flags::Reg::NodeNext, &Node, sizeof(Node)))
            continue;
        for (size_t Step = 0; Node && Node != Head && Step < ClientOffsets::Flags::Reg::MaxFlags; ++Step)
        {
            char Key[128]{};
            if (ReadFlagKey(Node, Key, sizeof(Key)) && strncmp(Key, Name, NameLength + 1) == 0)
            {
                uintptr_t Entry = 0;
                uintptr_t Storage = 0;
                uintptr_t Vtable = 0;
                if (!SafeReadFlag(Node + ClientOffsets::Flags::Reg::NodeEntry, &Entry, sizeof(Entry)) || !Entry)
                    return 0;
                if (!SafeReadFlag(Entry, &Vtable, sizeof(Vtable)))
                    return 0;
                if (!SafeReadFlag(Entry + ClientOffsets::Flags::Reg::EntryStorage, &Storage, sizeof(Storage)) ||
                    !Storage)
                    return 0;
                if (Vtable == ClientOffsets::Flags::ValueGetSetBoolVftable ||
                    Vtable == ClientOffsets::Flags::ValueGetSetDynamicBoolVftable)
                    Kind = ClientFlagKind::Boolean;
                else if (Vtable == ClientOffsets::Flags::ValueGetSetIntVftable ||
                         Vtable == ClientOffsets::Flags::ValueGetSetDynamicIntVftable)
                    Kind = ClientFlagKind::Integer;
                return Storage;
            }
            uintptr_t Next = 0;
            if (!SafeReadFlag(Node + ClientOffsets::Flags::Reg::NodeNext, &Next, sizeof(Next)) || Next == Node)
                break;
            Node = Next;
        }
    }
    return 0;
}
} // namespace
// Direct flag storage in the client image. The registry scan below cannot
// see every flag (some are optimised out of the FFlag registry), so the VM-
// critical ones are read from their storage bytes instead.
namespace LuauClientFlags
{
// 0.751.0.7511602 (version-c1f9d027352b4852) Luau fast-flag storage bytes.
// In this build each flag value sits at the start of its record with the name
// pointer at +0x8 (the previous 0.751 build's storage addresses were 0x10
// lower). SaltedInterningTable is enabled in the client; the module's string
// code must use the same salted string-table path or name lookups against
// client-created tables (globals such as task/game) fail nondeterministically.
// IsYieldableSimplify / LoadExplicitGcDisable are not exposed by the 0.751
// dumps; keep them at their compile defaults instead of reading stale 0.750
// addresses.
static uintptr_t SaltedInterningTable = REBASE(0x872A970);
static uintptr_t BufferCage = REBASE(0x8729B00);
static uintptr_t IsYieldableSimplify = 0;
static uintptr_t LoadExplicitGcDisable = 0;
static uintptr_t GcTraceUdata = REBASE(0x8729B60);
static uintptr_t RuntimeFeedback = REBASE(0x8729B40);
static uintptr_t GcHeapShrinkFix = REBASE(0x8729B20);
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

    FFlag::LuauSaltedInterningTable.value = ReadLuauClientFlag(LuauClientFlags::SaltedInterningTable);
    FFlag::LuauBufferCage.value = ReadLuauClientFlag(LuauClientFlags::BufferCage);
    FFlag::LuauIsYieldableSimplify.value = ReadLuauClientFlag(LuauClientFlags::IsYieldableSimplify);
    FFlag::LuauLoadExplicitGcDisable.value = ReadLuauClientFlag(LuauClientFlags::LoadExplicitGcDisable);
    FFlag::LuauGcTraceUdata.value = ReadLuauClientFlag(LuauClientFlags::GcTraceUdata);
    FFlag::LuauRuntimeFeedback.value = ReadLuauClientFlag(LuauClientFlags::RuntimeFeedback);
    DFFlag::LuauGcHeapShrinkFix.value = ReadLuauClientFlag(LuauClientFlags::GcHeapShrinkFix);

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
        {"clone_ref", "cloneref"},
        {"clone_reference", "clonereference"},
        {"compare_function", "comparefunction"},
        {"compare_functions", "comparefunctions"},
        {"compare_instances", "compareinstances"},
        {"del_file", "delfile"},
        {"del_folder", "delfolder"},
        {"do_file", "dofile"},
        {"filter_gc", "filtergc"},
        {"fire_click_detector", "fireclickdetector"},
        {"fire_proximity_prompt", "fireproximityprompt"},
        {"fire_signal", "firesignal"},
        {"fire_touch_interest", "firetouchinterest"},
        {"get_actor_states", "getactorstates"},
        {"get_all_threads", "getallthreads"},
        {"get_calling_script", "getcallingscript"},
        {"get_connections", "getconnections"},
        {"get_custom_asset", "getcustomasset"},
        {"get_executor_name", "getexecutorname"},
        {"get_executor_version", "getexecutorversion"},
        {"get_fps_cap", "getfpscap"},
        {"get_function_hash", "getfunctionhash"},
        {"get_gc", "getgc"},
        {"get_hui", "gethui"},
        {"get_hwid", "gethwid"},
        {"get_instances", "getinstances"},
        {"get_loaded_modules", "getloadedmodules"},
        {"get_menv", "getmenv"},
        {"get_metafield", "getmetafield"},
        {"get_namecall_method", "getnamecallmethod"},
        {"get_nil_instances", "getnilinstances"},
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
        {"get_tenv", "gettenv"},
        {"get_thread_context", "getthreadcontext"},
        {"has_metafield", "hasmetafield"},
        {"has_metatable", "hasmetatable"},
        {"hook_func", "hookfunc"},
        {"hook_meta_method", "hookmetamethod"},
        {"hook_metamethod", "hookmetamethod"},
        {"hook_signal", "hooksignal"},
        {"identify_executor", "identifyexecutor"},
        {"is_c_closure", "iscclosure"},
        {"is_cclosure", "iscclosure"},
        {"is_executor_closure", "isexecutorclosure"},
        {"is_executor_function", "isexecutorfunction"},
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
        {"read_file", "readfile"},
        {"read_file_async", "readfileasync"},
        {"replace_closure", "replaceclosure"},
        {"replicate_signal", "replicatesignal"},
        {"restore_func", "restorefunc"},
        {"restore_function", "restorefunction"},
        {"save_instance", "saveinstance"},
        {"set_clipboard", "setclipboard"},
        {"set_fps_cap", "setfpscap"},
        {"set_hidden_stack", "sethiddenstack"},
        {"set_namecall_method", "setnamecallmethod"},
        {"set_raw_metatable", "setrawmetatable"},
        {"set_rbx_clipboard", "setrbxclipboard"},
        {"set_readonly", "setreadonly"},
        {"set_simulation_radius", "setsimulationradius"},
        {"set_thread_context", "setthreadcontext"},
        {"set_untouched", "setuntouched"},
        {"write_file", "writefile"},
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
    Oth::ResetLibrary();
    Websocket::teardown();
    Shared::RobloxPcallRef = LUA_NOREF;
    lua_getglobal(L, "pcall");
    if (lua_isfunction(L, -1))
        Shared::RobloxPcallRef = lua_ref(L, -1);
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
    if (FeatureGates::RaknetEnabled())
        module::core::environment::Raknet::register_lib(LuaState);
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
    std::string signal = R"LUA(local Signal = {}
Signal.__index = Signal

function Signal.new()
    local self = setmetatable({}, Signal)
    self._connections = {}
    return self
end

function Signal:Connect(callback)
    if type(callback) ~= "function" then
        error("Signal:Connect expects a function", 2)
    end

    local connections = self._connections
    local conn = {
        Connected = true,
        _connected = true,
        _callback = callback,
        _signal = self,
    }

    local function disconnect()
        if not conn.Connected then
            return
        end
        conn.Connected = false
        conn._connected = false
        for i = #connections, 1, -1 do
            if connections[i] == conn then
                table.remove(connections, i)
                break
            end
        end
    end

    conn.Disconnect = disconnect
    conn.Destroy = disconnect
    table.insert(connections, conn)
    return conn
end

function Signal:Once(callback)
    if type(callback) ~= "function" then
        error("Signal:Once expects a function", 2)
    end

    local conn
    conn = self:Connect(function(...)
        if conn then
            conn:Disconnect()
        end
        callback(...)
    end)
    return conn
end

function Signal:Fire(...)
    local snapshot = table.clone(self._connections)
    for i = 1, #snapshot do
        local conn = snapshot[i]
        if conn.Connected then
            task.spawn(conn._callback, ...)
        end
    end
end

function Signal:Wait()
    local thread = coroutine.running()
    local conn
    conn = self:Connect(function(...)
        if conn then
            conn:Disconnect()
        end
        if coroutine.status(thread) == "suspended" then
            task.spawn(thread, ...)
        end
    end)
    return coroutine.yield()
end

function Signal:DisconnectAll()
    local connections = self._connections
    for i = #connections, 1, -1 do
        local conn = connections[i]
        conn.Connected = false
        conn._connected = false
        connections[i] = nil
    end
end

Signal.Destroy = Signal.DisconnectAll

getgenv().Signal = Signal
getgenv().VoltSignal = Signal
getgenv().RealSignal = Signal)LUA";
    std::string websocketScript = R"LUA(
do
    local WebSocket = {}

    function WebSocket.connect(url)
        local id, openErr = __ws_open(url)
        if type(id) ~= "number" then
            error(tostring(openErr or "WebSocket.connect failed"), 2)
        end

        local function makeEvent()
            local ok, inst = pcall(function()
                return Instance.new("BindableEvent")
            end)
            if ok and inst and inst.Event then
                return {
                    Event = inst.Event,
                    Fire = function(self, ...)
                        inst:Fire(...)
                    end
                }
            end
            local sig = Signal.new()
            return {
                Event = sig,
                Fire = function(self, ...)
                    sig:Fire(...)
                end
            }
        end

        local messages = makeEvent()
        local closed = makeEvent()

        local socket = {}
        socket.IsClosed = false
        socket.OnMessage = messages.Event
        socket.OnClose = closed.Event

        function socket.Send(self, message, binary)
            if self ~= socket then
                binary = message
                message = self
            end
            local payload
            if type(message) == "string" then
                payload = message
            else
                payload = tostring(message)
            end
            if type(binary) == "boolean" then
                __ws_send(id, payload, binary)
            else
                __ws_send(id, payload)
            end
        end

        function socket.Close(self)
            socket.IsClosed = true
            __ws_close(id)
        end

        socket.send = socket.Send
        socket.close = socket.Close

        task.spawn(function()
            while true do
                local inbox, done = __ws_poll(id)

                if inbox then
                    for index = 1, #inbox do
                        messages:Fire(inbox[index])
                    end
                end

                if done then
                    socket.IsClosed = true
                    closed:Fire()
                    break
                end

                task.wait(0.03)
            end
        end)

        return socket
    end

    WebSocket.Connect = WebSocket.connect
    WebSocket.New = WebSocket.connect
    WebSocket.new = WebSocket.connect

    local genv = getgenv and getgenv() or _G
    genv.WebSocket = WebSocket
    genv.websocket = WebSocket

    if type(genv.syn) ~= "table" then
        genv.syn = {}
    end

    genv.syn.websocket = WebSocket
    if type(request) == "function" then
        genv.syn.request = request
        genv.syn.http_request = request
    end
    if type(set_thread_identity) == "function" then
        genv.syn.set_thread_identity = set_thread_identity
    end
    if type(get_thread_identity) == "function" then
        genv.syn.get_thread_identity = get_thread_identity
    end
    if type(queue_on_teleport) == "function" then
        genv.syn.queue_on_teleport = queue_on_teleport
    end

    -- CoreGui is the only container game scripts cannot reach, so moving the
    -- GUI there is what actually protects it. Resolve gethui at call time:
    -- asking for it while the environment is still initialising would create
    -- the hidden container before the client finishes booting.
    genv.syn.protect_gui = function(gui)
        if typeof(gui) == "Instance" then
            pcall(function() gui.Parent = gethui() end)
        end
        return gui
    end
    genv.syn.unprotect_gui = function(gui)
        if typeof(gui) == "Instance" then
            pcall(function() gui.Parent = game:GetService("Players").LocalPlayer.PlayerGui end)
        end
        return gui
    end

    _G.WebSocket = WebSocket
    _G.websocket = WebSocket
    shared.WebSocket = WebSocket
    shared.websocket = WebSocket
end
)LUA";

    std::string jsonScript = R"LUA(
do
    local genv = getgenv()
    local NULLVAL = setmetatable({}, { __tostring = function() return "null" end })
    local ArrayMT = { __jsonKind = "array" }
    local ObjectMT = { __jsonKind = "object" }
    local json = { null = NULLVAL }

    local function clampDepth(v)
        if type(v) ~= "number" then return 512 end
        v = math.floor(v)
        if v < 1 then return 1 end
        if v > 4096 then return 4096 end
        return v
    end
    local function kindOf(t)
        if type(t) ~= "table" then return nil end
        local mt = getmetatable(t)
        local k = mt and rawget(mt, "__jsonKind")
        if k == "array" or k == "object" then return k end
        local n = 0
        for key in pairs(t) do
            if type(key) ~= "number" or math.floor(key) ~= key or key < 1 then return "object" end
            if key > n then n = key end
        end
        if n == 0 then return "object" end
        for i = 1, n do if rawget(t, i) == nil then return "object" end end
        return "array"
    end
    local function escapeStr(s)
        local out = {}
        for i = 1, #s do
            local b = string.byte(s, i)
            if b == 34 then out[#out + 1] = '\\"'
            elseif b == 92 then out[#out + 1] = "\\\\"
            elseif b == 8 then out[#out + 1] = "\\b"
            elseif b == 12 then out[#out + 1] = "\\f"
            elseif b == 10 then out[#out + 1] = "\\n"
            elseif b == 13 then out[#out + 1] = "\\r"
            elseif b == 9 then out[#out + 1] = "\\t"
            elseif b < 32 then out[#out + 1] = string.format("\\u%04x", b)
            else out[#out + 1] = string.char(b) end
        end
        return table.concat(out)
    end
    local function utf8FromCp(cp)
        if cp < 0x80 then return string.char(cp)
        elseif cp < 0x800 then return string.char(0xC0 + (cp // 64), 0x80 + (cp % 64))
        elseif cp < 0x10000 then return string.char(0xE0 + (cp // 4096), 0x80 + ((cp // 64) % 64), 0x80 + (cp % 64))
        else return string.char(0xF0 + (cp // 262144), 0x80 + ((cp // 4096) % 64), 0x80 + ((cp // 64) % 64), 0x80 + (cp % 64)) end
    end

    local function parseJSON(text, opts)
        local len = #text
        local pos = 1
        local function err(msg)
            error({ msg = msg, pos = pos }, 0)
        end
        local function peek()
            if pos > len then return nil end
            return string.byte(text, pos)
        end
        local function skipWs()
            while pos <= len do
                local b = string.byte(text, pos)
                if b == 32 or b == 9 or b == 10 or b == 13 then pos = pos + 1 else break end
            end
        end
        local function parseString()
            pos = pos + 1
            local out = {}
            while true do
                if pos > len then err("unterminated string") end
                local b = string.byte(text, pos)
                if b == 34 then
                    pos = pos + 1
                    return table.concat(out)
                elseif b == 92 then
                    pos = pos + 1
                    if pos > len then err("unterminated escape") end
                    local e = string.byte(text, pos)
                    pos = pos + 1
                    local ch = string.char(e)
                    if ch == '"' then out[#out + 1] = '"'
                    elseif ch == "\\" then out[#out + 1] = "\\"
                    elseif ch == "/" then out[#out + 1] = "/"
                    elseif ch == "b" then out[#out + 1] = string.char(8)
                    elseif ch == "f" then out[#out + 1] = string.char(12)
                    elseif ch == "n" then out[#out + 1] = string.char(10)
                    elseif ch == "r" then out[#out + 1] = string.char(13)
                    elseif ch == "t" then out[#out + 1] = string.char(9)
                    elseif ch == "u" then
                        local function hex4()
                            if pos + 3 > len then err("invalid unicode escape") end
                            local h = string.sub(text, pos, pos + 3)
                            if not string.match(h, "^%x%x%x%x$") then err("invalid unicode escape") end
                            pos = pos + 4
                            return tonumber(h, 16)
                        end
                        local cp = hex4()
                        if cp >= 0xD800 and cp <= 0xDBFF then
                            if string.byte(text, pos) == 92 and string.byte(text, pos + 1) == 117 then
                                pos = pos + 2
                                local lo = hex4()
                                if lo < 0xDC00 or lo > 0xDFFF then err("invalid surrogate pair") end
                                cp = 0x10000 + (cp - 0xD800) * 0x400 + (lo - 0xDC00)
                            else
                                err("unpaired surrogate")
                            end
                        elseif cp >= 0xDC00 and cp <= 0xDFFF then
                            err("unpaired surrogate")
                        end
                        out[#out + 1] = utf8FromCp(cp)
                    else
                        err("invalid escape")
                    end
                elseif b < 32 then
                    err("unescaped control character in string")
                else
                    out[#out + 1] = string.char(b)
                    pos = pos + 1
                end
            end
        end
        local parseValue
        parseValue = function(depth)
            if depth > opts.maxDepth then err("maximum depth exceeded") end
            skipWs()
            local b = peek()
            if b == nil then err("unexpected end of input") end
            local c = string.char(b)
            if c == '"' then
                return parseString()
            elseif c == "{" then
                pos = pos + 1
                local t = setmetatable({}, ObjectMT)
                skipWs()
                if peek() == 125 then pos = pos + 1 return t end
                while true do
                    skipWs()
                    if peek() ~= 34 then err("expected string key") end
                    local k = parseString()
                    skipWs()
                    if peek() ~= 58 then err("expected ':'") end
                    pos = pos + 1
                    t[k] = parseValue(depth + 1)
                    skipWs()
                    local nb = peek()
                    if nb == 44 then pos = pos + 1
                    elseif nb == 125 then pos = pos + 1 break
                    else err("expected ',' or '}'") end
                end
                return t
            elseif c == "[" then
                pos = pos + 1
                local t = setmetatable({}, ArrayMT)
                skipWs()
                if peek() == 93 then pos = pos + 1 return t end
                local i = 0
                while true do
                    i = i + 1
                    local v = parseValue(depth + 1)
                    if v == nil then
                        t[i] = NULLVAL
                    else
                        t[i] = v
                    end
                    skipWs()
                    local nb = peek()
                    if nb == 44 then pos = pos + 1
                    elseif nb == 93 then pos = pos + 1 break
                    else err("expected ',' or ']'") end
                end
                return t
            elseif c == "t" then
                if string.sub(text, pos, pos + 3) == "true" then pos = pos + 4 return true end
                err("invalid literal")
            elseif c == "f" then
                if string.sub(text, pos, pos + 4) == "false" then pos = pos + 5 return false end
                err("invalid literal")
            elseif c == "n" then
                if string.sub(text, pos, pos + 3) == "null" then
                    pos = pos + 4
                    if opts.useNull then return NULLVAL end
                    return nil
                end
                err("invalid literal")
            elseif c == "-" or (b >= 48 and b <= 57) then
                local start = pos
                if peek() == 45 then pos = pos + 1 end
                local first = peek()
                if first == nil then err("invalid number") end
                if first == 48 then
                    pos = pos + 1
                elseif first >= 49 and first <= 57 then
                    while pos <= len do
                        local d = string.byte(text, pos)
                        if d < 48 or d > 57 then break end
                        pos = pos + 1
                    end
                else
                    err("invalid number")
                end
                if peek() == 46 then
                    pos = pos + 1
                    local d = peek()
                    if d == nil or d < 48 or d > 57 then err("invalid number") end
                    while pos <= len do
                        local dd = string.byte(text, pos)
                        if dd < 48 or dd > 57 then break end
                        pos = pos + 1
                    end
                end
                local eb = peek()
                if eb == 101 or eb == 69 then
                    pos = pos + 1
                    local sb = peek()
                    if sb == 43 or sb == 45 then pos = pos + 1 end
                    local d = peek()
                    if d == nil or d < 48 or d > 57 then err("invalid number") end
                    while pos <= len do
                        local dd = string.byte(text, pos)
                        if dd < 48 or dd > 57 then break end
                        pos = pos + 1
                    end
                end
                return tonumber(string.sub(text, start, pos - 1))
            end
            err("unexpected character")
        end
        skipWs()
        local v = parseValue(1)
        skipWs()
        if pos <= len then err("trailing characters") end
        return v
    end

    local function decodeOpts(o)
        if o == nil then return { useNull = true, maxDepth = 512 } end
        if type(o) == "boolean" then return { useNull = o, maxDepth = 512 } end
        if type(o) ~= "table" then error("decode options must be a boolean or table", 3) end
        local useNull = o.useNull
        if useNull == nil then useNull = true elseif type(useNull) ~= "boolean" then error("useNull must be a boolean", 3) end
        return { useNull = useNull, maxDepth = clampDepth(o.maxDepth) }
    end
    local function checkJsonString(v, fname)
        if type(v) ~= "string" then error(fname .. " expects a string", 3) end
        return v
    end
    local function parseProtected(text, opts)
        local ok, a = pcall(parseJSON, text, opts)
        if ok then return true, a end
        if type(a) == "table" and a.msg then return false, nil, a.msg, a.pos end
        return false, nil, tostring(a), 1
    end
)LUA";
    // Split: a single raw literal above 16 KB trips MSVC C2026 on some toolchains.
    jsonScript += R"LUA(

    local function encodeOpts(o, forcePretty)
        local r = { pretty = false, indent = "  ", sortKeys = false, emptyTableAsArray = false, errorOnUnsupported = false, invalidNull = false, maxDepth = 512 }
        if o == nil then
        elseif type(o) == "boolean" then
            r.pretty = o
        elseif type(o) == "number" then
            r.pretty = true
            local n = math.floor(o)
            if n < 0 then n = 0 elseif n > 16 then n = 16 end
            r.indent = string.rep(" ", n)
        elseif type(o) == "string" then
            r.pretty = true
            r.indent = string.sub(o, 1, 32)
        elseif type(o) == "table" then
            if o.pretty ~= nil then r.pretty = o.pretty and true or false end
            if o.sortKeys ~= nil then r.sortKeys = o.sortKeys and true or false end
            if o.emptyTableAsArray ~= nil then r.emptyTableAsArray = o.emptyTableAsArray and true or false end
            if o.errorOnUnsupported ~= nil then r.errorOnUnsupported = o.errorOnUnsupported and true or false end
            if o.encodeInvalidNumbersAsNull ~= nil then r.invalidNull = o.encodeInvalidNumbersAsNull and true or false end
            if o.indent ~= nil then
                if type(o.indent) ~= "string" then error("indent must be a string", 3) end
                r.indent = string.sub(o.indent, 1, 32)
            end
            r.maxDepth = clampDepth(o.maxDepth)
        else
            error("encode options must be boolean, number, string, or table", 3)
        end
        if forcePretty then r.pretty = true end
        return r
    end

    local encodeValue
    encodeValue = function(v, opts, depth, level, active)
        if depth > opts.maxDepth then error("maximum depth exceeded", 0) end
        if v == NULLVAL then return "null" end
        local tv = type(v)
        if tv == "nil" then
            return "null"
        elseif tv == "boolean" then
            return tostring(v)
        elseif tv == "number" then
            if v ~= v or v == math.huge or v == -math.huge then
                if opts.invalidNull then return "null" end
                error("cannot encode NaN or infinite number", 0)
            end
            if v == math.floor(v) and math.abs(v) < 9007199254740992 then return string.format("%d", v) end
            return tostring(v)
        elseif tv == "string" then
            return '"' .. escapeStr(v) .. '"'
        elseif tv == "table" then
            if active[v] then error("cycle detected", 0) end
            local kind = kindOf(v)
            local count = 0
            for _ in pairs(v) do count = count + 1 end
            local asArray = kind == "array" or (count == 0 and opts.emptyTableAsArray)
            active[v] = true
            local result
            if asArray then
                local parts = {}
                for i = 1, #v do parts[#parts + 1] = encodeValue(rawget(v, i), opts, depth + 1, level + 1, active) end
                if opts.pretty and #parts > 0 then
                    local inner = string.rep(opts.indent, level + 1)
                    local outer = string.rep(opts.indent, level)
                    result = "[\n" .. inner .. table.concat(parts, ",\n" .. inner) .. "\n" .. outer .. "]"
                else
                    result = "[" .. table.concat(parts, ",") .. "]"
                end
            else
                local keys = {}
                for k in pairs(v) do keys[#keys + 1] = k end
                if opts.sortKeys then table.sort(keys, function(a, b) return tostring(a) < tostring(b) end) end
                local parts = {}
                for _, k in ipairs(keys) do
                    local ks
                    if type(k) == "string" then ks = '"' .. escapeStr(k) .. '"'
                    elseif type(k) == "number" then ks = '"' .. escapeStr(tostring(k)) .. '"'
                    else error("object keys must be strings or numbers", 0) end
                    local val = rawget(v, k)
                    if val == nil then val = v[k] end
                    parts[#parts + 1] = ks .. (opts.pretty and ": " or ":") .. encodeValue(val, opts, depth + 1, level + 1, active)
                end
                if opts.pretty and #parts > 0 then
                    local inner = string.rep(opts.indent, level + 1)
                    local outer = string.rep(opts.indent, level)
                    result = "{\n" .. inner .. table.concat(parts, ",\n" .. inner) .. "\n" .. outer .. "}"
                else
                    result = "{" .. table.concat(parts, ",") .. "}"
                end
            end
            active[v] = nil
            return result
        end
        if opts.errorOnUnsupported then error("unsupported type: " .. tv, 0) end
        return "null"
    end
    local function encodeImpl(v, o, forcePretty)
        return encodeValue(v, encodeOpts(o, forcePretty), 1, 0, {})
    end

    json.decode = function(text, o)
        checkJsonString(text, "json.decode")
        local opts = decodeOpts(o)
        local ok, v, msg, p = parseProtected(text, opts)
        if ok then return v end
        error(msg .. " at position " .. tostring(p), 0)
    end
    json.parse = json.decode
    local function tryDecodeImpl(fname, text, options)
        checkJsonString(text, fname)
        local opts = decodeOpts(options)
        local ok, v, msg, p = parseProtected(text, opts)
        if ok then return true, v end
        return false, nil, fname .. ": " .. msg .. " at position " .. tostring(p), p
    end
    json.tryDecode = function(text, options) return tryDecodeImpl("json.tryDecode", text, options) end
    json.decodeSafe = function(text, options) return tryDecodeImpl("json.decodeSafe", text, options) end
    json.validate = function(text, o)
        checkJsonString(text, "json.validate")
        local opts = decodeOpts(o)
        local ok, v, msg, p = parseProtected(text, opts)
        if ok then return true end
        return false, "json.validate: " .. msg .. " at position " .. tostring(p), p
    end
    json.encode = function(v, o) return encodeImpl(v, o, false) end
    json.stringify = json.encode
    json.encodePretty = function(v, o) return encodeImpl(v, o, true) end
    json.pretty = json.encodePretty
    json.clone = function(v, o)
        local text = encodeImpl(v, o, false)
        return json.decode(text, { useNull = true, maxDepth = 4096 })
    end
    json.format = function(text, encOpts, decOpts)
        checkJsonString(text, "json.format")
        local v = json.decode(text, decOpts)
        return encodeImpl(v, encOpts, true)
    end
    json.minify = function(text, decOpts)
        checkJsonString(text, "json.minify")
        local v = json.decode(text, decOpts)
        return encodeImpl(v, nil, false)
    end
    json.array = function(src)
        local t = setmetatable({}, ArrayMT)
        if src == nil then return t end
        if type(src) ~= "table" then error("json.array expects a table", 2) end
        for i = 1, #src do t[i] = rawget(src, i) end
        return t
    end
    json.object = function(src)
        local t = setmetatable({}, ObjectMT)
        if src == nil then return t end
        if type(src) ~= "table" then error("json.object expects a table", 2) end
        for k, v in pairs(src) do t[k] = v end
        return t
    end
    json.isArray = function(v) return kindOf(v) == "array" end
    json.isObject = function(v) return kindOf(v) == "object" end
    json.isNull = function(v) return v == NULLVAL end
    json.type = function(...)
        if select("#", ...) == 0 then return "no value" end
        local v = ...
        if v == NULLVAL then return "null" end
        if type(v) == "table" then return kindOf(v) end
        return type(v)
    end
    json.escape = function(s)
        checkJsonString(s, "json.escape")
        return escapeStr(s)
    end
    json.quote = function(s)
        checkJsonString(s, "json.quote")
        return '"' .. escapeStr(s) .. '"'
    end
    json.unescape = function(s)
        checkJsonString(s, "json.unescape")
        local text = s
        if string.sub(s, 1, 1) ~= '"' then text = '"' .. s .. '"' end
        local ok, v, msg, p = parseProtected(text, { useNull = true, maxDepth = 512 })
        if ok then return v end
        error(msg .. " at position " .. tostring(p), 0)
    end
    json.keys = function(t)
        if type(t) ~= "table" then error("json.keys expects a table", 2) end
        local out = setmetatable({}, ArrayMT)
        local i = 0
        for k in pairs(t) do i = i + 1 out[i] = k end
        return out
    end
    json.values = function(t)
        if type(t) ~= "table" then error("json.values expects a table", 2) end
        local out = setmetatable({}, ArrayMT)
        local i = 0
        for _, v in pairs(t) do i = i + 1 out[i] = v end
        return out
    end
    json.getPath = function(obj, path, defaultValue)
        if type(obj) ~= "table" then error("json.getPath expects a table", 2) end
        local keys = {}
        if type(path) == "string" then
            for tok in string.gmatch(path, "[^%.]+") do keys[#keys + 1] = tok end
        elseif type(path) == "table" then
            for i = 1, #path do keys[#keys + 1] = path[i] end
        else
            error("json.getPath expects a string or table path", 2)
        end
        local cur = obj
        for _, k in ipairs(keys) do
            if type(cur) ~= "table" then return defaultValue end
            if type(k) == "string" and string.match(k, "^-?%d+$") then
                cur = rawget(cur, tonumber(k))
            else
                cur = cur[k]
            end
            if cur == nil then return defaultValue end
        end
        return cur
    end
    json.getpath = json.getPath

    genv.json = json
end
)LUA";

    std::string actorEventsScript = R"LUA(
do
    local genv = getgenv()
    local added = Instance.new("BindableEvent")
    added.Name = "on_actor_added"
    genv.on_actor_added = added
    local created = Signal.new()
    genv.on_actor_state_created = created
    local seen = {}
    local function markAdded(actor)
        if seen[actor] then return false end
        seen[actor] = true
        return true
    end
    pcall(function()
        game.DescendantAdded:Connect(function(inst)
            if typeof(inst) == "Instance" and inst:IsA("Actor") and markAdded(inst) then
                added:Fire(inst)
            end
        end)
    end)
    local origRun = genv.run_on_actor
    if type(origRun) == "function" then
        local function wrap(...)
            local args = table.pack(...)
            local results = table.pack(origRun(table.unpack(args, 1, args.n)))
            local actor = args[1]
            if typeof(actor) == "Instance" and actor:IsA("Actor") then
                if markAdded(actor) then added:Fire(actor) end
                created:Fire(actor)
            end
            return table.unpack(results, 1, results.n)
        end
        genv.run_on_actor = wrap
        genv.runonactor = wrap
    end
end
)LUA";

    std::string timeFilterScript = R"LUA(
do
    local genv = getgenv()
    local MONTH_SEC = 30.436875 * 86400
    local YEAR_SEC = 365.2425 * 86400

    -- Duration values are nanoseconds internally, like the reference
    -- implementation: unit conversions round at the nanosecond.
    local DurationMT = {}
    local function durationNew(ns)
        return setmetatable({ _ns = ns }, DurationMT)
    end
    local function checkNumber(v, fname)
        if type(v) ~= "number" then error(fname .. " expects a number", 3) end
        return v
    end
    local Duration = {}
    Duration.FromNanoseconds = function(v) return durationNew(checkNumber(v, "Duration.FromNanoseconds")) end
    Duration.FromMicroseconds = function(v) return durationNew(checkNumber(v, "Duration.FromMicroseconds") * 1e3) end
    Duration.FromMilliseconds = function(v) return durationNew(checkNumber(v, "Duration.FromMilliseconds") * 1e6) end
    Duration.FromSeconds = function(v) return durationNew(checkNumber(v, "Duration.FromSeconds") * 1e9) end
    Duration.FromMinutes = function(v) return durationNew(checkNumber(v, "Duration.FromMinutes") * 60e9) end
    Duration.FromHours = function(v) return durationNew(checkNumber(v, "Duration.FromHours") * 3600e9) end
    Duration.FromDays = function(v) return durationNew(checkNumber(v, "Duration.FromDays") * 86400e9) end
    Duration.FromMonths = function(v) return durationNew(checkNumber(v, "Duration.FromMonths") * MONTH_SEC * 1e9) end
    Duration.FromYears = function(v) return durationNew(checkNumber(v, "Duration.FromYears") * YEAR_SEC * 1e9) end
    Duration.TimeSinceEpoch = function() return durationNew(tick() * 1e9) end
    DurationMT.__index = function(self, k)
        local ns = rawget(self, "_ns")
        if ns == nil then return nil end
        if k == "Nanoseconds" then return ns
        elseif k == "Microseconds" then return ns / 1e3
        elseif k == "Milliseconds" then return ns / 1e6
        elseif k == "Seconds" then return ns / 1e9
        elseif k == "Minutes" then return ns / 60e9
        elseif k == "Hours" then return ns / 3600e9
        elseif k == "Days" then return ns / 86400e9
        elseif k == "Months" then return ns / (MONTH_SEC * 1e9)
        elseif k == "Years" then return ns / (YEAR_SEC * 1e9)
        end
        return nil
    end
    DurationMT.__tostring = function(self) return "Duration(" .. tostring((rawget(self, "_ns") or 0) / 1e9) .. "s)" end
    DurationMT.__eq = function(a, b) return type(b) == "table" and rawget(a, "_ns") == rawget(b, "_ns") end
    DurationMT.__lt = function(a, b) return rawget(a, "_ns") < rawget(b, "_ns") end
    DurationMT.__le = function(a, b) return rawget(a, "_ns") <= rawget(b, "_ns") end
    DurationMT.__add = function(a, b) return durationNew(rawget(a, "_ns") + rawget(b, "_ns")) end
    DurationMT.__sub = function(a, b) return durationNew(rawget(a, "_ns") - rawget(b, "_ns")) end

    local StopwatchMethods = {}
    local StopwatchMT = {}
    local function stopwatchElapsed(self)
        local acc = rawget(self, "_accum") or 0
        if rawget(self, "_running") then
            acc = acc + (tick() - (rawget(self, "_startedAt") or tick())) * 1e9
        end
        return durationNew(acc)
    end
    function StopwatchMethods.Start(self)
        if not rawget(self, "_running") then
            rawset(self, "_startedAt", tick())
            rawset(self, "_running", true)
        end
    end
    function StopwatchMethods.Stop(self)
        if rawget(self, "_running") then
            rawset(self, "_accum", (rawget(self, "_accum") or 0) + (tick() - rawget(self, "_startedAt")) * 1e9)
            rawset(self, "_running", false)
            rawset(self, "_startedAt", nil)
        end
    end
    function StopwatchMethods.Reset(self)
        rawset(self, "_accum", 0)
        if rawget(self, "_running") then rawset(self, "_startedAt", tick()) end
    end
    StopwatchMT.__index = function(self, k)
        if k == "ElapsedTime" then return stopwatchElapsed(self) end
        return StopwatchMethods[k]
    end
    StopwatchMT.__tostring = function() return "Stopwatch" end
    local Stopwatch = {
        new = function()
            return setmetatable({ _accum = 0, _running = false, _startedAt = nil }, StopwatchMT)
        end,
    }

    local TimerMT = {}
    local function timerSchedule(self)
        local gen = (rawget(self, "_gen") or 0) + 1
        rawset(self, "_gen", gen)
        if not rawget(self, "_enabled") then return end
        local interval = rawget(self, "_intervalSec") or 1
        local startedAt = tick()
        rawset(self, "_startedAt", startedAt)
        rawset(self, "_deadline", startedAt + interval)
        task.delay(interval, function()
            if rawget(self, "_gen") ~= gen or not rawget(self, "_enabled") then return end
            rawset(self, "_lastElapsedSec", tick() - startedAt)
            local sig = rawget(self, "_onElapsed")
            if sig then sig:Fire() end
            local count = rawget(self, "_count")
            if count ~= nil and count >= 0 then
                count = count - 1
                rawset(self, "_count", count)
                if count <= 0 then
                    rawset(self, "_enabled", false)
                    rawset(self, "_gen", gen + 1)
                    rawset(self, "_deadline", nil)
                    return
                end
            end
            timerSchedule(self)
        end)
    end
    TimerMT.__index = function(self, k)
        if k == "Enabled" then return rawget(self, "_enabled") and true or false
        elseif k == "Interval" then return durationNew((rawget(self, "_intervalSec") or 1) * 1e9)
        elseif k == "RepetitionCount" then return rawget(self, "_count")
        elseif k == "TimeLeft" then
            if not rawget(self, "_enabled") then return durationNew(0) end
            local d = (rawget(self, "_deadline") or tick()) - tick()
            if d < 0 then d = 0 end
            return durationNew(d * 1e9)
        elseif k == "LastElapsed" then return durationNew((rawget(self, "_lastElapsedSec") or 0) * 1e9)
        elseif k == "OnElapsed" then return rawget(self, "_onElapsed")
        end
        return nil
    end
    TimerMT.__newindex = function(self, k, v)
        if k == "Enabled" then
            if type(v) ~= "boolean" then error("Timer.Enabled must be a boolean", 2) end
            rawset(self, "_enabled", v)
            if v then
                timerSchedule(self)
            else
                rawset(self, "_gen", (rawget(self, "_gen") or 0) + 1)
                rawset(self, "_deadline", nil)
            end
        elseif k == "Interval" then
            if type(v) ~= "table" or getmetatable(v) ~= DurationMT then
                error("Timer.Interval must be a Duration", 2)
            end
            local sec = (rawget(v, "_ns") or 0) / 1e9
            if sec ~= sec or sec <= 0 or sec == math.huge then
                error("Timer.Interval must be finite and greater than zero", 2)
            end
            rawset(self, "_intervalSec", sec)
            if rawget(self, "_enabled") then timerSchedule(self) end
        elseif k == "RepetitionCount" then
            if type(v) ~= "number" then error("Timer.RepetitionCount must be a number", 2) end
            rawset(self, "_count", math.floor(v))
            if rawget(self, "_enabled") and rawget(self, "_count") == 0 then
                rawset(self, "_enabled", false)
                rawset(self, "_gen", (rawget(self, "_gen") or 0) + 1)
                rawset(self, "_deadline", nil)
            end
        else
            rawset(self, k, v)
        end
    end
    TimerMT.__tostring = function() return "Timer" end
    local Timer = {
        new = function()
            local self = setmetatable({}, TimerMT)
            rawset(self, "_enabled", false)
            rawset(self, "_intervalSec", 1)
            rawset(self, "_count", -1)
            rawset(self, "_lastElapsedSec", 0)
            rawset(self, "_gen", 0)
            rawset(self, "_onElapsed", Signal.new())
            return self
        end,
    }

    local FilterMT = { __tostring = function(self) return rawget(self, "_kind") or "Filter" end }
    local function newFilter(kind, data)
        local f = { _kind = kind }
        if data then for k, v in pairs(data) do f[k] = v end end
        return setmetatable(f, FilterMT)
    end
    local function needInt(v, fname)
        if type(v) ~= "number" or math.floor(v) ~= v then error(fname .. " expects an integer", 3) end
        return v
    end
    local function needStr(v, fname)
        if type(v) ~= "string" then error(fname .. " expects a string", 3) end
        return v
    end
    local function needIndex(idx, fname)
        needInt(idx, fname)
        if idx < 1 then error(fname .. " expects an index >= 1", 3) end
        return idx
    end
    local function listCopy(filters, fname)
        if filters ~= nil and type(filters) ~= "table" then error(fname .. " expects a table of filters", 3) end
        local list = {}
        if filters then for i = 1, #filters do list[i] = filters[i] end end
        return list
    end
    local AllFilter = { new = function(filters) return newFilter("AllFilter", { _list = listCopy(filters, "AllFilter.new") }) end }
    local AnyFilter = { new = function(filters) return newFilter("AnyFilter", { _list = listCopy(filters, "AnyFilter.new") }) end }
    local ArgCountFilter = { new = function(n) return newFilter("ArgCountFilter", { _count = needInt(n, "ArgCountFilter.new") }) end }
    local ArgumentFilter = { new = function(idx, val) return newFilter("ArgumentFilter", { _index = needIndex(idx, "ArgumentFilter.new"), _value = val }) end }
    local CallerFilter = { new = function(invert)
        if type(invert) ~= "boolean" then error("CallerFilter.new expects a boolean", 2) end
        return newFilter("CallerFilter", { _invert = invert })
    end }
    local InstanceNameFilter = { new = function(idx, name) return newFilter("InstanceNameFilter", { _index = needIndex(idx, "InstanceNameFilter.new"), _name = needStr(name, "InstanceNameFilter.new") }) end }
    local InstanceTypeFilter = { new = function(idx, cls) return newFilter("InstanceTypeFilter", { _index = needIndex(idx, "InstanceTypeFilter.new"), _class = needStr(cls, "InstanceTypeFilter.new") }) end }
    local NamecallFilter = { new = function(method) return newFilter("NamecallFilter", { _method = needStr(method, "NamecallFilter.new") }) end }
    local NotFilter = { new = function(target)
        if type(target) ~= "function" and not (type(target) == "table" and rawget(target, "_kind") ~= nil) then
            error("NotFilter.new expects a filter", 2)
        end
        return newFilter("NotFilter", { _target = target })
    end }
    local TypeFilter = { new = function(idx, typeName) return newFilter("TypeFilter", { _index = needIndex(idx, "TypeFilter.new"), _typeName = needStr(typeName, "TypeFilter.new") }) end }
    local UserdataTypeFilter = { new = function(idx, ud)
        if type(ud) ~= "userdata" then error("UserdataTypeFilter.new expects a userdata value", 2) end
        return newFilter("UserdataTypeFilter", { _index = needIndex(idx, "UserdataTypeFilter.new"), _udType = typeof(ud) })
    end }

    local evaluateFilter
    evaluateFilter = function(filter, callerFn, ...)
        local argc = select("#", ...)
        if type(filter) == "function" then return filter(...) and true or false end
        if type(filter) ~= "table" then return false end
        local kind = rawget(filter, "_kind")
        if kind == "AllFilter" then
            local l = rawget(filter, "_list")
            for i = 1, #l do if not evaluateFilter(l[i], callerFn, ...) then return false end end
            return true
        elseif kind == "AnyFilter" then
            local l = rawget(filter, "_list")
            for i = 1, #l do if evaluateFilter(l[i], callerFn, ...) then return true end end
            return false
        elseif kind == "ArgCountFilter" then
            return argc == rawget(filter, "_count")
        elseif kind == "ArgumentFilter" then
            local idx = rawget(filter, "_index")
            if idx > argc then return false end
            return select(idx, ...) == rawget(filter, "_value")
        elseif kind == "CallerFilter" then
            local mine = callerFn ~= nil and isexecutorclosure(callerFn) and true or false
            if rawget(filter, "_invert") then return not mine end
            return mine
        elseif kind == "InstanceNameFilter" then
            local idx = rawget(filter, "_index")
            if idx > argc then return false end
            local a = select(idx, ...)
            return typeof(a) == "Instance" and a.Name == rawget(filter, "_name")
        elseif kind == "InstanceTypeFilter" then
            local idx = rawget(filter, "_index")
            if idx > argc then return false end
            local a = select(idx, ...)
            if typeof(a) ~= "Instance" then return false end
            local ok, res = pcall(function() return a:IsA(rawget(filter, "_class")) end)
            return ok and res == true
        elseif kind == "NamecallFilter" then
            if type(getnamecallmethod) ~= "function" then return false end
            return getnamecallmethod() == rawget(filter, "_method")
        elseif kind == "NotFilter" then
            return not evaluateFilter(rawget(filter, "_target"), callerFn, ...)
        elseif kind == "TypeFilter" then
            local idx = rawget(filter, "_index")
            if idx > argc then return false end
            return type(select(idx, ...)) == rawget(filter, "_typeName")
        elseif kind == "UserdataTypeFilter" then
            local idx = rawget(filter, "_index")
            if idx > argc then return false end
            local a = select(idx, ...)
            return type(a) == "userdata" and typeof(a) == rawget(filter, "_udType")
        end
        return false
    end
    local function getfilter(filter, original, filtered)
        if type(filter) ~= "function" and not (type(filter) == "table" and rawget(filter, "_kind") ~= nil) then
            error("getfilter expects a filter", 2)
        end
        if type(original) ~= "function" then error("getfilter expects original to be a function", 2) end
        if type(filtered) ~= "function" then error("getfilter expects filtered to be a function", 2) end
        return function(...)
            local callerFn = debug.info(2, "f")
            if evaluateFilter(filter, callerFn, ...) then return filtered(...) end
            return original(...)
        end
    end

    genv.Duration = Duration
    genv.Stopwatch = Stopwatch
    genv.Timer = Timer
    genv.AllFilter = AllFilter
    genv.AnyFilter = AnyFilter
    genv.ArgCountFilter = ArgCountFilter
    genv.ArgumentFilter = ArgumentFilter
    genv.CallerFilter = CallerFilter
    genv.InstanceNameFilter = InstanceNameFilter
    genv.InstanceTypeFilter = InstanceTypeFilter
    genv.NamecallFilter = NamecallFilter
    genv.NotFilter = NotFilter
    genv.TypeFilter = TypeFilter
    genv.UserdataTypeFilter = UserdataTypeFilter
    genv.getfilter = getfilter
    genv.get_filter = getfilter
end
)LUA";

    // Injected last so it runs after the libraries above exist: prints a
    // one-line banner whenever the module (re)initialises on a place, so the
    // console shows the executor is alive without needing to run a script.
    std::string bannerScript = R"LUA(
pcall(function()
    local logged = false
    pcall(function()
        local logService = game:GetService("LogService")
        if logService and typeof(logService.Info) == "function" then
            logService:Info("SherSploitt is in this client :)")
            logged = true
        end
    end)
    if not logged then
        local out = (typeof(print) == "function") and print or warn
        pcall(out, "SherSploitt is in this client :)")
    end
end)
)LUA";

    // Input through Roblox's own VirtualInputManager. Raw SendInput can only
    // reach a foreground window, and Windows refuses to let a background
    // process steal focus (SetForegroundWindow returns FALSE), so every click
    // and key press landed in whatever app the user had in front. VirtualInput-
    // Manager feeds the client's input pipeline directly: IsMouseButtonPressed
    // turns true, InputBegan fires and GetMouseLocation reports the exact
    // position, all while the client sits behind another window.
    std::string inputScript = R"LUA(
pcall(task.defer, function()
    local genv = getgenv()
    if genv.__rxs_input_vim then
        return
    end

    local vim
    local function getVim()
        if vim then return vim end
        pcall(function()
            vim = game:GetService("VirtualInputManager")
        end)
        return vim
    end
    genv.__rxs_input_vim = true

    local uis = game:GetService("UserInputService")

    -- A held button leaks into the next test: debUNC refuses to run any input
    -- test while IsMouseButtonPressed is true, so every click releases inside
    -- the same call and the watchdog clears anything left behind.
    local buttonTypes = {
        Enum.UserInputType.MouseButton1,
        Enum.UserInputType.MouseButton2,
        Enum.UserInputType.MouseButton3,
    }

    local orig = {}
    for _, name in ipairs({
        "mousemoveabs", "mousemoverel", "mousescroll",
        "mouse1click", "mouse1press", "mouse1release",
        "mouse2click", "mouse2press", "mouse2release",
        "keypress", "keyrelease", "keyclick",
    }) do
        orig[name] = genv[name]
    end

    local function cursor()
        local p = uis:GetMouseLocation()
        local x, y = math.floor(p.X + 0.5), math.floor(p.Y + 0.5)
        if x < 0 or y < 0 then
            local vp = workspace.CurrentCamera.ViewportSize
            x, y = math.floor(vp.X / 2), math.floor(vp.Y / 2)
        end
        return x, y
    end

    -- Feeding the client's own input pipeline can flip the camera into a locked
    -- mouse mode, and debUNC refuses to test any input while MouseBehavior is
    -- not Default, so every injected action hands the mouse straight back.
    local function unlock()
        if uis.MouseBehavior ~= Enum.MouseBehavior.Default then
            pcall(function()
                uis.MouseBehavior = Enum.MouseBehavior.Default
            end)
        end
    end

    -- Games lock the camera the moment the cursor sits in the viewport, and a
    -- locked mouse makes every executor input test refuse to run. Only a lock
    -- that survives without any input at all is treated as stale: while the
    -- player is actually moving the mouse nothing is touched, so a real
    -- first-person camera keeps working.
    local function move(x, y)
        if __client_focused and __client_focused() and orig.mousemoveabs then
            return orig.mousemoveabs(x, y)
        end
        local v = getVim()
        if not v then return orig.mousemoveabs(x, y) end
        if not pcall(v.SendMouseMoveEvent, v, x, y, game) then
            pcall(v.SendMouseMove, v, x, y)
        end
        unlock()
    end

    local function button(index, down)
        local x, y = cursor()
        pcall(vim.SendMouseButtonEvent, vim, x, y, index, down, game, 1)
        unlock()
    end

    -- KeyCode values in this environment do not follow the Windows virtual-key
    -- numbers Roblox uses (E is 101 here, 69 there), so scripts that pass a raw
    -- VK code - and every executor does - matched nothing. Try the value table
    -- first (what Enum.KeyCode.X.Value gives here) and fall back to a real VK
    -- name map.
    local vkNames = {
        [0x08] = "Backspace", [0x09] = "Tab", [0x0D] = "Return", [0x10] = "LeftShift",
        [0x11] = "LeftControl", [0x12] = "LeftAlt", [0x13] = "Pause", [0x14] = "CapsLock",
        [0x1B] = "Escape", [0x20] = "Space", [0x21] = "PageUp", [0x22] = "PageDown",
        [0x23] = "End", [0x24] = "Home", [0x25] = "Left", [0x26] = "Up",
        [0x27] = "Right", [0x28] = "Down", [0x2C] = "Print", [0x2D] = "Insert",
        [0x2E] = "Delete", [0x5B] = "LeftSuper", [0x5C] = "RightSuper", [0x5D] = "Menu",
        [0x90] = "NumLock", [0x91] = "ScrollLock", [0xA0] = "LeftShift", [0xA1] = "RightShift",
        [0xA2] = "LeftControl", [0xA3] = "RightControl", [0xA4] = "LeftAlt", [0xA5] = "RightAlt",
    }
    for i = 0, 9 do
        vkNames[0x30 + i] = ({ "Zero", "One", "Two", "Three", "Four", "Five", "Six", "Seven", "Eight", "Nine" })[i + 1]
    end
    for i = 0, 25 do
        vkNames[0x41 + i] = string.char(65 + i)
    end
    for i = 0, 23 do
        vkNames[0x70 + i] = "F" .. (i + 1)   -- F1..F24 (F13 = 0x7C, used by tests)
    end

    local function keyEnum(code)
        if typeof(code) == "EnumItem" then
            return code
        end
        if typeof(code) == "string" then
            local ok, item = pcall(function()
                return Enum.KeyCode[code]
            end)
            if ok and typeof(item) == "EnumItem" then
                return item
            end
            return nil
        end

        -- The Windows virtual-key map has to win over the value scan: this
        -- environment numbers KeyCode items differently (Pipe happens to be
        -- 0x7C = VK_F13), so scanning values first turned every F13 keystroke
        -- into a Pipe press and the input tests rejected it as foreign input.
        local name = vkNames[code]
        if name then
            local ok, item = pcall(function()
                return Enum.KeyCode[name]
            end)
            if ok and typeof(item) == "EnumItem" then
                return item
            end
        end

        for _, item in ipairs(Enum.KeyCode:GetEnumItems()) do
            if item.Value == code then
                return item
            end
        end
    end

    local function keyEvent(code, down)
        if __client_focused and __client_focused() then
            local fn = down and orig.keypress or orig.keyrelease
            if fn then return fn(code) end
        end
        local v = getVim()
        if not v then return false end
        local enum = keyEnum(code)
        if not enum then
            return false
        end
        local ok = pcall(v.SendKeyEvent, v, down, enum, false, game)
        unlock()
        return ok
    end

    local releaseStale = function() end

    genv.mousemoveabs = function(x, y)
        releaseStale()
        move(math.floor(x + 0.5), math.floor(y + 0.5))
    end

    -- kept for diagnostics: the raw OS wheel path (SendInput + window message)
    genv.__mousescroll_os = orig.mousescroll

    -- Mouse buttons were still going through the raw OS path, which needs the
    -- game to own the foreground and produced no InputBegan at all when it did
    -- not. The VirtualInputManager route works unfocused and, with
    -- gameProcessedEvent cleared, also updates IsMouseButtonPressed.
    -- VirtualInputManager numbers the buttons from zero: 0 is the left button,
    -- 1 the right and 2 the middle. Passing the usual 1/2/3 made mouse1press fire
    -- a MouseButton2 event, which every detection harness flags as foreign input
    -- and then skips the test with "the mouse was being used".
    local function pressButton(index, down)
        if __client_focused and __client_focused() then
            local map = {
                [1] = down and orig.mouse1press or orig.mouse1release,
                [2] = down and orig.mouse2press or orig.mouse2release,
            }
            if map[index] then
                return map[index]()
            end
        end
        local v = getVim()
        if not v then return false end
        local x, y = cursor()
        local ok = pcall(v.SendMouseButtonEvent, v, x, y, index - 1, down, game, 0)
        if not ok then
            ok = pcall(v.SendMouseButtonEvent, v, x, y, index - 1, down, game, 1)
        end
        unlock()
        return ok
    end

    genv.mouse1press = function() pressButton(1, true) end
    genv.mouse1release = function() pressButton(1, false) end
    genv.mouse1click = function()
        pressButton(1, true)
        pressButton(1, false)
    end
    genv.mouse2press = function() pressButton(2, true) end
    genv.mouse2release = function() pressButton(2, false) end
    genv.mouse2click = function()
        pressButton(2, true)
        pressButton(2, false)
    end
    genv.mouse3press = function() pressButton(3, true) end
    genv.mouse3release = function() pressButton(3, false) end
    genv.mouse3click = function()
        pressButton(3, true)
        pressButton(3, false)
    end

    -- Scripts commonly reach for services as bare globals (UserInputService,
    -- Players, RunService...). Without them the first `UserInputService.InputBegan`
    -- line dies with "attempt to index nil", which is exactly what hubs report.
    for _, serviceName in ipairs({
        "Players", "UserInputService", "RunService", "TweenService", "HttpService",
        "Lighting", "ReplicatedStorage", "ReplicatedFirst", "StarterGui", "StarterPack",
        "SoundService", "ContentProvider", "ContextActionService", "GuiService",
        "TextService", "TeleportService", "CollectionService", "PathfindingService",
        "Teams", "Chat", "MarketplaceService", "LocalizationService",
        "HapticService", "VRService", "Stats", "GroupService", "BadgeService",
    }) do
        if genv[serviceName] == nil then
            local ok, service = pcall(function()
                return game:GetService(serviceName)
            end)
            if ok and service ~= nil then
                genv[serviceName] = service
            end
        end
    end

    genv.mousemoverel = function(dx, dy)
        local x, y = cursor()
        move(x + math.floor(dx + 0.5), y + math.floor(dy + 0.5))
    end

    genv.mousescroll = function(delta)
        -- A wheel event only reaches UserInputService while the window owns the
        -- foreground, and VirtualInputManager clamps every notch to +1 so a
        -- scroll down zoomed in exactly like a scroll up. Use the real Win32
        -- wheel directly when the client is already in front, otherwise borrow
        -- the foreground for a single frame through the native cycle helper and
        -- give it straight back.
        if __client_focused and __client_focused() then
            return orig.mousescroll(delta)
        end
        -- VirtualInputManager first while unfocused: its wheel API takes a
        -- boolean isForwardScroll, not a delta, so passing the numeric delta
        -- (always truthy) scrolled up for every call. One notch per call.
        local v = getVim()
        if v then
            local x, y = cursor()
            if pcall(v.SendMouseWheelEvent, v, x, y, delta > 0, game) then
                unlock()
                return
            end
        end
        if __wheel_os_cycle and __wheel_os_cycle(delta) then
            return
        end
        return orig.mousescroll(delta)
    end

    genv.keypress = function(code)
        if not keyEvent(code, true) then
            return orig.keypress(code)
        end
    end

    genv.keyrelease = function(code)
        if not keyEvent(code, false) then
            return orig.keyrelease(code)
        end
    end

    genv.keyclick = function(code)
        if not keyEvent(code, true) then
            return orig.keyclick(code)
        end
        task.wait()
        keyEvent(code, false)
    end
end)
)LUA";

    // getloadedmodules' GCO pass only sees modules with an executor closure.
    // Add the engine-loaded PlayerModule at call time. Do NOT keep a table of
    // every ModuleScript in _G: that roots thousands of instances from the old
    // DataModel across a teleport and turns the next teardown into a UAF crash.
    std::string loadedModulesScript = R"LUA(pcall(task.defer, function()
    local original = _G.getloadedmodules
    _G.getloadedmodules = function(...)
        local result = original(...)
        local seen = {}
        for _, module in ipairs(result) do seen[module] = true end
        local player = game:GetService("Players").LocalPlayer
        local playerScripts = player and player:FindFirstChild("PlayerScripts")
        local candidates = {
            game:GetService("StarterPlayer"):FindFirstChild("PlayerModule", true),
            playerScripts and player:FindFirstChild("PlayerScripts") and playerScripts:FindFirstChild("PlayerModule", true),
        }
        for _, module in ipairs(candidates) do
            if typeof(module) == "Instance" and module:IsA("ModuleScript") and not seen[module] then
                seen[module] = true
                result[#result + 1] = module
            end
        end
        return result
    end
end))LUA";
    RegisterSnakeCaseAliases(L);
    LOGF("Environment", "initalizeEnvironment: aliases done");
    task_scheduler::RequestExecutionSync(inputScript);
    task_scheduler::RequestExecutionSync(loadedModulesScript);
    task_scheduler::RequestExecutionSync(signal);
    task_scheduler::RequestExecutionSync(websocketScript);
    task_scheduler::RequestExecutionSync(timeFilterScript);
    task_scheduler::RequestExecutionSync(jsonScript);
    task_scheduler::RequestExecutionSync(actorEventsScript);
    task_scheduler::RequestExecutionSync(bannerScript);
    ApplyLuauFlags();
}
