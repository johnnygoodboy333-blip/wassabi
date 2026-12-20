#pragma once
#include "core/diagnostics/log.hpp"
#include "core/globals.hpp"
#include "core/scheduler/scheduler.hpp"
#include "utils/utils.hpp"

#include <Windows.h>

#include <atomic>
#include <thread>

namespace TpHandler
{
inline void Initialize()
{
    static std::atomic<bool> running{false};
    if (running.exchange(true))
        return;

    std::thread(
        []()
        {
#ifdef _DEBUG
            OutputDebugStringA("[Orion] TPHandler: starting\n");
#endif
            LOG_INFO("TPHandler", "Starting TPHandler...");

            task_scheduler::TeleportHandler();
        })
        .detach();
}
} // namespace TpHandler
