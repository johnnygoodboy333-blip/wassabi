#pragma once

#include <lobject.h>
#include <lstate.h>

#include <atomic>
#include <cstdint>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Closures
{
#ifndef lua_check
#define lua_check(L, i)                                                                                                \
    if (lua_gettop(L) > i)                                                                                             \
    {                                                                                                                  \
        lua_settop(L, i);                                                                                              \
    }
#endif

constexpr const char* LuaHookDispatcherName = "__lunarium_hookfunction_dispatch";

struct HookLayer
{
    int HandleRef = LUA_NOREF;
    int BodyRef = LUA_NOREF;
    Closure* Body = nullptr;
    Closure* ForwardBody = nullptr;
    int HookRef = LUA_NOREF;
    Closure* Hook = nullptr;
    bool Removed = false;
};

struct HookRecord
{
    int TargetRef = LUA_NOREF;
    int OriginalRef = LUA_NOREF;
    int HookRef = LUA_NOREF;
    Closure* OriginalClosure = nullptr;
    bool PreserveFrameIdentity = false;
    bool RestorePending = false;
    std::vector<HookLayer> Layers;
};

struct NewCClosureRecord
{
    int FunctionRef = LUA_NOREF;
    bool Reusable = false;
    bool TemporaryInstallation = false;
};

struct ProtoHookBackup
{
    int HookRef = LUA_NOREF;
    int DispatcherRef = LUA_NOREF;
    Instruction* code = nullptr;
    int sizecode = 0;
    const Instruction* codeentry = nullptr;
    void* execdata = nullptr;
    uintptr_t exectarget = 0;
    uint8_t execflags = 0;
    TValue* k = nullptr;
    int sizek = 0;
    Proto** p = nullptr;
    int sizep = 0;
    uint8_t* lineinfo = nullptr;
    int sizelineinfo = 0;
    int* abslineinfo = nullptr;
    int linegaplog2 = 0;
    uint8_t maxstacksize = 0;
    uint8_t numparams = 0;
    uint8_t is_vararg = 0;
};

struct NamecallFrame
{
    int Depth;
    Closure* Target;
    TString* Atom;
    int AtomRef = LUA_NOREF;
    int ThreadRef = LUA_NOREF;
};

struct SignalRecord
{
    int SignalRef = LUA_NOREF;
    int ConnectionsRef = LUA_NOREF;
    int FunctionsRef = LUA_NOREF;
    int HookRef = LUA_NOREF;
    int CallbackRef = LUA_NOREF;
};

struct HiddenLevel
{
    lua_State* L;
    int level;
    Closure* cl;
};

extern int funcnameinc;
extern std::unordered_map<Closure*, HookRecord> HookRecords;
extern std::shared_mutex HookRecordsMutex;
extern std::atomic<int> HookedCClosureCount;
extern std::atomic<uint64_t> HookRecordsVersion;
extern std::unordered_map<Proto*, int> HookProtoRecords;
extern std::unordered_map<Proto*, ProtoHookBackup> HookedProtos;
extern std::unordered_map<Proto*, Proto*> ClonedProtoOrigins;
extern std::unordered_map<Closure*, NewCClosureRecord> NewCClosureRefs;
extern std::unordered_set<Closure*> WrappedClosures;
extern int LuaHookDispatcherRef;
extern std::unordered_map<lua_State*, std::vector<NamecallFrame>> NamecallFrames;
extern std::unordered_map<void*, SignalRecord> SignalRecords;
extern int DebugInfoOriginalRef;
extern int InvokeOriginalRef;
extern bool InvokeHookInstalled;
extern std::unordered_set<Closure*> HiddenClosures;
extern std::vector<HiddenLevel> HiddenLevels;
extern std::unordered_set<Closure*> HardenedErrorFrames;
extern std::unordered_set<Closure*> ProtectedClosures;

std::string MakeHookGuid();
bool LayerHasHandle(lua_State* L, const HookLayer& layer, int handleIndex);

void ResetLibraryState();
void HideClosure(lua_State* L, Closure* cl);
void HideClosure(lua_State* L, Closure* hidden, Closure*);
void UnhideClosure(lua_State* L, Closure* cl);
int FrameHiddenFilter(lua_State* L, int level);

Closure* to_closure(lua_State* L, int index);
void push_closure(lua_State* L, Closure* closure);
int finish_yieldable_call(lua_State* L);

bool RestoreNamecallAtom(lua_State* L);
void UpdateNamecallAtom(lua_State* L, TString* atom);
void BeginNamecallFrame(lua_State* L, Closure* target);
void EndNamecallFrame(lua_State* L);
int DispatchContinuation(lua_State* L, int status);

Closure* clone_closure(lua_State* L, Closure* source);
void push_clone(lua_State* L, Closure* source);
int HookLuaDispatcher(lua_State* L);

void ensure_debug_info_hook(lua_State* L);

// Inner Lua chunk of a loadstring wrapper closure (upvalue 3), or nullptr
// when fn is not a loadstring wrapper.
Closure* loadstring_inner_closure(Closure* fn);
void ensure_debug_traceback_hook(lua_State* L);
void ensure_fenv_globals(lua_State* L);
void EnsureInvokeSecurityHook(lua_State* L);
void HardenErrorFrameLibs(lua_State* L);
bool IsExecutorClosure(Closure* closure);
void SetPreserveFrameIdentity(Closure* target, bool value);

int loadstring(lua_State* L);
int hookfunction(lua_State* L, int targetIndex, int hookIndex);
int hookfunction(lua_State* L);
int restorefunction(lua_State* L);
int newcclosure(lua_State* L);
int newlclosure(lua_State* L);
int isnewcclosure(lua_State* L);
int getwrappedoriginal(lua_State* L);
int isfunctionhooked(lua_State* L);
int isfunctionprotected(lua_State* L);
int clonefunction(lua_State* L);
int iscclosure(lua_State* L);
int islclosure(lua_State* L);
int is_executor_closure(lua_State* rl);
int gettenv(lua_State* L);
int compareclosures(lua_State* L);
int hooksignal(lua_State* L);
int restoresignal(lua_State* L);
int issignalhooked(lua_State* L);
int setstackhidden(lua_State* L);
int ishiddenstack(lua_State* L);
int setname(lua_State* L);

int hookproto(lua_State* L);
int restoreproto(lua_State* L);
int isprotohooked(lua_State* L);

void register_lib(lua_State* L);
} // namespace Closures
