#include "client/env/yielding/yielding.hpp"

#include "core/diagnostics/log.hpp"
#include "core/execution/execution.hpp"
#include "core/globals.hpp"
#include "core/scheduler/scheduler.hpp"

#include <lgc.h>
#include <lualib.h>

#include <condition_variable>
#include <mutex>
#include <queue>
#include <thread>
#include <vector>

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

namespace
{
class YieldWorkerPool
{
  public:
    void Enqueue(std::function<void()> work)
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (!m_started)
            {
                m_started = true;
                for (int i = 0; i < 8; ++i)
                    m_workers.emplace_back([this]() { WorkerLoop(); });
            }
            m_queue.push(std::move(work));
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
                m_queue.pop();
            }
            SehInvoke(work);
        }
    }

    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::queue<std::function<void()>> m_queue;
    std::vector<std::thread> m_workers;
    bool m_started = false;
};

YieldWorkerPool& YieldPool()
{
    // Heap singleton intentionally never destroyed: static destruction would
    // destroy joinable worker threads and call std::terminate during DLL/process
    // teardown. The OS reclaims the pool and its threads on exit.
    static YieldWorkerPool* pool = new YieldWorkerPool();
    return *pool;
}
} // namespace

// Updated by the scheduler on user script requests/execution and by this file
// on every yield/resume. RunYield gates forced full GC on this recent activity
// only; a parked yield must not keep the collector running forever.
std::atomic<uint64_t> g_LastUserScriptActivityMs{0};
std::atomic<uint32_t> g_ActiveYieldResumptions{0};

void Yielding::RunYield()
{
    // Keep the collector cycling for scripts that only allocate small chunks,
    // but only while there was recent user script activity. AnyUserScriptRequested
    // stays true forever after the first request, which made this stop-the-world
    // collection run every 3s even on idle games; a parked yield never expires it
    // either, so the GC gate must not depend on the active-yield count.
    constexpr ULONGLONG kGcIntervalMs = 200;
    constexpr ULONGLONG kActivityWindowMs = 5000;
    static ULONGLONG s_lastStepGc = GetTickCount64();
    const ULONGLONG now = GetTickCount64();
    const ULONGLONG lastActivity = g_LastUserScriptActivityMs.load(std::memory_order_acquire);
    const bool recentActivity = lastActivity != 0 && now >= lastActivity && (now - lastActivity) <= kActivityWindowMs;
    if (recentActivity && now - s_lastStepGc >= kGcIntervalMs && Shared::ExploitThread && Shared::ExploitThread->global)
    {
        auto* g = Shared::ExploitThread->global;
        if (g->GCthreshold != SIZE_MAX)
        {
            s_lastStepGc = now;
            lua_gc(Shared::ExploitThread, LUA_GCSTEP, 64);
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
    Execution::RecordYield(L);
    const uint64_t Generation = Shared::StateGeneration.load(std::memory_order_acquire);
    lua_State* const ExpectedOwner = Shared::ExploitThread;
    // shared->scriptContext points to an interface subobject, while Resume
    // expects the native ScriptContext owner plus its Face offset.
    const uintptr_t ScriptContext = task_scheduler::GetScriptContext(Shared::LastDataModel);
    if (!ScriptContext)
        luaL_error(L, "cannot yield without the active ScriptContext");
    lua_pushthread(L);
    int YieldedThreadRef = lua_ref(L, -1);
    lua_pop(L, 1);

    g_LastUserScriptActivityMs.store(GetTickCount64(), std::memory_order_release);
    g_ActiveYieldResumptions.fetch_add(1, std::memory_order_acq_rel);

    YieldPool().Enqueue(
        [=]()
        {
            Yielded ResumeFunction = YieldingClosure();
            if (Generation != Shared::StateGeneration.load(std::memory_order_acquire))
            {
                // State was reset while the worker ran. Reset cleared the queue
                // and the old lua_State/registry no longer exists; never hand a
                // stale L to lua_unref, just let the old state die with it.
                return;
            }
            if (Shared::ExploitThread != ExpectedOwner)
            {
                g_ActiveYieldResumptions.fetch_sub(1, std::memory_order_acq_rel);
                return;
            }

            {
                std::lock_guard<std::mutex> lock(Shared::YieldQueueMutex);
                Shared::YieldQueue.emplace(
                    [=]() -> void
                    {
                        if (Generation != Shared::StateGeneration.load(std::memory_order_acquire))
                            return;
                        if (Shared::ExploitThread != ExpectedOwner)
                        {
                            g_ActiveYieldResumptions.fetch_sub(1, std::memory_order_acq_rel);
                            return;
                        }
                        RBX::LiveThreadRef YieldingLuaThreadObject{};
                        YieldingLuaThreadObject.thread = L;
                        YieldingLuaThreadObject.thread_ref = YieldedThreadRef;
                        RBX::LiveThreadRef* YieldingLuaThread = &YieldingLuaThreadObject;

                        RBX::debugger_result_t YieldState{};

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
                        g_ActiveYieldResumptions.fetch_sub(1, std::memory_order_acq_rel);
                        g_LastUserScriptActivityMs.store(GetTickCount64(), std::memory_order_release);
                    });
            }
        });

    return lua_yield(L, NULL);
}
