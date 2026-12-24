#pragma once

#include <Windows.h>

#include <lstate.h>
#include <lualib.h>

#include <atomic>

namespace Oth
{
static int funcnameinc = 0;

int api_hook(lua_State* L);
int api_unhook(lua_State* L);
int api_iht(lua_State* L);
int api_got(lua_State* L);
int api_grc(lua_State* L);
int api_ih(lua_State* L);
int api_gh(lua_State* L);
int api_rh(lua_State* L);
int tc(lua_State* L);

void register_lib(lua_State* L);
void ResetLibrary();

// Anti-detection: check if a closure is hooked by oth, and get its original c.f
extern std::atomic<bool> g_inTrampoline;
extern std::atomic<int> g_trampolineGameThread;
bool IsHookedClosure(Closure* c);
lua_CFunction GetOriginalCF(Closure* c);
lua_State* GetOriginalThread(lua_State* L);
bool TryGetFakeFrame(lua_State* L, int level, std::string& outName, int& outLine, int* outFuncRef = nullptr);
} // namespace Oth
