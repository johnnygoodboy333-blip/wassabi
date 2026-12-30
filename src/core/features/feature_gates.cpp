#include "core/features/feature_gates.hpp"

#include <Windows.h>

#include <atomic>
#include <string>

namespace FeatureGates
{
namespace
{
std::wstring AppDataDirectory()
{
    wchar_t buffer[MAX_PATH]{};
    const DWORD len = GetEnvironmentVariableW(L"APPDATA", buffer, MAX_PATH);
    if (len == 0 || len >= MAX_PATH)
        return L".";

    std::wstring path(buffer, len);
    while (!path.empty() && (path.back() == L'\\' || path.back() == L'/'))
        path.pop_back();
    return path;
}

std::wstring OrionDataDirectory()
{
    return AppDataDirectory() + L"\\Orion";
}

std::wstring MarkerPath(const wchar_t* name)
{
    return OrionDataDirectory() + L"\\" + name;
}

bool MarkerPresent(const wchar_t* name)
{
    const std::wstring path = MarkerPath(name);
    const DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES;
}

// One cached marker poll: present is refreshed at most every 500 ms, and only
// the caller that claims the tick slot pays the GetFileAttributes call.
struct PolledMarker
{
    std::atomic<bool> present{false};
    std::atomic<ULONGLONG> lastPollTick{0};
};

PolledMarker& RaknetMarker()
{
    static PolledMarker marker;
    return marker;
}

PolledMarker& NetMarker()
{
    static PolledMarker marker;
    return marker;
}

PolledMarker& LogsMarker()
{
    static PolledMarker marker;
    return marker;
}

PolledMarker& InternalUIMarker()
{
    static PolledMarker marker;
    return marker;
}

PolledMarker& AutoUpdateMarker()
{
    static PolledMarker marker;
    return marker;
}

PolledMarker& OthMarker()
{
    static PolledMarker marker;
    return marker;
}

PolledMarker& AutoExecMarker()
{
    static PolledMarker marker;
    return marker;
}

PolledMarker& McpMarker()
{
    static PolledMarker marker;
    return marker;
}

PolledMarker& FpsOverlayMarker()
{
    static PolledMarker marker;
    return marker;
}

bool PollMarker(PolledMarker& marker, const wchar_t* name)
{
    const ULONGLONG now = GetTickCount64();
    ULONGLONG last = marker.lastPollTick.load(std::memory_order_acquire);
    if (now - last >= 500 && marker.lastPollTick.compare_exchange_strong(last, now, std::memory_order_acq_rel))
        marker.present.store(MarkerPresent(name), std::memory_order_release);
    return marker.present.load(std::memory_order_acquire);
}

void UpdatePolledMarker(PolledMarker& marker, bool present)
{
    marker.present.store(present, std::memory_order_release);
    marker.lastPollTick.store(GetTickCount64(), std::memory_order_release);
}

void SetMarkerPresent(const wchar_t* name, bool present)
{
    const std::wstring dir = OrionDataDirectory();
    CreateDirectoryW(dir.c_str(), nullptr);

    const std::wstring path = MarkerPath(name);
    if (!present)
    {
        DeleteFileW(path.c_str());
        return;
    }

    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE && GetLastError() != ERROR_ALREADY_EXISTS)
    {
        file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    }
    if (file != INVALID_HANDLE_VALUE)
        CloseHandle(file);
}
} // namespace

bool OthEnabled()
{
    return !PollMarker(OthMarker(), L"oth.off");
}

bool RaknetEnabled()
{
    if (MarkerPresent(L"raknet.off"))
        return false;
    (void)PollMarker(RaknetMarker(), L"raknet.on");
    return true;
}

bool NetEnabled()
{
    return PollMarker(NetMarker(), L"net.on");
}

bool Logs()
{
    return PollMarker(LogsMarker(), L"logs.on");
}

bool InternalUI()
{
    return !PollMarker(InternalUIMarker(), L"internal-ui.off");
}

bool AutoUpdateEnabled()
{
    return PollMarker(AutoUpdateMarker(), L"auto-update.on");
}

bool AutoExecEnabled()
{
    return !PollMarker(AutoExecMarker(), L"autoexec.off");
}

bool McpEnabled()
{
    return PollMarker(McpMarker(), L"mcp.on");
}

bool FpsOverlayEnabled()
{
    return PollMarker(FpsOverlayMarker(), L"fps-overlay.on");
}

void SetOthEnabled(bool enabled)
{
    SetMarkerPresent(L"oth.off", !enabled);
    UpdatePolledMarker(OthMarker(), !enabled);
}

void SetRaknetEnabled(bool enabled)
{
    SetMarkerPresent(L"raknet.on", enabled);
    UpdatePolledMarker(RaknetMarker(), enabled);
}

void SetNetEnabled(bool enabled)
{
    SetMarkerPresent(L"net.on", enabled);
    UpdatePolledMarker(NetMarker(), enabled);
}

void SetLogsEnabled(bool enabled)
{
    SetMarkerPresent(L"logs.on", enabled);
    UpdatePolledMarker(LogsMarker(), enabled);
}

void SetInternalUIEnabled(bool enabled)
{
    SetMarkerPresent(L"internal-ui.off", !enabled);
    UpdatePolledMarker(InternalUIMarker(), !enabled);
}

void SetAutoUpdateEnabled(bool enabled)
{
    SetMarkerPresent(L"auto-update.on", enabled);
    UpdatePolledMarker(AutoUpdateMarker(), enabled);
}

void SetAutoExecEnabled(bool enabled)
{
    SetMarkerPresent(L"autoexec.off", !enabled);
    UpdatePolledMarker(AutoExecMarker(), !enabled);
}

void SetMcpEnabled(bool enabled)
{
    SetMarkerPresent(L"mcp.on", enabled);
    UpdatePolledMarker(McpMarker(), enabled);
}

void SetFpsOverlayEnabled(bool enabled)
{
    SetMarkerPresent(L"fps-overlay.on", enabled);
    UpdatePolledMarker(FpsOverlayMarker(), enabled);
}
} // namespace FeatureGates
