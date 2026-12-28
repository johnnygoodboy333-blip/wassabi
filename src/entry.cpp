#include "client/env/libs/emu/emu.hpp"
#include "core/autoexec/autoexec.hpp"
#include "core/bridge/bridge.hpp"
#include "core/communication/communication.hpp"
#include "core/diagnostics/crash_handler.hpp"
#include "core/diagnostics/health.hpp"
#include "core/diagnostics/log.hpp"
#include "core/emulator/emu_api.hpp"
#include "core/emulator/emu_bridge.hpp"
#include "core/globals.hpp"
#include "core/instances/instance_manager.hpp"
#include "core/mcp/mcp_server.hpp"
#include "core/module_info.hpp"
#include "core/roblox/offsets/client.hpp"
#include "core/trust/build_identity.hpp"
#include "core/trust/pe_marker.hpp"
#include "core/trust/signature.hpp"
#include "handler/tp_handler.hpp"
#include "renderer/graphics.hpp"
#include "renderer/ui/ui.hpp"
#include "utils/utils.hpp"

#include <windows.h>

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <thread>

extern "C" __declspec(dllimport) long __stdcall NtProtectVirtualMemory(void* process, void** base, size_t* size,
                                                                       unsigned long new_protect,
                                                                       unsigned long* old_protect);

namespace
{
enum class LuauPatchResult : int
{
    Applied = 0,
    AlreadyApplied,
    ModuleMissing,
    UnexpectedOpcode,
    PatchFailed,
};

std::atomic<HMODULE> g_module{nullptr};
std::atomic<bool> g_mainStarted{false};
std::atomic<LuauPatchResult> g_luauPatchResult{LuauPatchResult::ModuleMissing};
std::atomic<DWORD> g_luauPatchError{0};
} // namespace

bool patch(void* address, const void* bytes, size_t length)
{
    if (!address || !bytes || length == 0)
        return false;

    DWORD old = 0;

    // PAGE_EXECUTE_WRITECOPY (not plain PAGE_WRITECOPY) so the page stays
    // executable while patched: another thread can execute this page at
    // any moment, and a non-exec intermediate state NX-faults it.
    if (!VirtualProtect(address, length, PAGE_EXECUTE_WRITECOPY, &old))
    {
        // Hyperion can reject WRITECOPY on the image; fall back to full RWX.
        if (!VirtualProtect(address, length, PAGE_EXECUTE_READWRITE, &old))
        {
            // User-mode VirtualProtect is hooked/blocked by the client guard;
            // go straight to the ntdll syscall wrapper.
            void* base = address;
            size_t size = length;
            unsigned long oldp = 0;
            if (NtProtectVirtualMemory(GetCurrentProcess(), &base, &size, PAGE_EXECUTE_READWRITE, &oldp) < 0)
            {
                g_luauPatchError.store(GetLastError(), std::memory_order_release);
                return false;
            }
            old = oldp;
        }
    }

    memcpy(address, bytes, length);
    FlushInstructionCache(GetCurrentProcess(), address, length);

    DWORD restored = 0;
    if (!VirtualProtect(address, length, old, &restored))
        return false;
    return true;
}

LuauPatchResult LuauLoadDtc()
{
    HMODULE exe = GetModuleHandleA("RobloxPlayerBeta.exe");
    if (!exe)
        return LuauPatchResult::ModuleMissing;

    auto* target = reinterpret_cast<unsigned char*>(exe) + ClientOffsets::Security::LuauLoadDtcPatch;
    const uint8_t original = *target;
    if (original == 0xEB)
        return LuauPatchResult::AlreadyApplied;
    // The one-byte patch turns a short conditional jump (0x70..0x7F) into a
    // short unconditional jump and reuses the existing displacement byte.
    if (original < 0x70 || original > 0x7F)
        return LuauPatchResult::UnexpectedOpcode;

    const uint8_t hi[] = {0xEB}; // jmp
    if (!patch(target, hi, sizeof(hi)))
        return LuauPatchResult::PatchFailed;
    return LuauPatchResult::Applied;
}

void MainThread(HMODULE hModule)
{
    LogFile::Init();
    BuildIdentity::Initialize();
    PeMarker::Touch();
    Health::Initialize();
    // Injected from OrionUI.exe? The host drops a per-PID marker before
    // LoadLibrary; switch to external mode so the internal main panel stays
    // hidden while notifications and explorer tools keep rendering.
    {
        wchar_t local[MAX_PATH]{};
        if (GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH) > 0 && local[0])
        {
            std::error_code ec;
            const std::filesystem::path marker = std::filesystem::path(local) / L"Orion" /
                                                 (L"external-" + std::to_wstring(GetCurrentProcessId()) + L".flag");
            if (std::filesystem::exists(marker, ec))
            {
                std::filesystem::remove(marker, ec);
                module::core::graphics::ui::SetExternalUIMode(true);
                LOG_INFO("Module", "Injected from OrionUI; external UI mode enabled");
            }
        }
    }
    Health::RegisterComponent("Communication", true, 15000);
    Health::RegisterComponent("Instances", true, 10000);
    Health::RegisterComponent("MCP", true, 10000);
    Health::RegisterComponent("Scheduler", true, 30000);
    LOGF("Module", "Execution diagnostics build started; pid=%lu", GetCurrentProcessId());
    LOGF("Module", "Build identity: %s", BuildIdentity::Details().c_str());
    Signature::StartBackgroundVerify();
    if (!BuildIdentity::IsIntact() || !BuildIdentity::Anchors::Entry())
    {
        LOG_ERROR("Module", "Build watermark invariant failed; running degraded");
        Health::SetState(Health::State::Degraded, "build watermark invariant failed");
    }
    {
        char loadedDetail[256]{};
        snprintf(loadedDetail, sizeof(loadedDetail), "version=%s client=%s pid=%lu %s", ModuleInfo::Version,
                 ModuleInfo::SupportedClientVersion, GetCurrentProcessId(), BuildIdentity::Details().c_str());
        EventLog::Emit("Loaded", loadedDetail);
    }

    switch (g_luauPatchResult.load(std::memory_order_acquire))
    {
    case LuauPatchResult::Applied:
        LOGF("Module", "LuauLoadDtc patch applied");
        break;
    case LuauPatchResult::AlreadyApplied:
        LOGF("Module", "LuauLoadDtc patch already present");
        break;
    case LuauPatchResult::ModuleMissing:
        LOG_ERROR("Module", "LuauLoadDtc skipped: RobloxPlayerBeta.exe is not loaded");
        break;
    case LuauPatchResult::UnexpectedOpcode:
        LOG_ERROR("Module", "LuauLoadDtc skipped: unexpected opcode at target");
        break;
    case LuauPatchResult::PatchFailed:
        // Hyperion write-protects the client image; when the page cannot be
        // opened this is expected, not a failure to report.
        LOGF("Module", "LuauLoadDtc patch skipped: client image write-protected (gle=%lu)",
             static_cast<unsigned long>(g_luauPatchError.load(std::memory_order_acquire)));
        break;
    }

    // Shared data lives in %LOCALAPPDATA%\Roblox\Versions\Orion, next to the
    // Roblox version-* folders, so Workspace, Scripts and settings survive
    // Roblox updates. Fall back to %LOCALAPPDATA%\Roblox\Versions\Orion when
    // the module path is unknown.
    std::filesystem::path orionRoot;
    wchar_t modulePath[MAX_PATH] = {};
    if (GetModuleFileNameW(hModule, modulePath, MAX_PATH) > 0)
    {
        const std::filesystem::path moduleDir = std::filesystem::path(modulePath).parent_path();
        if (!moduleDir.empty() && !moduleDir.parent_path().empty())
            orionRoot = moduleDir.parent_path() / ModuleInfo::DataDirName;
    }
    if (orionRoot.empty())
    {
        char localAppData[MAX_PATH] = {};
        if (GetEnvironmentVariableA(("LOCALAPPDATA"), localAppData, MAX_PATH) && localAppData[0] != '\0')
            orionRoot = std::filesystem::path(localAppData) / "Roblox" / "Versions" / ModuleInfo::DataDirName;
        else
            orionRoot = std::filesystem::path(ModuleInfo::DataDirName);
    }
    Shared::workspace_folder = orionRoot / "Workspace";
    Shared::scripts_folder = orionRoot / "Scripts";

    {
        std::error_code ec;
        std::filesystem::create_directories(Shared::workspace_folder, ec);
        std::filesystem::create_directories(Shared::scripts_folder, ec);
    }
    module::core::graphics::ui::ensure_builtin_scripts();

    AutoExec::Initialize();
    Health::SetComponent("AutoExec", true, "watcher ready");

    Communication::Initialize();
    Instances::Initialize();
    Mcp::Initialize();
    Bridge::Initialize();

    TpHandler::Initialize();
    Health::SetComponent("Scheduler", true, "teleport handler started");

    module::core::graphics::graphics->initialize();
    Health::SetComponent("Graphics", module::core::graphics::graphics->is_initialized,
                         module::core::graphics::graphics->is_initialized ? "initialized" : "swapchain not ready");
    module::core::graphics::ui::c_ui::queue_toast("SherSploitt", "Welcome to SherSploitt");
}

// Called by the emulator (see orion::emu_api::ATTACH_EXPORT) on its loader
// thread right after LoadLibraryW. Attach stores the table, then the module
// thread starts, so the table is in place before the first environment build.
extern "C" __declspec(dllexport) void orion_emu_attach(const orion::emu_api::Api* api)
{
    EmuBridge::Attach(api);

    HMODULE module = g_module.load(std::memory_order_acquire);
    if (!module)
        return;
    if (!g_mainStarted.exchange(true, std::memory_order_acq_rel))
        std::thread(MainThread, module).detach();
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID lpReserved)
{
    if (ul_reason_for_call == DLL_PROCESS_ATTACH)
    {
        g_module.store(hModule, std::memory_order_release);
        g_luauPatchResult.store(LuauLoadDtc(), std::memory_order_release);

        DisableThreadLibraryCalls(hModule);

#ifdef _DEBUG
        CrashHandler::Initialize();
#endif
    }

    return TRUE;
}
