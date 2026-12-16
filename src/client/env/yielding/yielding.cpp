#include "client/env/yielding/yielding.hpp"

#include "core/diagnostics/log.hpp"
#include "core/globals.hpp"
#include "core/scheduler/scheduler.hpp"

#include <lgc.h>
#include <lualib.h>

static void SehInvoke(const std::function<void()>& fn)
{
    __try
    {
        fn();
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        LOGF("Yielding", "Resume callback raised exception 0x%08lX", GetExceptionCode());
    }
}

void Yielding::RunYield()
{
    // Keep the collector cycling even while the test loop only allocates small
    // chunks: without this a fresh cycle can sit paused behind a large 150%
    // heap goal and weak tables stay uncollected for much longer than 5s.
    static ULONGLONG s_lastForcedGc = GetTickCount64();
    const ULONGLONG now = GetTickCount64();
    if (now - s_lastForcedGc >= 3000 && Shared::ExploitThread && Shared::ExploitThread->global)
    {
        auto* g = Shared::ExploitThread->global;
        // Never interfere with code that deliberately pauses GC (getgc grace).
        if (g->GCthreshold != SIZE_MAX)
        {
            s_lastForcedGc = now;
            const ULONGLONG start = GetTickCount64();
            luaC_fullgc(Shared::ExploitThread);
            const ULONGLONG took = GetTickCount64() - start;
            if (took >= 50)
                LOGF("Yielding", "periodic GC took %llu ms", took);
        }
    }
    std::queue<std::function<void()>> batch;
    {
        std::lock_guard<std::mutex> lock(Shared::YieldQueueMutex);
        if (Shared::YieldQueue.empty())
            return;
        batch.swap(Shared::YieldQueue);
    }

    while (!batch.empty())
    {
        SehInvoke(batch.front());
        batch.pop();
    }
}

int Yielding::YieldExecution(lua_State* L, const std::function<Yielded()>& YieldingClosure)
{
    const uint64_t Generation = Shared::StateGeneration.load();
    // shared->scriptContext points to an interface subobject, while Resume
    // expects the native ScriptContext owner plus its Face offset.
    const uintptr_t ScriptContext = task_scheduler::GetScriptContext(Shared::LastDataModel);
    if (!ScriptContext)
        luaL_error(L, "cannot yield without the active ScriptContext");
    lua_pushthread(L);
    int YieldedThreadRef = lua_ref(L, -1);
    lua_pop(L, 1);

    std::thread(
        [=]
        {
            Yielded ResumeFunction = YieldingClosure();
            if (Generation != Shared::StateGeneration.load())
                return;

            {
                std::lock_guard<std::mutex> lock(Shared::YieldQueueMutex);
                Shared::YieldQueue.emplace(
                    [=]() -> void
                    {
                        if (Generation != Shared::StateGeneration.load())
                            return;
                        RBX::LiveThreadRef YieldingLuaThreadObject{};
                        YieldingLuaThreadObject.thread = L;
                        YieldingLuaThreadObject.thread_ref = YieldedThreadRef;
                        RBX::LiveThreadRef* YieldingLuaThread = &YieldingLuaThreadObject;

                        RBX::debugger_result_t YieldState{};

                        // The resume callback must never escape: ScriptContextResume has to be
                        // reached or the yielding thread stays suspended forever and whatever
                        // it was running never finishes (this stranded whole UNC runs). A
                        // throwing resume is converted into a normal Lua error value so the
                        // thread still unwinds and its caller sees a failure instead of a hang.
                        int Results = 0;
                        __try
                        {
                            Results = ResumeFunction(L);
                        }
                        __except (EXCEPTION_EXECUTE_HANDLER)
                        {
                            LOGF("Yielding", "Resume body raised 0x%08lX; resuming with error", GetExceptionCode());
                            lua_pushstring(L, "yielding: resume callback raised a native exception");
                            Results = 1;
                        }

                        Roblox::ScriptContextResume(ScriptContext + Offsets::ExtraSpace::ScriptContextToResume,
                                                    &YieldState, &YieldingLuaThread, Results, false, nullptr);

                        lua_unref(L, YieldedThreadRef);
                    });
            }
        })
        .detach();

    return lua_yield(L, NULL);
}
