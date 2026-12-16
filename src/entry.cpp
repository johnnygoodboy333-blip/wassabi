#include "client/env/libs/emu/emu.hpp"
#include "client/env/libs/raknet/raknet.hpp"
#include "core/autoexec/autoexec.hpp"
#include "core/communication/communication.hpp"
#include "core/diagnostics/crash_handler.hpp"
#include "core/diagnostics/log.hpp"
#include "core/emulator/emu_api.hpp"
#include "core/emulator/emu_bridge.hpp"
#include "core/features/feature_gates.hpp"
#include "core/globals.hpp"
#include "core/instances/instance_manager.hpp"
#include "core/module_info.hpp"
#include "core/roblox/offsets/client.hpp"
#include "core/scheduler/scheduler.hpp"
#include "core/updater/updater.hpp"
#include "handler/tp_handler.hpp"
#include "renderer/graphics.hpp"
#include "utils/utils.hpp"

#include <windows.h>

#include <filesystem>
#include <thread>

bool patch(void* address, const void* bytes, size_t length)
{
    DWORD old = 0;

    // PAGE_EXECUTE_WRITECOPY (not plain PAGE_WRITECOPY) so the page stays
    // executable while patched: another thread can execute this page at
    // any moment, and a non-exec intermediate state NX-faults it.
    if (!VirtualProtect(address, length, PAGE_EXECUTE_WRITECOPY, &old))
        return false;

    memcpy(address, bytes, length);

    DWORD restored = 0;
    if (!VirtualProtect(address, length, old, &restored))
        return false;
    FlushInstructionCache(GetCurrentProcess(), address, length);

    return true;
}

void LuauLoadDtc()
{
    HMODULE rbx = GetModuleHandleA("RobloxPlayerBeta.exe");
    if (!rbx)
        return;
    const uint8_t hi[] = {0xeb}; // jmp
    patch(reinterpret_cast<unsigned char*>(rbx) + ClientOffsets::Security::LuauLoadDtcPatch, hi, sizeof(hi));
}

void raknetwatcher()
{
    while (true)
    {
        uintptr_t RakNet = 0;
        while (!(RakNet = task_scheduler::GetJobByTypeName("Net Peer Send")))
        {
            Sleep(250);
        }

        if (FeatureGates::RaknetEnabled())
            Raknet::InitializeHook(RakNet);

        while (task_scheduler::GetJobByTypeName("Net Peer Send") != 0)
        {
        }

        Raknet::ResetHook();
    }
}

void MainThread(HMODULE hModule)
{
    LogFile::Init();
    LOGF("Module", "Execution diagnostics build started; pid=%lu", GetCurrentProcessId());
    Updater::StartBackgroundCheck();
    // Workspace lives next to Module.dll (saved games, scripts and settings).
    // Fall back to %APPDATA%\Orion\workspace if the module path is unknown.
    wchar_t modulePath[MAX_PATH] = {};
    if (GetModuleFileNameW(hModule, modulePath, MAX_PATH) > 0)
    {
        std::filesystem::path moduleDir = std::filesystem::path(modulePath).parent_path();
        if (!moduleDir.empty())
            Shared::workspace_folder = moduleDir / ModuleInfo::WorkspaceSubdir;
    }
    if (Shared::workspace_folder.empty())
    {
        char appdata[MAX_PATH] = {};
        if (GetEnvironmentVariableA(("APPDATA"), appdata, MAX_PATH) && appdata[0] != '\0')
            Shared::workspace_folder =
                std::filesystem::path(appdata) / ModuleInfo::DataDirName / ModuleInfo::WorkspaceSubdir;
        else
            Shared::workspace_folder = std::filesystem::path(ModuleInfo::WorkspaceSubdir);
    }

    {
        std::error_code ec;
        if (!std::filesystem::exists(Shared::workspace_folder, ec))
            std::filesystem::create_directories(Shared::workspace_folder, ec);
    }

    AutoExec::Initialize();

    Communication::Initialize();
    Instances::Initialize();

    TpHandler::Initialize();

    module::core::graphics::graphics->initialize();

    // Disabled at startup to test whether RakPeer vtable hook / busy-wait triggers Error 268.
    // std::thread(raknetwatcher).detach();
}

// Called by the emulator (see orion::emu_api::ATTACH_EXPORT) on its loader
// thread right after LoadLibraryW. Runs before DllMain spawns the module thread,
// so the table is in place before the first environment build.
extern "C" __declspec(dllexport) void orion_emu_attach(const orion::emu_api::Api* api)
{
    EmuBridge::Attach(api);
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID lpReserved)
{
    if (ul_reason_for_call == DLL_PROCESS_ATTACH)
    {
        LuauLoadDtc();

        DisableThreadLibraryCalls(hModule);

        std::thread(MainThread, hModule).detach();

#ifdef _DEBUG
        CrashHandler::Initialize();
#endif
    }

    return TRUE;
}
