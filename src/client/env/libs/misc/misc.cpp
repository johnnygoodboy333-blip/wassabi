#include "client/env/libs/misc/misc.hpp"

#include "client/env/env.hpp"
#include "client/env/libs/closures/closures.hpp"
#include "client/env/libs/http/http.hpp"
#include "client/env/libs/reflection/reflection.hpp"
#include "client/env/libs/script/script.hpp"
#include "client/env/yielding/yielding.hpp"
#include "core/diagnostics/log.hpp"
#include "core/execution/execution.hpp"
#include "core/globals.hpp"
#include "core/roblox/offsets/fflags.hpp"
#include "core/saveinstance_config.hpp"
#include "core/scheduler/scheduler.hpp"
#include "utils/utils.hpp"

#include <Windows.h>

#include <cpr/cpr.h>
#include <lgc.h>
#include <lmem.h>
#include <lstate.h>
#include <ltable.h>
#include <lualib.h>
#include <nlohmann/json.hpp>
#include <shellapi.h>
#include <shlobj.h>
#include <tlhelp32.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Miscellaneous
{

// Tovek local decompiler client
// Tovek local decompiler client
namespace Tovek
{
static std::mutex LaunchMutex;
// Lifetime guard ---------------------------------------------------------
// The server must never outlive the Roblox session that started it:
//  * Every server we spawn (or adopt) lives inside a Job Object with
//    JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE. JobHandle is deliberately kept
//    open for the whole session and never inherited by children; when
//    Roblox exits - clean exit, crash, or Task Manager kill - the OS
//    closes the handle and Windows terminates every process in the job.
//    No cleanup code has to run inside the dying client.
//  * ServerProcess is kept so liveness can be polled. This replaces the
//    old sticky "Launched" flag: a dead server is respawned instead of
//    every request waiting out the deadline against a corpse.
//  * GuardExistingServers() runs once, before the first request (and
//    before the early probe spawn), sweeping servers left over from a
//    previous session: orphans whose parent Roblox is gone are killed so
//    port 3000 is free, live ones are adopted into our job so they die
//    with this session too.
static HANDLE JobHandle = nullptr;
static HANDLE ServerProcess = nullptr;
static DWORD ServerPid = 0;
static bool ExistingGuarded = false;

static std::wstring ModuleDirectory()
{
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&ModuleDirectory), &module))
        return {};
    wchar_t path[MAX_PATH] = {};
    const DWORD length = GetModuleFileNameW(module, path, MAX_PATH);
    if (length == 0 || length >= MAX_PATH)
        return {};
    std::wstring full(path, length);
    const size_t slash = full.find_last_of(L"\\/");
    if (slash == std::wstring::npos)
        return {};
    return full.substr(0, slash);
}

std::wstring DecompilerPath()
{
    // Only successful lookups are cached: an empty result used to be cached
    // forever, so installing decompiler.exe after the module had already
    // probed once left the decompiler permanently "not found" until the next
    // inject.
    static std::wstring cached;
    static std::mutex cacheMutex;

    std::lock_guard<std::mutex> lock(cacheMutex);
    if (!cached.empty())
        return cached;

    auto exists = [](const std::wstring& candidate)
    { return GetFileAttributesW(candidate.c_str()) != INVALID_FILE_ATTRIBUTES; };

    std::vector<std::wstring> directories;
    directories.reserve(5);

    const std::wstring moduleDirectory = ModuleDirectory();
    if (!moduleDirectory.empty())
        directories.push_back(moduleDirectory);

    wchar_t executable[MAX_PATH] = {};
    const DWORD executableLength = GetModuleFileNameW(nullptr, executable, MAX_PATH);
    if (executableLength > 0 && executableLength < MAX_PATH)
    {
        const std::wstring full(executable, executableLength);
        const size_t slash = full.find_last_of(L"\\/");
        if (slash != std::wstring::npos)
            directories.push_back(full.substr(0, slash));
    }

    wchar_t appData[MAX_PATH] = {};
    const DWORD appDataLength = GetEnvironmentVariableW(L"APPDATA", appData, MAX_PATH);
    if (appDataLength > 0 && appDataLength < MAX_PATH)
    {
        const std::wstring base(appData, appDataLength);
        directories.push_back(base + L"\\Orion");
        directories.push_back(base + L"\\Orion\\workspace");
    }

    wchar_t localAppData[MAX_PATH] = {};
    const DWORD localAppDataLength = GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, MAX_PATH);
    if (localAppDataLength > 0 && localAppDataLength < MAX_PATH)
        directories.push_back(std::wstring(localAppData, localAppDataLength) + L"\\Orion");

    for (const std::wstring& directory : directories)
    {
        const std::wstring candidate = directory + L"\\" + kExeName;
        if (exists(candidate))
        {
            cached = candidate;
            return cached;
        }
    }

    return {};
}

// Create (once) the kill-on-close job. The handle is intentionally never
// closed by us: process teardown closes it, and that close is exactly
// what kills the server. Windows 8+ supports nested jobs, so this works
// even when the Roblox client already runs inside another job.
// Call with LaunchMutex held.
static HANDLE EnsureJob()
{
    if (JobHandle)
        return JobHandle;
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (!job)
        return nullptr;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
    {
        CloseHandle(job);
        return nullptr;
    }
    JobHandle = job;
    return JobHandle;
}

// Liveness check, call with LaunchMutex held. Drops the handle of an
// exited server so the next LaunchServer() spawns a fresh one.
static bool ServerAlive()
{
    if (!ServerProcess)
        return false;
    if (WaitForSingleObject(ServerProcess, 0) == WAIT_TIMEOUT)
        return true;
    CloseHandle(ServerProcess);
    ServerProcess = nullptr;
    ServerPid = 0;
    return false;
}

// True only if parentPid still names the process that originally spawned
// the child. Creation times are compared so a recycled PID (a new process
// created *after* the child) is not mistaken for the original parent.
static bool ParentStillAlive(DWORD parentPid, const FILETIME& childCreation)
{
    if (!parentPid)
        return false;
    HANDLE parent = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, parentPid);
    if (!parent)
        return GetLastError() == ERROR_ACCESS_DENIED; // exists, but locked down
    bool alive = false;
    DWORD exitCode = 0;
    FILETIME creation{}, exit{}, kernel{}, user{};
    if (GetExitCodeProcess(parent, &exitCode) && exitCode == STILL_ACTIVE &&
        GetProcessTimes(parent, &creation, &exit, &kernel, &user))
    {
        alive = CompareFileTime(&creation, &childCreation) <= 0;
    }
    CloseHandle(parent);
    return alive;
}

// One-time sweep of decompiler.exe instances left over from earlier
// sessions, run before the first request goes out (and before the probe
// thread's early spawn). Without this, an orphan from a crashed/killed
// Roblox keeps port 3000 busy forever and the fresh session would talk
// to a server nobody owns.
static void GuardExistingServers()
{
    const std::lock_guard<std::mutex> lock(LaunchMutex);
    if (ExistingGuarded)
        return;
    ExistingGuarded = true;
    HANDLE job = EnsureJob(); // null only if jobs are unavailable; orphans still get killed
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE)
        return;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (Process32FirstW(snapshot, &entry))
    {
        do
        {
            if (_wcsicmp(entry.szExeFile, kExeName) != 0)
                continue;
            if (entry.th32ProcessID == ServerPid)
                continue; // our own managed server, already inside the job
            // AssignProcessToJobObject requires PROCESS_SET_QUOTA and
            // PROCESS_TERMINATE; QUERY_LIMITED_INFORMATION is for times.
            HANDLE process = OpenProcess(PROCESS_SET_QUOTA | PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION,
                                         FALSE, entry.th32ProcessID);
            if (!process)
                continue;
            FILETIME creation{}, exit{}, kernel{}, user{};
            const bool haveTimes = GetProcessTimes(process, &creation, &exit, &kernel, &user) != 0;
            if (haveTimes && !ParentStillAlive(entry.th32ParentProcessID, creation))
            {
                // Orphan of a dead Roblox session: nothing will ever reap
                // it. Kill it so LaunchServer() can spawn a fresh server
                // that is bound to this session's job from birth.
                TerminateProcess(process, 0);
            }
            else if (job)
            {
                // Parent still alive (or unverifiable): adopt the server
                // into our kill-on-close job instead of killing it, so it
                // cannot outlive this session either. Nested jobs (Win8+)
                // allow this even if it already sits in another job.
                AssignProcessToJobObject(job, process);
            }
            CloseHandle(process);
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
}

bool LaunchServer(std::wstring& error)
{
    const std::lock_guard<std::mutex> lock(LaunchMutex);
    const std::wstring path = DecompilerPath();
    if (path.empty())
    {
        error = L"decompiler.exe not found next to Module.dll";
        return false;
    }
    // Replaces the old sticky "Launched" flag: if the server we spawned
    // has exited, fall through and spawn a replacement.
    if (ServerAlive())
        return true;
    HANDLE job = EnsureJob();
    if (!job)
    {
        error = L"could not create kill-on-close job object (" + std::to_wstring(GetLastError()) + L")";
        return false;
    }
    std::wstring command = L"\"" + path + L"\"";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESHOWWINDOW;
    startup.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION process{};
    // CREATE_SUSPENDED: the server must be inside the job before its first
    // instruction runs, so there is no window in which it could escape the
    // kill-on-close guarantee (or spawn children outside the job).
    const BOOL ok = CreateProcessW(path.c_str(), command.data(), nullptr, nullptr, FALSE,
                                   CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP | CREATE_SUSPENDED, nullptr, nullptr,
                                   &startup, &process);
    if (!ok)
    {
        error = L"CreateProcessW failed (" + std::to_wstring(GetLastError()) + L")";
        return false;
    }
    if (!AssignProcessToJobObject(job, process.hProcess))
    {
        const DWORD assignError = GetLastError();
        TerminateProcess(process.hProcess, 0); // never let an unbound server run
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
        error = L"AssignProcessToJobObject failed (" + std::to_wstring(assignError) + L")";
        return false;
    }
    ResumeThread(process.hThread);
    CloseHandle(process.hThread);
    // Keep the process handle for liveness polling; it is closed either by
    // ServerAlive() when the server exits, or by the OS at session end.
    // The job handle stays open: its close at session end kills the server.
    ServerProcess = process.hProcess;
    ServerPid = process.dwProcessId;
    return true;
}

static int RetryAfterSeconds(const cpr::Header& header, int fallback)
{
    const auto it = header.find("Retry-After");
    if (it == header.end())
        return fallback;
    char* end = nullptr;
    const long value = std::strtol(it->second.c_str(), &end, 10);
    if (end == it->second.c_str() || value <= 0)
        return fallback;
    return static_cast<int>(value > 30 ? 30 : value);
}

// One round-trip: spawn/wait for the server if it is down, honour 503
// backpressure, then report the server's answer.
// status: HTTP status, 0 = never reached, -1 = decompiler.exe unusable.
static std::string Send(const std::string& payload, const std::string& scriptName, unsigned encodeKey, int& status,
                        const std::unordered_map<std::string, std::string>& extraHeaders)
{
    status = 0;
    cpr::Header header{
        {"Content-Type", "application/octet-stream"},
        {"X-Encode-Key", std::to_string(encodeKey)},
    };
    if (!scriptName.empty())
        header["X-Script-Name"] = scriptName;
    for (const auto& [name, value] : extraHeaders)
        header[name] = value;
    const std::wstring path = DecompilerPath();
    if (path.empty())
    {
        status = -1;
        return "decompiler.exe not found next to Module.dll";
    }
    // Lifetime guard: once per process, before the first request goes out.
    GuardExistingServers();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(kDeadlineSeconds);
    while (true)
    {
        cpr::Response response =
            cpr::Post(cpr::Url{kRawUrl}, header, cpr::Body{payload}, cpr::Timeout{kRequestTimeoutMs});
        // 0 = libcurl never got a response: the server isn't up (or died);
        // LaunchServer() re-checks liveness and respawns inside the job.
        if (response.status_code == 0)
        {
            std::wstring error;
            if (!LaunchServer(error))
            {
                status = -1;
                return "-- decompiler.exe failed to start";
            }
            if (std::chrono::steady_clock::now() >= deadline)
            {
                status = 0;
                return "-- local decompiler (127.0.0.1:3000) did not answer in time";
            }
            Sleep(30);
            continue;
        }
        if (response.status_code == 503)
        {
            if (std::chrono::steady_clock::now() >= deadline)
            {
                status = 503;
                return response.text;
            }
            Sleep(static_cast<DWORD>(RetryAfterSeconds(response.header, 1)) * 1000);
            continue;
        }
        status = response.status_code;
        return response.text;
    }
}

std::string Request(const std::string& bytecode, const std::string& scriptName, int& status,
                    const std::unordered_map<std::string, std::string>& extraHeaders)
{
    status = 0;
    if (bytecode.empty())
    {
        status = -1;
        return "empty bytecode";
    }
    std::string result;
    int finalStatus = 0;
    bool done = false;
    // First "this isn't parseable Luau bytecode" answer. Kept so a
    // completely hopeless upload still reports why it was rejected.
    std::string shapeError;
    int shapeErrorStatus = 0;
    auto tryVariant = [&](const std::string& payload, unsigned encodeKey)
    {
        if (done)
            return;
        int attemptStatus = 0;
        std::string body = Send(payload, scriptName, encodeKey, attemptStatus, extraHeaders);
        if (attemptStatus == 200)
        {
            done = true;
            finalStatus = 200;
            result = std::move(body);
            return;
        }
        // Wrong header/key shape: the bytes themselves are still worth
        // re-sending as other plausible readings of the same script.
        if (attemptStatus == 400 && body.find("deserialize") != std::string::npos)
        {
            if (shapeError.empty())
            {
                shapeError = std::move(body);
                shapeErrorStatus = attemptStatus;
            }
            return;
        }
        // Anything else (transport failure, 500, unsupported version
        done = true;
        finalStatus = attemptStatus;
        result = std::move(body);
    };
    // 1. as stored by Roblox (opcode-encoded, key 203), then plain.
    tryVariant(bytecode, kEncodeKey);
    tryVariant(bytecode, 1);
    // 2. Byte 0 of a fetched script gets rewritten to the executor's
    // compiler version before it ever reaches us, which desyncs a
    // v10-v14 chunk. Restoring it is a one-byte fix, so sweep every
    // version the server understands until one parses.
    if (!done && !shapeError.empty())
    {
        const unsigned char original = static_cast<unsigned char>(bytecode[0]);
        for (const unsigned encodeKey : {kEncodeKey, 1u})
        {
            for (unsigned char version = kMinVersion; version <= kMaxVersion; ++version)
            {
                if (version == original)
                    continue;
                std::string fixed = bytecode;
                fixed[0] = static_cast<char>(version);
                tryVariant(fixed, encodeKey);
                if (done)
                    break;
            }
            if (done)
                break;
        }
    }
    if (!done)
    {
        finalStatus = shapeErrorStatus;
        result = shapeError;
    }
    status = finalStatus;
    return result;
}
} // namespace Tovek

// Existing functions
int SetIdentity(lua_State* L)
{
    lua_normalisestack(L, 1);
    if (lua_type(L, 1) != LUA_TNUMBER)
        luaL_typeerrorL(L, 1, lua_typename(L, LUA_TNUMBER));
    int identity = (int)lua_tointeger(L, 1);
    task_scheduler::SetThreadCapabilities(L, identity, identity == 8 ? MaxCapabilities : identity);
    return 0;
}
int setthreadidentity(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TNUMBER);
    int identity = (int)lua_tointeger(L, 1);
    if (!L->userdata)
        return 0;
    uint64_t caps = 0xFFFFFFFFFFFFFF00 | Roblox::GetCapabilities(&identity);
    if (identity >= 7)
    {
        caps = MaxCapabilities;
    }
    L->userdata->Identity = identity;
    L->userdata->Capabilities = caps;

    // Myriad calls setthreadidentity from spawned/deferred threads and with
    // extreme values. The TLS identity pointer can be null there; calling
    // the engine getter with null faults the client. Skip the engine write
    // The engine exposes the identity block through a global TLS pointer
    // that is temporarily null on newly spawned threads. Cache the last
    // valid address so identity changes still reach the engine on those
    // threads instead of silently regressing to identity 2.
    static uintptr_t cachedIdentityData = 0;
    uintptr_t identityData = *reinterpret_cast<uintptr_t*>(Offsets::RobloxThread::IdentityPtr);
    if (!identityData)
        identityData = cachedIdentityData;
    if (!identityData)
        return 0;
    cachedIdentityData = identityData;
    const uintptr_t identity_ptr = Roblox::GetIdentityStruct(identityData);
    if (identity_ptr)
    {
        *reinterpret_cast<uint64_t*>(identity_ptr) = identity;
        *reinterpret_cast<uint64_t*>(identity_ptr + Offsets::Capabilities::Capabilities) = caps;
    }
    return 0;
}
int getthreadidentity(lua_State* L)
{
    if (!L->userdata)
    {
        lua_pushinteger(L, 0);
        return 1;
    }
    lua_pushinteger(L, L->userdata->Identity);
    return 1;
}
// Shared executor globals: `_G`, `getgenv()` and the globals injected by
// `make_global` all resolve against `Shared::ExploitThread->gt`. Returning
// the table itself (rather than a proxy wrapper) keeps `_G == getgenv()`
// true and lets `pairs` iterate every global, which is what scripts rely on.
int getgenv(lua_State* L)
{
    lua_State* Owner = Shared::ExploitThread;
    if (Owner && Owner->gt && Owner->global == L->global)
    {
        luaC_threadbarrier(L);
        sethvalue(L, L->top, Owner->gt);
        incr_top(L);
        return 1;
    }

    lua_pushvalue(L, LUA_GLOBALSINDEX);
    return 1;
}
int identifyexecutor(lua_State* L)
{
    lua_pushstring(L, ModuleInfo::ExecutorName);
    lua_pushstring(L, ModuleInfo::Version);
    return 2;
}
int getexecutorname(lua_State* L)
{
    lua_pushstring(L, ModuleInfo::ExecutorName);
    return 1;
}
int GetObjects(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TUSERDATA);
    luaL_checktype(L, 2, LUA_TSTRING);
    lua_getglobal(L, ("game"));
    lua_getfield(L, -1, ("GetService"));
    if (!lua_isfunction(L, -1))
    {
        lua_pop(L, 2);
        luaL_error(L, ("game:GetService is unavailable"));
        return 0;
    }
    lua_pushvalue(L, -2);
    lua_pushstring(L, ("InsertService"));
    if (lua_pcall(L, 2, 1, 0) != LUA_OK)
    {
        const char* err = lua_tostring(L, -1);
        char message[512];
        strncpy_s(message, err ? err : ("failed to get InsertService"), _TRUNCATE);
        luaL_error(L, ("%s"), message);
        return 0;
    }
    lua_remove(L, -2);
    lua_getfield(L, -1, ("LoadLocalAsset"));
    if (!lua_isfunction(L, -1))
    {
        lua_pop(L, 2);
        luaL_error(L, ("InsertService:LoadLocalAsset is unavailable"));
        return 0;
    }
    lua_pushvalue(L, -2);
    lua_pushvalue(L, 2);
    if (lua_pcall(L, 2, 1, NULL) != LUA_OK)
    {
        const char* err = lua_tostring(L, -1);
        char message[512];
        strncpy_s(message, err ? err : ("LoadLocalAsset failed"), _TRUNCATE);
        luaL_error(L, ("%s"), message);
        return 0;
    }
    if (lua_type(L, -1) == LUA_TSTRING)
        luaL_error(L, lua_tostring(L, -1));
    lua_createtable(L, 1, NULL);
    lua_pushvalue(L, -2);
    lua_rawseti(L, -2, 1);
    lua_remove(L, -3);
    lua_remove(L, -2);
    return 1;
}
int setfpscap(lua_State* L)
{
    double fps = luaL_checknumber(L, 1);
    luaL_argcheck(L, std::isfinite(fps) && fps >= 0 && fps <= INT32_MAX, 1, "FPS cap is outside the supported range");

    // This build's native getter reads an int32 flag; zero selects its default.
    __try
    {
        *reinterpret_cast<int32_t*>(Offsets::Flags::TaskSchedulerTargetFps) = static_cast<int32_t>(fps);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        luaL_error(L, "FPS cap storage is unavailable");
    }
    return 0;
}
int getfpscap(lua_State* L)
{
    __try
    {
        const int32_t cap = *reinterpret_cast<int32_t*>(Offsets::Flags::TaskSchedulerTargetFps);
        lua_pushinteger(L, cap > 0 ? cap : 0);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        lua_pushinteger(L, 0);
    }
    return 1;
}

// // The client keeps every flag in the FastFlag list rooted at
// FFlagList::Pointer; each node carries the flag name at +ToFlag and
// the flag value at +ToValue. Names are matched case-sensitively and
// values are read/written in their string form.
namespace FFlagAccess
{
inline bool SafeRead(uintptr_t addr, void* out, size_t size)
{
    if (!addr || !out || !size)
        return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<void*>(addr), &mbi, sizeof(mbi)) == 0)
        return false;
    if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
        return false;
    __try
    {
        memcpy(out, reinterpret_cast<void*>(addr), size);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}
inline bool SafeWrite(uintptr_t addr, const void* in, size_t size)
{
    if (!addr || !in || !size)
        return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<void*>(addr), &mbi, sizeof(mbi)) == 0)
        return false;
    if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
        return false;
    if (!(mbi.Protect & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)))
        return false;
    __try
    {
        memcpy(reinterpret_cast<void*>(addr), in, size);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

// MSVC std::string layout (x64): buf/ptr +16, size +24 capacity.
inline bool ReadStdString(uintptr_t addr, std::string& out)
{
    size_t size = 0, capacity = 0;
    if (!SafeRead(addr + 16, &size, sizeof(size)))
        return false;
    if (!SafeRead(addr + 24, &capacity, sizeof(capacity)))
        return false;
    if (size > 0x10000 || capacity > 0x10000 || size > capacity)
        return false;
    if (capacity < 16)
    // SSO: bytes live inline
    {
        char buffer[17] = {};
        if (!SafeRead(addr, buffer, size ? size : 1))
            return false;
        buffer[size] = '\0';
        out.assign(buffer, size);
        return true;
    }
    uintptr_t ptr = 0;
    if (!SafeRead(addr, &ptr, sizeof(ptr)) || !ptr)
        return false;
    out.resize(size);
    if (size && !SafeRead(ptr, out.data(), size))
        return false;
    return true;
}
inline bool WriteStdString(uintptr_t addr, const std::string& value)
{
    size_t size = 0, capacity = 0;
    if (!SafeRead(addr + 16, &size, sizeof(size)))
        return false;
    if (!SafeRead(addr + 24, &capacity, sizeof(capacity)))
        return false;
    if (value.size() > capacity || capacity > 0x10000)
        return false;

    // can't grow the buffer safely
    if (capacity < 16)
    // SSO
    {
        char buffer[16] = {};
        memcpy(buffer, value.data(), value.size());
        if (!SafeWrite(addr, buffer, 16))
            return false;
        size_t newSize = value.size();
        return SafeWrite(addr + 16, &newSize, sizeof(newSize));
    }
    uintptr_t ptr = 0;
    if (!SafeRead(addr, &ptr, sizeof(ptr)) || !ptr)
        return false;
    if (value.size() && !SafeWrite(ptr, value.data(), value.size()))
        return false;
    char term = '\0';
    SafeWrite(ptr + value.size(), &term, 1);
    const size_t newSize = value.size();
    return SafeWrite(addr + 16, &newSize, sizeof(size_t));
}
inline bool LooksLikeFlagName(const std::string& s)
{
    if (s.size() < 4 || s.size() > 128)
        return false;
    for (char c : s)
    {
        if (!isalnum(static_cast<unsigned char>(c)) && c != '_')
            return false;
    }
    return s[0] != '_' && isalpha(static_cast<unsigned char>(s[0]));
}

// Reads a flag name from a node using either representation
// (std::string at +ToFlag, or a raw const char* there).
inline bool ReadNodeName(uintptr_t node, std::string& out)
{
    for (const uintptr_t offset : {ClientOffsets::Flags::Reg::NodeKey, FFlagOffsets::FFlagList::ToFlag})
    {
        const uintptr_t nameAddr = node + offset;
        if (ReadStdString(nameAddr, out) && LooksLikeFlagName(out))
            return true;
        uintptr_t asCString = 0;
        if (SafeRead(nameAddr, &asCString, sizeof(asCString)) && asCString)
        {
            char buffer[129] = {};
            if (SafeRead(asCString, buffer, 128))
            {
                buffer[128] = '\0';
                out.assign(buffer);
                if (LooksLikeFlagName(out))
                    return true;
            }
        }
    }
    return false;
}
inline uintptr_t FindFlagNodeExact(const std::string& name)
{
    uintptr_t head = 0;
    uintptr_t headAddr = 0;
    uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
    if (!base)
        return 0;
    headAddr = ClientOffsets::Flags::Registry;
    uintptr_t indirectRegistry = 0;
    SafeRead(headAddr, &indirectRegistry, sizeof(indirectRegistry));
    for (uintptr_t registry : {headAddr, indirectRegistry})
    {
        if (!registry || !SafeRead(registry + ClientOffsets::Flags::Reg::ListHead, &head, sizeof(head)) || !head)
            continue;
        uintptr_t node = 0;
        if (!SafeRead(head + ClientOffsets::Flags::Reg::NodeNext, &node, sizeof(node)))
            continue;
        std::string nodeName;
        for (size_t steps = 0; node && node != head && steps < ClientOffsets::Flags::Reg::MaxFlags; ++steps)
        {
            if (ReadNodeName(node, nodeName) && nodeName == name)
                return node;
            uintptr_t next = 0;
            if (!SafeRead(node + ClientOffsets::Flags::Reg::NodeNext, &next, sizeof(next)))
                break;
            if (next == node)
                break;
            node = next;
        }
    }
    return 0;
}

// The registry may be stored directly or behind its singleton pointer.
// Callers sometimes pass prefixed names ("DFIntFoo") when the registry
// stores the bare name ("Foo"), so fall back to stripping known prefixes.
inline uintptr_t FindFlagNode(const std::string& name)
{
    if (uintptr_t exact = FindFlagNodeExact(name))
        return exact;
    static constexpr const char* kPrefixes[] = {"DFFlag",  "FFlag",  "DFInt", "FInt",    "DFString",
                                                "FString", "SFFlag", "SFInt", "SFString"};
    for (const char* prefix : kPrefixes)
    {
        const size_t len = strlen(prefix);
        if (name.size() > len && name.compare(0, len, prefix) == 0)
        {
            if (uintptr_t stripped = FindFlagNodeExact(name.substr(len)))
                return stripped;
        }
    }
    return 0;
}
inline uintptr_t ValueAddr(uintptr_t node)
{
    uintptr_t entry = 0;
    uintptr_t storage = 0;
    if (!node || !SafeRead(node + ClientOffsets::Flags::Reg::NodeEntry, &entry, sizeof(entry)) || !entry ||
        !SafeRead(entry + ClientOffsets::Flags::Reg::EntryStorage, &storage, sizeof(storage)))
        return 0;
    return storage;
}
enum class FlagKind
{
    Unknown,
    Boolean,
    Integer,
    String
};
inline FlagKind GetFlagKind(uintptr_t node)
{
    uintptr_t entry = 0;
    uintptr_t vtable = 0;
    if (!SafeRead(node + ClientOffsets::Flags::Reg::NodeEntry, &entry, sizeof(entry)) || !entry ||
        !SafeRead(entry, &vtable, sizeof(vtable)))
        return FlagKind::Unknown;
    if (vtable == ClientOffsets::Flags::ValueGetSetBoolVftable ||
        vtable == ClientOffsets::Flags::ValueGetSetDynamicBoolVftable)
        return FlagKind::Boolean;
    if (vtable == ClientOffsets::Flags::ValueGetSetIntVftable ||
        vtable == ClientOffsets::Flags::ValueGetSetDynamicIntVftable)
        return FlagKind::Integer;
    if (vtable == ClientOffsets::Flags::ValueGetSetStringVftable)
        return FlagKind::String;
    return FlagKind::Unknown;
}

// Registry vtables identify storage types independently of name prefixes.
inline bool ReadValueAsString(uintptr_t node, const std::string& name, std::string& out)
{
    const uintptr_t valueAddr = ValueAddr(node);
    if (!valueAddr)
        return false;
    const FlagKind kind = GetFlagKind(node);
    const bool boolFlag = kind == FlagKind::Boolean;
    const bool intFlag = kind == FlagKind::Integer;

    // std::string header can false-positive on small values
    if (boolFlag)
    {
        unsigned char b = 0;
        if (SafeRead(valueAddr, &b, sizeof(b)))
        {
            out = b ? "true" : "false";
            return true;
        }
        return false;
    }
    if (intFlag)
    {
        int32_t v = 0;
        if (SafeRead(valueAddr, &v, sizeof(v)))
        {
            out = std::to_string(v);
            return true;
        }
        return false;
    }

    // FString / string-form registry entries
    if (kind == FlagKind::String && ReadStdString(valueAddr, out))
        return true;
    return false;
}
inline bool WriteValueFromString(uintptr_t node, const std::string& name, const std::string& value)
{
    const uintptr_t valueAddr = ValueAddr(node);
    if (!valueAddr)
        return false;
    const FlagKind kind = GetFlagKind(node);
    const bool boolFlag = kind == FlagKind::Boolean;
    const bool intFlag = kind == FlagKind::Integer;
    if (boolFlag)
    {
        if (_stricmp(value.c_str(), "true") != 0 && _stricmp(value.c_str(), "false") != 0 && value != "0" &&
            value != "1")
            return false;
        unsigned char b = (_stricmp(value.c_str(), "true") == 0 || value == "1") ? 1 : 0;
        return SafeWrite(valueAddr, &b, sizeof(b));
    }
    if (intFlag)
    {
        char* end = nullptr;
        errno = 0;
        long long parsed = _strtoi64(value.c_str(), &end, 10);
        if (errno == ERANGE || end == value.c_str() || end != value.c_str() + value.size() || parsed < INT32_MIN ||
            parsed > INT32_MAX)
            return false;
        int32_t v32 = static_cast<int32_t>(parsed);
        return SafeWrite(valueAddr, &v32, sizeof(v32));
    }

    // FString / string-form entries: write through the existing
    return kind == FlagKind::String && WriteStdString(valueAddr, value);
}

} // namespace FFlagAccess
namespace FFlagAccess
{
struct DirectFFlag
{
    const char* name;
    bool isBool;
    uintptr_t addr;
};
inline const DirectFFlag* FindDirectFFlag(const std::string& rawName)
{
    std::string stripped = rawName;
    static constexpr const char* kPrefixes[] = {"DFFlag",  "FFlag",  "DFInt", "FInt",    "DFString",
                                                "FString", "SFFlag", "SFInt", "SFString"};
    for (const char* prefix : kPrefixes)
    {
        const size_t len = strlen(prefix);
        if (stripped.size() > len && stripped.compare(0, len, prefix) == 0)
        {
            stripped = stripped.substr(len);
            break;
        }
    }
    static const DirectFFlag kDirectFlags[] = {
        {"S2PhysicsSenderRate", false, FFlagOffsets::FFlags::S2PhysicsSenderRate},
        {"FallHeightToggle", true, FFlagOffsets::FFlags::FallHeightToggle},
        {"TaskSchedulerTargetFps", false, FFlagOffsets::FFlags::TaskSchedulerTargetFps},
    };
    for (const auto& entry : kDirectFlags)
    {
        if (stripped == entry.name)
            return &entry;
    }
    return nullptr;
}

} // namespace FFlagAccess
int setfflag(lua_State* L)
{
    const char* name = luaL_checkstring(L, 1);
    const char* value = lua_isboolean(L, 2) ? (lua_toboolean(L, 2) ? "true" : "false") : luaL_checkstring(L, 2);
    const uintptr_t node = FFlagAccess::FindFlagNode(name);
    if (!node || FFlagAccess::GetFlagKind(node) == FFlagAccess::FlagKind::Unknown)
    {
        if (const auto* direct = FFlagAccess::FindDirectFFlag(name))
        {
            if (direct->isBool)
            {
                if (_stricmp(value, "true") != 0 && _stricmp(value, "false") != 0 && strcmp(value, "0") != 0 &&
                    strcmp(value, "1") != 0)
                {
                    lua_pushboolean(L, 0);
                    return 1;
                }
                const unsigned char b = (_stricmp(value, "true") == 0 || strcmp(value, "1") == 0) ? 1 : 0;
                lua_pushboolean(L, FFlagAccess::SafeWrite(direct->addr, &b, sizeof(b)) ? 1 : 0);
                return 1;
            }
            char* end = nullptr;
            errno = 0;
            const long long parsed = _strtoi64(value, &end, 10);
            if (errno == ERANGE || end == value || *end != '\0' || parsed < INT32_MIN || parsed > INT32_MAX)
            {
                lua_pushboolean(L, 0);
                return 1;
            }
            const int32_t v32 = static_cast<int32_t>(parsed);
            lua_pushboolean(L, FFlagAccess::SafeWrite(direct->addr, &v32, sizeof(v32)) ? 1 : 0);
            return 1;
        }
        if (!node)
        {
            lua_pushboolean(L, 0);
            return 1;
        }
    }
    lua_pushboolean(L, FFlagAccess::WriteValueFromString(node, name, value) ? 1 : 0);
    return 1;
}
int getfflag(lua_State* L)
{
    const char* name = luaL_checkstring(L, 1);
    const uintptr_t node = FFlagAccess::FindFlagNode(name);
    if (!node || FFlagAccess::GetFlagKind(node) == FFlagAccess::FlagKind::Unknown)
    {
        if (const auto* direct = FFlagAccess::FindDirectFFlag(name))
        {
            if (direct->isBool)
            {
                unsigned char b = 0;
                if (!FFlagAccess::SafeRead(direct->addr, &b, sizeof(b)))
                {
                    lua_pushnil(L);
                    return 1;
                }
                lua_pushstring(L, b ? "true" : "false");
                return 1;
            }
            int32_t v32 = 0;
            if (!FFlagAccess::SafeRead(direct->addr, &v32, sizeof(v32)))
            {
                lua_pushnil(L);
                return 1;
            }
            const std::string out = std::to_string(v32);
            lua_pushlstring(L, out.data(), out.size());
            return 1;
        }
        if (!node)
        {
            lua_pushnil(L);
            return 1;
        }
    }
    std::string value;
    if (!FFlagAccess::ReadValueAsString(node, name, value))
    {
        lua_pushnil(L);
        return 1;
    }
    lua_pushlstring(L, value.data(), value.size());
    return 1;
}
int getfflagtype(lua_State* L)
{
    const char* name = luaL_checkstring(L, 1);
    const uintptr_t node = FFlagAccess::FindFlagNode(name);
    if (!node || FFlagAccess::GetFlagKind(node) == FFlagAccess::FlagKind::Unknown)
    {
        if (const auto* direct = FFlagAccess::FindDirectFFlag(name))
        {
            lua_pushstring(L, direct->isBool ? "bool" : "int");
            return 1;
        }
        lua_pushstring(L, "unknown");
        return 1;
    }
    switch (FFlagAccess::GetFlagKind(node))
    {
    case FFlagAccess::FlagKind::Boolean:
        lua_pushstring(L, "bool");
        return 1;
    case FFlagAccess::FlagKind::Integer:
        lua_pushstring(L, "int");
        return 1;
    case FFlagAccess::FlagKind::String:
        lua_pushstring(L, "string");
        return 1;
    default:
        lua_pushstring(L, "unknown");
        return 1;
    }
}
int getexecutorversion(lua_State* L)
{
    lua_pushstring(L, ModuleInfo::Version);
    return 1;
}
int get_process_identifier(lua_State* L)
{
    lua_pushinteger(L, static_cast<int>(GetCurrentProcessId()));
    return 1;
}
int getobjects(lua_State* L)
{
    if (lua_type(L, 1) == LUA_TNUMBER)
    {
        const std::string url = "rbxassetid://" + std::to_string(static_cast<long long>(lua_tonumber(L, 1)));
        lua_pushlstring(L, url.data(), url.size());
        lua_replace(L, 1);
    }
    if (lua_type(L, 1) == LUA_TSTRING)
    {
        lua_getglobal(L, "game");
        lua_insert(L, 1);
    }
    return GetObjects(L);
}
int queueonteleport(lua_State* L)
{
    size_t length = 0;
    const char* code = luaL_checklstring(L, 1, &length);
    std::lock_guard<std::mutex> lock(Shared::TeleportQueueMutex);
    Shared::TeleportQueue.emplace_back(code, length);
    return 0;
}
int clearteleportqueue(lua_State*)
{
    std::lock_guard<std::mutex> lock(Shared::TeleportQueueMutex);
    Shared::TeleportQueue.clear();
    return 0;
}
int gethui(lua_State* L)
{
    static int hiddenGuiRef = LUA_NOREF;
    static uint64_t hiddenGuiGeneration = 0;

    const uint64_t generation = Shared::StateGeneration.load();
    if (hiddenGuiGeneration != generation)
    {
        hiddenGuiRef = LUA_NOREF;
        hiddenGuiGeneration = generation;
        Shared::HiddenGuiPtr.store(0, std::memory_order_release);
        Shared::HiddenGuiRef.store(LUA_NOREF, std::memory_order_release);
    }

    if (hiddenGuiRef != LUA_NOREF)
    {
        lua_getref(L, hiddenGuiRef);
        if (lua_isuserdata(L, -1))
        {
            lua_getfield(L, -1, ("Parent"));
            const bool stillParented = !lua_isnil(L, -1);
            lua_pop(L, 1);
            if (stillParented)
                return 1;
        }
        lua_pop(L, 1);
        lua_unref(L, hiddenGuiRef);
        hiddenGuiRef = LUA_NOREF;
        Shared::HiddenGuiPtr.store(0, std::memory_order_release);
        Shared::HiddenGuiRef.store(LUA_NOREF, std::memory_order_release);
    }

    lua_settop(L, 0);
    lua_getglobal(L, ("Instance"));
    lua_getfield(L, -1, ("new"));
    lua_pushstring(L, ("ScreenGui"));
    if (lua_pcall(L, 1, 1, 0) != LUA_OK || !lua_isuserdata(L, -1))
    {
        lua_settop(L, 0);
        lua_pushnil(L);
        return 1;
    }
    const int guiIdx = lua_gettop(L);

    lua_pushstring(L, ModuleInfo::HiddenGuiName);
    lua_setfield(L, guiIdx, ("Name"));

    lua_getglobal(L, ("game"));
    lua_getfield(L, -1, ("GetService"));
    lua_pushvalue(L, -2);
    lua_pushstring(L, ("CoreGui"));
    if (lua_pcall(L, 2, 1, 0) == LUA_OK && lua_isuserdata(L, -1))
    {
        lua_setfield(L, guiIdx, ("Parent"));
    }
    else
    {
        lua_pop(L, 1);
    }
    lua_pop(L, 1); // game

    if (lua_isuserdata(L, guiIdx))
        Shared::HiddenGuiPtr.store(*static_cast<uintptr_t*>(lua_touserdata(L, guiIdx)), std::memory_order_release);

    lua_pushvalue(L, guiIdx);
    hiddenGuiRef = lua_ref(L, -1);
    Shared::HiddenGuiRef.store(hiddenGuiRef, std::memory_order_release);
    lua_pop(L, 1);

    lua_settop(L, guiIdx);
    return 1;
}

// Full in-game path of an Instance, used as X-Script-Name so the chunk is
// named after the script instead of an anonymous buffer.
static bool GetInstancePath(lua_State* L, int index, std::string& out)
{
    index = lua_absindex(L, index);
    lua_getfield(L, index, ("GetFullName"));
    if (!lua_isfunction(L, -1))
    {
        lua_pop(L, 1);
        return false;
    }
    lua_pushvalue(L, index);
    if (lua_pcall(L, 1, 1, 0) != LUA_OK || !lua_isstring(L, -1))
    {
        lua_pop(L, 1);
        return false;
    }
    const char* value = lua_tostring(L, -1);
    out = value ? value : "";
    lua_pop(L, 1);
    return !out.empty();
}

// Reads the bytecode straight off the Instance, exactly as Roblox stores
// it. getscriptbytecode() is deliberately not used: it rewrites byte 0 to
// the executor's compiler version before handing the script over, which
// desynchronises a v10-v14 game chunk and leaves nothing parseable.
static bool BytecodeFromInstance(lua_State* L, int index, std::string& out, std::string& error)
{
    std::string className;
    if (!Script::GetInstanceClassName(L, index, className) || !Script::IsScriptClass(className))
    {
        error = "LocalScript, ModuleScript or Script expected";
        return false;
    }
    void** userdata = static_cast<void**>(lua_touserdata(L, index));
    if (!userdata || !*userdata)
    {
        error = "invalid instance";
        return false;
    }
    const std::uintptr_t script = reinterpret_cast<std::uintptr_t>(*userdata);
    bool read = false;
    try
    {
        read = Script::FetchBytecode(script, className == "ModuleScript", out);
    }
    catch (...)
    {
        read = false;
    }
    if (!read || out.empty())
    {
        out.clear();
        error = "could not read script bytecode";
        return false;
    }
    return true;
}
int decompile(lua_State* L)
{
    if (!lua_isuserdata(L, 1) && lua_type(L, 1) != LUA_TSTRING)
        luaL_typeerrorL(L, 1, ("Instance or bytecode string"));
    auto start = std::chrono::steady_clock::now();
    std::string bytecode;
    std::string scriptName;
    std::string readError;
    if (lua_isuserdata(L, 1))
    {
        if (!BytecodeFromInstance(L, 1, bytecode, readError))
        {
            lua_pushlstring(L, readError.c_str(), readError.size());
            return 1;
        }
        if (lua_type(L, 2) == LUA_TSTRING)
            scriptName = lua_tostring(L, 2);
        else
            GetInstancePath(L, 1, scriptName);
    }
    else
    {
        size_t length = 0;
        const char* data = luaL_checklstring(L, 1, &length);
        bytecode.assign(data, length);
        if (lua_type(L, 2) == LUA_TSTRING)
            scriptName = lua_tostring(L, 2);
    }
    if (lua_isyieldable(L))
    {
        return Yielding::YieldExecution(
            L,
            [bytecode = std::move(bytecode), scriptName = std::move(scriptName),
             start]() -> std::function<int(lua_State*)>
            {
                int status = 0;
                std::string source = Tovek::Request(bytecode, scriptName, status);
                double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
                std::string output;
                if (status == 200)
                {
                    char header[96];
                    std::snprintf(header, sizeof(header), "-- Decompiled by Orion in %.1fs\n\n", elapsed);
                    output = std::string(header) + source;
                }
                else
                {
                    output = "-- decompile failed";
                    if (status > 0)
                        output += " (HTTP " + std::to_string(status) + ")";
                    output += ": " + source;
                }
                return [out = std::move(output)](lua_State* rL) -> int
                {
                    lua_pushlstring(rL, out.c_str(), out.size());
                    return 1;
                };
            });
    }

    int status = 0;
    std::string source = Tovek::Request(bytecode, scriptName, status);
    double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    if (status == 200)
    {
        char header[96];
        std::snprintf(header, sizeof(header), "-- Decompiled by Orion in %.1fs\n\n", elapsed);
        std::string result = std::string(header) + source;
        lua_pushlstring(L, result.c_str(), result.size());
        return 1;
    }
    std::string message = "-- decompile failed";
    if (status > 0)
        message += " (HTTP " + std::to_string(status) + ")";
    message += ": " + source;
    lua_pushlstring(L, message.c_str(), message.size());
    return 1;
}
static std::string escape_string(const char* s)
{
    if (!s)
        return "";
    std::string result;
    for (const char* p = s; *p; ++p)
    {
        switch (*p)
        {
        case '\\':
            result += "\\\\";
            break;
        case '"':
            result += "\\\"";
            break;
        case '\n':
            result += "\\n";
            break;
        case '\r':
            result += "\\r";
            break;
        case '\t':
            result += "\\t";
            break;
        default:
            result += *p;
            break;
        }
    }
    return result;
}
struct SaveOptions
{
    bool noscripts = false;
    bool ignoreArchivable = false;
    bool saveNilInstances = false;
    bool copyToClipboard = false;
    bool savePlayers = false;
    bool savePlayerCharacters = false;
    bool decompileScripts = false;
    int decompileLimit = 32;
    int decompiled = 0;
    bool openFolderAfterSave = false;
    bool progressWindow = true;
    int chunkStartMs = 10;
    int chunkStepMs = 2;
    int chunkMaxMs = 56;
    int instanceTimeoutMs = 1000;
    bool skipDerivedProps = true;
    bool skipPartNoise = true;
    bool skipLegacyNoise = true;
    bool skipUiNoise = true;
    bool skipVisualExtras = false;
    std::unordered_map<std::string, std::string> decompilerHeaders;
    std::unordered_set<uintptr_t> playerCharacters;
    std::unordered_set<std::string> ignoreList;
    std::unordered_set<std::string> ignoreClasses;
    std::unordered_set<std::string> extraSkipProps;
    uint64_t referent_counter = 0;
    long long savedInstances = 0;
};
// Per-thread: actor states can serialise concurrently with the main state.
static thread_local SaveOptions g_save;

static void apply_saveinstance_defaults(const SaveInstanceSettings::Config& cfg)
{
    g_save.noscripts = cfg.noscripts;
    g_save.ignoreArchivable = cfg.ignoreArchivable;
    g_save.saveNilInstances = cfg.saveNilInstances;
    g_save.copyToClipboard = cfg.copyToClipboard;
    g_save.savePlayers = cfg.savePlayers;
    g_save.savePlayerCharacters = cfg.savePlayerCharacters;
    g_save.decompileScripts = cfg.decompileScripts;
    g_save.decompileLimit = cfg.decompileLimit;
    g_save.openFolderAfterSave = cfg.openFolderAfterSave;
    g_save.progressWindow = cfg.showProgressWindow;
    g_save.chunkStartMs = cfg.chunkStartMs;
    g_save.chunkStepMs = cfg.chunkStepMs;
    g_save.chunkMaxMs = cfg.chunkMaxMs;
    g_save.instanceTimeoutMs = cfg.instanceTimeoutMs;
    g_save.skipDerivedProps = cfg.skipDerivedProps;
    g_save.skipPartNoise = cfg.skipPartNoise;
    g_save.skipLegacyNoise = cfg.skipLegacyNoise;
    g_save.skipUiNoise = cfg.skipUiNoise;
    g_save.skipVisualExtras = cfg.skipVisualExtras;
    g_save.ignoreList = SaveInstanceSettings::SplitListSet(cfg.ignoreNames);
    g_save.ignoreClasses = SaveInstanceSettings::SplitListSet(cfg.ignoreClasses);
    g_save.extraSkipProps = SaveInstanceSettings::SplitListSet(cfg.skipProperties);
    g_save.decompilerHeaders.clear();
    if (!cfg.decompilerFlags.empty())
        g_save.decompilerHeaders["x-decompile-flags"] = cfg.decompilerFlags;
}

static void serialize_instance(lua_State* L, int instanceIdx, int depth, std::string& out)
{
    instanceIdx = lua_absindex(L, instanceIdx);
    if (!lua_isuserdata(L, instanceIdx))
        return;
    lua_getfield(L, instanceIdx, "ClassName");
    const char* className = lua_isstring(L, -1) ? lua_tostring(L, -1) : nullptr;
    if (!className)
    {
        lua_pop(L, 1);
        return;
    }
    std::string cn(className);
    lua_pop(L, 1);
    if (g_save.noscripts && cn.find("Script") != std::string::npos)
        return;
    if (!g_save.ignoreClasses.empty() && g_save.ignoreClasses.count(cn))
        return;
    lua_getfield(L, instanceIdx, "Name");
    const char* instName = lua_isstring(L, -1) ? lua_tostring(L, -1) : "";
    std::string nameStr = escape_string(instName);
    const std::string rawName(instName ? instName : "");
    lua_pop(L, 1);
    if (!g_save.ignoreList.empty() && g_save.ignoreList.count(rawName))
        return;
    if (!g_save.savePlayerCharacters && !g_save.playerCharacters.empty())
    {
        const uintptr_t self = *reinterpret_cast<uintptr_t*>(lua_touserdata(L, instanceIdx));
        if (self && g_save.playerCharacters.count(self))
            return;
    }
    if (g_save.ignoreArchivable)
    {
        lua_getfield(L, instanceIdx, "Archivable");
        const bool archivable = lua_isnil(L, -1) ? true : (lua_toboolean(L, -1) != 0);
        lua_pop(L, 1);
        if (!archivable)
            return;
    }

    std::string indent(depth * 4, ' ');
    std::string varName = "inst_" + std::to_string(reinterpret_cast<uintptr_t>(lua_touserdata(L, instanceIdx)));
    out.append(indent).append("local ").append(varName).append(" = Instance.new(\"").append(cn).append("\")\n");
    out.append(indent).append(varName).append(".Name = \"").append(nameStr).append("\"\n");

    if (g_save.decompileScripts && cn.find("Script") != std::string::npos)
    {
        if (g_save.decompileLimit <= 0 || g_save.decompiled >= g_save.decompileLimit)
        {
            out.append(indent).append("-- decompile limit reached\n");
        }
        else
        {
            std::string bytecode;
            std::string readError;
            if (BytecodeFromInstance(L, instanceIdx, bytecode, readError) && !bytecode.empty())
            {
                int status = 0;
                std::string source = Tovek::Request(bytecode, rawName, status, g_save.decompilerHeaders);
                ++g_save.decompiled;
                if (status == 200)
                {
                    int level = 0;
                    while (source.find("]" + std::string(level, '=') + "]") != std::string::npos)
                        ++level;
                    const std::string eq(level, '=');
                    out.append(indent).append(varName).append(".Source = [").append(eq).append("[\n");
                    out.append(source);
                    out.append("\n").append(indent).append("]").append(eq).append("]\n");
                }
                else
                {
                    out.append(indent)
                        .append("-- decompile failed (status ")
                        .append(std::to_string(status))
                        .append("): ")
                        .append(escape_string(source.c_str()))
                        .append("\n");
                }
            }
            else if (!readError.empty())
            {
                out.append(indent)
                    .append("-- decompile skipped: ")
                    .append(escape_string(readError.c_str()))
                    .append("\n");
            }
        }
    }

    if (cn == "Part" || cn == "MeshPart" || cn == "UnionOperation" || cn == "SpawnLocation" || cn == "WedgePart" ||
        cn == "CornerWedgePart")
    {
        lua_getfield(L, instanceIdx, "Position");
        if (lua_istable(L, -1))
        {
            lua_getfield(L, -1, "X");
            double px = lua_tonumber(L, -1);
            lua_pop(L, 1);
            lua_getfield(L, -1, "Y");
            double py = lua_tonumber(L, -1);
            lua_pop(L, 1);
            lua_getfield(L, -1, "Z");
            double pz = lua_tonumber(L, -1);
            lua_pop(L, 1);
            lua_pop(L, 1);
            char buf[256];
            snprintf(buf, sizeof(buf), "%s%s.Position = Vector3.new(%g, %g, %g)\n", indent.c_str(), varName.c_str(), px,
                     py, pz);
            out += buf;
        }
        else
        {
            lua_pop(L, 1);
        }
        lua_getfield(L, instanceIdx, "Size");
        if (lua_istable(L, -1))
        {
            lua_getfield(L, -1, "X");
            double sx = lua_tonumber(L, -1);
            lua_pop(L, 1);
            lua_getfield(L, -1, "Y");
            double sy = lua_tonumber(L, -1);
            lua_pop(L, 1);
            lua_getfield(L, -1, "Z");
            double sz = lua_tonumber(L, -1);
            lua_pop(L, 1);
            lua_pop(L, 1);
            char buf[256];
            snprintf(buf, sizeof(buf), "%s%s.Size = Vector3.new(%g, %g, %g)\n", indent.c_str(), varName.c_str(), sx, sy,
                     sz);
            out += buf;
        }
        else
        {
            lua_pop(L, 1);
        }
        lua_getfield(L, instanceIdx, "BrickColor");
        if (!lua_isnil(L, -1) && !lua_isnone(L, -1))
        {
            lua_getfield(L, -1, "Name");
            const char* bc = lua_isstring(L, -1) ? lua_tostring(L, -1) : nullptr;
            lua_pop(L, 1);
            lua_pop(L, 1);
            if (bc)
            {
                out.append(indent).append(varName).append(".BrickColor = BrickColor.new(\"").append(bc).append("\")\n");
            }
        }
        else
        {
            lua_pop(L, 1);
        }
        lua_getfield(L, instanceIdx, "Anchored");
        if (!lua_isnil(L, -1))
        {
            out.append(indent)
                .append(varName)
                .append(".Anchored = ")
                .append(lua_toboolean(L, -1) ? "true\n" : "false\n");
        }
        lua_pop(L, 1);
    }
    out += '\n';
}
static void serialize_children(lua_State* L, int instanceIdx, int getChildrenIdx, int depth, std::string& out)
{
    lua_pushvalue(L, getChildrenIdx);
    lua_pushvalue(L, instanceIdx);
    if (lua_pcall(L, 1, 1, 0) != LUA_OK)
    {
        lua_pop(L, 1);
        return;
    }
    if (!lua_istable(L, -1))
    {
        lua_pop(L, 1);
        return;
    }
    int tableIdx = lua_gettop(L);
    int len = (int)lua_objlen(L, tableIdx);
    for (int i = 1; i <= len; ++i)
    {
        lua_rawgeti(L, tableIdx, i);
        if (lua_isuserdata(L, -1))
        {
            if (depth == 1)
            {
                lua_getfield(L, -1, "ClassName");
                const char* cls = lua_isstring(L, -1) ? lua_tostring(L, -1) : nullptr;
                bool skipService = cls && (strcmp(cls, "CoreGui") == 0 || strcmp(cls, "CorePackages") == 0);
                if (cls && strcmp(cls, "Players") == 0 && !g_save.savePlayers)
                    skipService = true;
                lua_pop(L, 1);
                if (skipService)
                {
                    lua_pop(L, 1);
                    continue;
                }
            }
            const int childIdx = lua_gettop(L);
            serialize_instance(L, childIdx, depth, out);
            serialize_children(L, childIdx, getChildrenIdx, depth + 1, out);
        }
        lua_pop(L, 1);
    }
    lua_pop(L, 1);
}
static void read_save_options(lua_State* L, int optIdx, std::string& savePath)
{
    auto readPath = [&](const char* field)
    {
        lua_getfield(L, optIdx, field);
        if (lua_isstring(L, -1) && savePath.empty())
            savePath = lua_tostring(L, -1);
        lua_pop(L, 1);
    };
    readPath("FileName");
    readPath("FilePath");
    // Only fields explicitly present in the Lua option table override the
    // defaults loaded from the internal UI config (saveinstance.json).
    auto readBoolOverride = [&](const char* field, bool& target)
    {
        lua_getfield(L, optIdx, field);
        if (!lua_isnil(L, -1))
            target = lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);
    };
    readBoolOverride("noscripts", g_save.noscripts);
    readBoolOverride("IgnoreArchivable", g_save.ignoreArchivable);
    readBoolOverride("SaveNilInstances", g_save.saveNilInstances);
    readBoolOverride("CopyToClipboard", g_save.copyToClipboard);
    readBoolOverride("SavePlayers", g_save.savePlayers);
    readBoolOverride("SavePlayerCharacters", g_save.savePlayerCharacters);
    // DisableCompression is accepted but has no effect: this serializer
    // always emits uncompressed text, so both values behave the same.
    lua_getfield(L, optIdx, "DisableCompression");
    lua_pop(L, 1);
    // Tovek::Request is synchronous (blocking local decompiler call), so it is
    // safe inside the serializer's C call; the per-script count is bounded.
    readBoolOverride("DecompileScripts", g_save.decompileScripts);
    lua_getfield(L, optIdx, "DecompileLimit");
    if (lua_isnumber(L, -1))
        g_save.decompileLimit = std::clamp(static_cast<int>(lua_tonumber(L, -1)), 0, 1000);
    lua_pop(L, 1);
    g_save.decompiled = 0;
    if (g_save.decompileScripts)
    {
        // The local decompiler reads x-decompile-flags and x-dont-reuse-var;
        // recognised option keys are forwarded as those headers, anything
        // else is named in the log instead of being dropped silently.
        lua_getfield(L, optIdx, "DecompilerOptions");
        if (lua_istable(L, -1))
        {
            std::string unknown;
            lua_pushnil(L);
            while (lua_next(L, -2) != 0)
            {
                if (lua_type(L, -2) == LUA_TSTRING)
                {
                    const std::string key = lua_tostring(L, -2);
                    if (lua_type(L, -1) == LUA_TSTRING || lua_type(L, -1) == LUA_TNUMBER)
                    {
                        const std::string value = lua_tostring(L, -1);
                        if (key == "Flags" || key == "DecompileFlags" || key == "decompile_flags")
                            g_save.decompilerHeaders["x-decompile-flags"] = value;
                        else if (key == "DontReuseVar" || key == "dontReuseVar" || key == "dont_reuse_var" ||
                                 key == "NoReuseVar")
                            g_save.decompilerHeaders["x-dont-reuse-var"] = value;
                        else
                            unknown += (unknown.empty() ? "" : ",") + key;
                    }
                    else
                        unknown += (unknown.empty() ? "" : ",") + key;
                }
                lua_pop(L, 1);
            }
            if (!unknown.empty())
                LOGF("Misc", "saveplace: DecompilerOptions keys not forwarded: %s", unknown.c_str());
        }
        lua_pop(L, 1);
    }
    else
    {
        // Keep the stack balanced without reading DecompilerOptions.
        lua_getfield(L, optIdx, "DecompilerOptions");
        lua_pop(L, 1);
    }
    auto readStringList = [&](const char* field, std::unordered_set<std::string>& target)
    {
        lua_getfield(L, optIdx, field);
        if (lua_istable(L, -1))
        {
            target.clear();
            const int n = (int)lua_objlen(L, -1);
            for (int i = 1; i <= n && i <= 4096; ++i)
            {
                lua_rawgeti(L, -1, i);
                if (lua_isstring(L, -1))
                    target.insert(lua_tostring(L, -1));
                lua_pop(L, 1);
            }
        }
        lua_pop(L, 1);
    };
    readStringList("IgnoreList", g_save.ignoreList);
    readStringList("IgnoreClasses", g_save.ignoreClasses);
}

static bool set_clipboard_text(const std::string& utf8)
{
    const int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, nullptr, 0);
    if (wlen <= 0)
        return false;
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, static_cast<SIZE_T>(wlen) * sizeof(wchar_t));
    if (!mem)
        return false;
    wchar_t* dst = static_cast<wchar_t*>(GlobalLock(mem));
    if (!dst)
    {
        GlobalFree(mem);
        return false;
    }
    MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, dst, wlen);
    GlobalUnlock(mem);
    if (!OpenClipboard(nullptr))
    {
        GlobalFree(mem);
        return false;
    }
    EmptyClipboard();
    if (!SetClipboardData(CF_UNICODETEXT, mem))
    {
        CloseClipboard();
        GlobalFree(mem);
        return false;
    }
    CloseClipboard();
    return true;
}

#include "rbxl_serializer.inl"

static bool rbxl_resolve_save_target(std::string& relativePath, std::wstring& outFullPath, bool uniqueNames)
{
    outFullPath.clear();
    wchar_t fileName[MAX_PATH] = {};
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, relativePath.c_str(), -1, fileName, MAX_PATH) <= 0)
        return false;
    for (wchar_t* p = fileName; *p; ++p)
        if (*p == L'/')
            *p = L'\\';
    wchar_t baseDir[MAX_PATH] = {};
    if (!Shared::workspace_folder.empty())
        wcscpy_s(baseDir, MAX_PATH, Shared::workspace_folder.wstring().c_str());
    else
        SHGetFolderPathW(NULL, CSIDL_DESKTOP, NULL, 0, baseDir);
    wchar_t baseFull[MAX_PATH] = {};
    if (GetFullPathNameW(baseDir, MAX_PATH, baseFull, nullptr) == 0)
        return false;
    wchar_t combined[MAX_PATH] = {};
    swprintf_s(combined, L"%s\\%s", baseFull, fileName);
    wchar_t fullPathBuf[MAX_PATH] = {};
    if (GetFullPathNameW(combined, MAX_PATH, fullPathBuf, nullptr) == 0)
        return false;
    // Keep saves inside the workspace: reject "..\\name" and absolute paths.
    const size_t baseLen = wcslen(baseFull);
    if (_wcsnicmp(fullPathBuf, baseFull, baseLen) != 0 || fullPathBuf[baseLen] != L'\\')
        return false;
    std::wstring fullPath(fullPathBuf);
    if (uniqueNames)
    {
        auto exists = [](const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; };
        if (exists(fullPath))
        {
            const size_t slash = fullPath.find_last_of(L"\\/");
            const size_t dot = fullPath.find_last_of(L'.');
            const bool hasExt = dot != std::wstring::npos && (slash == std::wstring::npos || dot > slash);
            const std::wstring stem = hasExt ? fullPath.substr(0, dot) : fullPath;
            const std::wstring ext = hasExt ? fullPath.substr(dot) : L"";
            std::string relStem = relativePath;
            std::string relExt;
            const size_t rslash = relStem.find_last_of("/\\");
            const size_t rdot = relStem.find_last_of('.');
            if (rdot != std::string::npos && (rslash == std::string::npos || rdot > rslash))
            {
                relExt = relStem.substr(rdot);
                relStem.resize(rdot);
            }
            for (int i = 2; i < 10000; ++i)
            {
                const std::wstring candidate = stem + L"_" + std::to_wstring(i) + ext;
                if (!exists(candidate))
                {
                    fullPath = candidate;
                    relativePath = relStem + "_" + std::to_string(i) + relExt;
                    break;
                }
            }
        }
    }
    outFullPath = fullPath;
    return true;
}

static std::string sanitize_file_stem(const std::string& raw)
{
    std::string sanitized;
    sanitized.reserve(raw.size());
    for (char rawChar : raw)
    {
        const unsigned char ch = static_cast<unsigned char>(rawChar);
        const bool bad = ch < 0x20 || ch == 0x7F || ch == '<' || ch == '>' || ch == ':' || ch == '"' || ch == '/' ||
                         ch == '\\' || ch == '|' || ch == '?' || ch == '*';
        sanitized.push_back(bad ? '_' : static_cast<char>(ch));
    }
    while (!sanitized.empty() && (sanitized.front() == ' ' || sanitized.front() == '\t'))
        sanitized.erase(sanitized.begin());
    while (!sanitized.empty() && (sanitized.back() == '.' || sanitized.back() == ' '))
        sanitized.pop_back();
    if (sanitized.size() > 100)
        sanitized.resize(100);
    while (!sanitized.empty() && (sanitized.back() == '.' || sanitized.back() == ' '))
        sanitized.pop_back();
    if (sanitized.size() > 5 && _stricmp(sanitized.c_str() + sanitized.size() - 5, ".rbxl") == 0)
        sanitized.resize(sanitized.size() - 5);
    while (!sanitized.empty() && (sanitized.back() == '.' || sanitized.back() == ' '))
        sanitized.pop_back();
    return sanitized;
}

static std::string sanitize_relative_subfolder(const std::string& raw)
{
    std::string out;
    auto flush = [&](std::string seg)
    {
        size_t first = seg.find_first_not_of(" \t");
        if (first == std::string::npos)
            return;
        size_t last = seg.find_last_not_of(" \t");
        seg = seg.substr(first, last - first + 1);
        if (seg.empty() || seg == "." || seg == "..")
            return;
        std::string clean;
        clean.reserve(seg.size());
        for (char rawChar : seg)
        {
            const unsigned char ch = static_cast<unsigned char>(rawChar);
            const bool bad = ch < 0x20 || ch == 0x7F || ch == '<' || ch == '>' || ch == ':' || ch == '"' || ch == '|' ||
                             ch == '?' || ch == '*';
            clean.push_back(bad ? '_' : static_cast<char>(rawChar));
        }
        while (!clean.empty() && (clean.back() == '.' || clean.back() == ' '))
            clean.pop_back();
        if (clean.empty() || clean == "." || clean == "..")
            return;
        if (!out.empty())
            out.push_back('/');
        out += clean;
        if (out.size() > 180)
            out.resize(180);
    };
    std::string current;
    for (char ch : raw)
    {
        if (ch == '/' || ch == '\\')
        {
            flush(current);
            current.clear();
        }
        else
            current.push_back(ch);
    }
    flush(current);
    return out;
}

int saveinstance(lua_State* L)
{
    const char* savePath = nullptr;
    std::string pathStorage;
    const SaveInstanceSettings::Config siCfg = SaveInstanceSettings::Get();
    g_save = SaveOptions{};
    apply_saveinstance_defaults(siCfg);
    int top = lua_gettop(L);
    const int optIdx = (top >= 2 && lua_istable(L, 2)) ? 2 : ((top >= 1 && lua_istable(L, 1)) ? 1 : 0);
    if (optIdx)
    {
        read_save_options(L, optIdx, pathStorage);
        if (!pathStorage.empty())
            savePath = pathStorage.c_str();
    }
    else if (top >= 1 && lua_isstring(L, 1))
    {
        savePath = lua_tostring(L, 1);
    }
    lua_getglobal(L, "game");
    if (!lua_isuserdata(L, -1))
    {
        lua_pop(L, 1);
        luaL_error(L, ("game not found"));
        return 0;
    }
    int gameIdx = lua_gettop(L);

    // Collect each Player.Character instance address once; models with a
    // matching address are skipped when SavePlayerCharacters is off.
    g_save.playerCharacters.clear();
    if (!g_save.savePlayerCharacters)
    {
        const int topBefore = lua_gettop(L);
        lua_getfield(L, gameIdx, ("FindService"));
        if (lua_isfunction(L, -1))
        {
            lua_pushvalue(L, gameIdx);
            lua_pushstring(L, ("Players"));
            if (lua_pcall(L, 2, 1, 0) == LUA_OK && lua_isuserdata(L, -1))
            {
                lua_getfield(L, -1, ("GetChildren"));
                if (lua_isfunction(L, -1))
                {
                    lua_pushvalue(L, -2);
                    if (lua_pcall(L, 1, 1, 0) == LUA_OK && lua_istable(L, -1))
                    {
                        const int n = (int)lua_objlen(L, -1);
                        for (int i = 1; i <= n && i <= 1024; ++i)
                        {
                            lua_rawgeti(L, -1, i);
                            lua_getfield(L, -1, ("Character"));
                            if (lua_isuserdata(L, -1))
                            {
                                const uintptr_t addr = *reinterpret_cast<uintptr_t*>(lua_touserdata(L, -1));
                                if (addr)
                                    g_save.playerCharacters.insert(addr);
                            }
                            lua_pop(L, 2);
                        }
                    }
                }
            }
        }
        lua_settop(L, topBefore);
    }
    // Default file name uses the internal UI SaveInstance settings: an optional
    // custom name, or the resolved experience name. DataModel.Name is often
    // just "ugc" in modern Roblox, so resolve the real name from the public
    // place/universe APIs first when game naming is enabled.
    std::string defaultFileName = "savefile.rbxl";
    if (!(savePath && savePath[0]))
    {
        std::string baseName;
        std::string customName = siCfg.customFileName;
        while (!customName.empty() && (customName.front() == ' ' || customName.front() == '\t'))
            customName.erase(customName.begin());
        while (!customName.empty() && (customName.back() == ' ' || customName.back() == '\t'))
            customName.pop_back();
        if (!customName.empty())
        {
            baseName = customName;
        }
        else if (siCfg.useGameName)
        {
            long long placeId = 0;
            lua_getfield(L, gameIdx, "PlaceId");
            if (lua_isnumber(L, -1))
                placeId = static_cast<long long>(lua_tonumber(L, -1));
            lua_pop(L, 1);

            std::string gameName;
            if (placeId > 0)
            {
                try
                {
                    const httplib::Headers apiHeaders = {{"Accept", "application/json"}, {"User-Agent", "Mozilla/5.0"}};
                    const std::string universeUrl =
                        "https://apis.roblox.com/universes/v1/places/" + std::to_string(placeId) + "/universe";
                    auto universeRes = module::core::environment::c_http::do_request(module::core::environment::H_GET,
                                                                                     universeUrl, apiHeaders, "", "");
                    if (universeRes.success && universeRes.status_code == 200)
                    {
                        auto universeJson = nlohmann::json::parse(universeRes.body);
                        const long long universeId = universeJson.value("universeId", 0LL);
                        if (universeId > 0)
                        {
                            const std::string gameUrl =
                                "https://games.roblox.com/v1/games?universeIds=" + std::to_string(universeId);
                            auto gameRes = module::core::environment::c_http::do_request(
                                module::core::environment::H_GET, gameUrl, apiHeaders, "", "");
                            if (gameRes.success && gameRes.status_code == 200)
                            {
                                auto gameJson = nlohmann::json::parse(gameRes.body);
                                if (gameJson.contains("data") && gameJson["data"].is_array() &&
                                    !gameJson["data"].empty())
                                    gameName = gameJson["data"][0].value("name", "");
                            }
                        }
                    }
                }
                catch (...)
                {
                }
            }
            if (gameName.empty())
            {
                lua_getfield(L, gameIdx, "Name");
                if (lua_isstring(L, -1))
                {
                    const char* rawName = lua_tostring(L, -1);
                    if (rawName && rawName[0] && _stricmp(rawName, "ugc") != 0)
                        gameName = rawName;
                }
                lua_pop(L, 1);
            }
            if (gameName.empty() && placeId > 0)
                gameName = "place_" + std::to_string(placeId);
            baseName = gameName;
        }

        std::string sanitized = sanitize_file_stem(baseName);
        if (sanitized.empty() || _stricmp(sanitized.c_str(), "ugc") == 0)
            sanitized = "savefile";
        std::string finalStem = sanitized;
        if (siCfg.addTimestamp)
        {
            SYSTEMTIME nowTime{};
            GetLocalTime(&nowTime);
            char timestamp[48];
            snprintf(timestamp, sizeof(timestamp), "_%04d-%02d-%02d_%02d-%02d-%02d", nowTime.wYear, nowTime.wMonth,
                     nowTime.wDay, nowTime.wHour, nowTime.wMinute, nowTime.wSecond);
            finalStem += timestamp;
        }
        std::string finalName = finalStem + ".rbxl";
        const std::string sub = sanitize_relative_subfolder(siCfg.outputSubfolder);
        if (!sub.empty())
            finalName = sub + "/" + finalName;
        defaultFileName = finalName;
    }

    bool yielded = false;
    {
        auto task = std::make_shared<AsyncSaveTask>();
        task->options = g_save;
        g_save = SaveOptions{};
        task->generation = Shared::StateGeneration.load();
        task->relativePath = (savePath && savePath[0]) ? savePath : defaultFileName;
        if (!task->options.copyToClipboard)
            rbxl_resolve_save_target(task->relativePath, task->targetFullPath, siCfg.uniqueFileNames);

        lua_pushvalue(L, gameIdx);
        task->gameRef = lua_ref(L, -1);
        lua_pop(L, 1);
        lua_pop(L, 1); // game value

        lua_State* W = lua_newthread(L);
        task->workerThread = W;
        task->workerRef = lua_ref(L, -1);
        lua_pop(L, 1);

        save_progress::show(task->options.progressWindow);

        const uintptr_t scriptContext = task_scheduler::GetScriptContext(Shared::LastDataModel);
        if (scriptContext && lua_isyieldable(L))
        {
            task->scriptContext = scriptContext;
            task->callerThread = L;
            lua_pushthread(L);
            task->callerThreadRef = lua_ref(L, -1);
            lua_pop(L, 1);
            {
                std::lock_guard<std::mutex> lock(Shared::YieldQueueMutex);
                Shared::YieldQueue.emplace([task]() { rbxl_run_chunk_async(task); });
            }
            yielded = true;
        }
        else
        {
            // Non-yieldable context: run the same serializer to completion.
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::hours(1);
            while (!task->finished)
                rbxl_advance_save(*task, deadline);
            save_progress::hide();
            if (task->resultIsString)
                lua_pushlstring(L, task->resultString.data(), task->resultString.size());
            else
                lua_pushboolean(L, task->resultBool ? 1 : 0);
            return 1;
        }
    }

    if (yielded)
        return lua_yield(L, 0);
    return 0;
}

int saveplace(lua_State* L)
{
    // saveplace(options) shares the saveinstance option table (FilePath is
    // read as well as FileName), and returns nothing per the docs.
    saveinstance(L);
    lua_settop(L, 0);
    return 0;
}

int saveinstanceoptions_new(lua_State* L)
{
    const SaveInstanceSettings::Config cfg = SaveInstanceSettings::Get();
    lua_newtable(L);
    lua_pushstring(L, (""));
    lua_setfield(L, -2, ("FilePath"));
    lua_pushstring(L, (""));
    lua_setfield(L, -2, ("FileName"));
    lua_pushboolean(L, cfg.ignoreArchivable ? 1 : 0);
    lua_setfield(L, -2, ("IgnoreArchivable"));
    lua_pushboolean(L, cfg.savePlayerCharacters ? 1 : 0);
    lua_setfield(L, -2, ("SavePlayerCharacters"));
    lua_pushboolean(L, cfg.savePlayers ? 1 : 0);
    lua_setfield(L, -2, ("SavePlayers"));
    lua_pushboolean(L, false);
    lua_setfield(L, -2, ("DisableCompression"));
    lua_pushboolean(L, cfg.decompileScripts ? 1 : 0);
    lua_setfield(L, -2, ("DecompileScripts"));
    lua_pushboolean(L, false);
    lua_setfield(L, -2, ("SaveNonCreatable"));
    lua_pushboolean(L, cfg.saveNilInstances ? 1 : 0);
    lua_setfield(L, -2, ("SaveNilInstances"));
    lua_pushboolean(L, cfg.copyToClipboard ? 1 : 0);
    lua_setfield(L, -2, ("CopyToClipboard"));
    lua_pushboolean(L, cfg.noscripts ? 1 : 0);
    lua_setfield(L, -2, ("noscripts"));
    lua_pushinteger(L, cfg.decompileLimit);
    lua_setfield(L, -2, ("DecompileLimit"));
    auto pushList = [&](const std::string& text)
    {
        lua_newtable(L);
        int index = 1;
        for (const auto& item : SaveInstanceSettings::SplitList(text))
        {
            lua_pushstring(L, item.c_str());
            lua_rawseti(L, -2, index++);
        }
    };
    pushList(cfg.ignoreNames);
    lua_setfield(L, -2, ("IgnoreList"));
    pushList(cfg.ignoreClasses);
    lua_setfield(L, -2, ("IgnoreClasses"));
    lua_newtable(L);
    lua_setfield(L, -2, ("DecompilerOptions"));
    return 1;
}

// Registration
static int g_originalEnvRef = LUA_NOREF;
static global_State* g_originalEnvGlobal = nullptr;

static void ProtectSnapshotValue(lua_State* L, int valIdx, std::unordered_set<LuaTable*>& seenTables)
{
    valIdx = lua_absindex(L, valIdx);
    const int tt = lua_type(L, valIdx);
    if (tt == LUA_TFUNCTION)
    {
        Closure* src = clvalue(luaA_toobject(L, valIdx));
        Closures::push_clone(L, src);
        Closure* cloned = clvalue(luaA_toobject(L, -1));
        if (cloned)
            Closures::ProtectedClosures.insert(cloned);
        lua_replace(L, valIdx);
    }
    else if (tt == LUA_TTABLE)
    {
        LuaTable* origTbl = hvalue(luaA_toobject(L, valIdx));
        if (!origTbl || seenTables.contains(origTbl))
            return;

        LuaTable* clonedTbl = luaH_clone(L, origTbl);
        seenTables.insert(clonedTbl);

        lua_rawcheckstack(L, 4);
        luaC_threadbarrier(L);
        sethvalue(L, L->top, clonedTbl);
        incr_top(L);
        const int clonedIdx = lua_gettop(L);

        lua_pushnil(L);
        while (lua_next(L, clonedIdx) != 0)
        {
            if (lua_isfunction(L, -1))
            {
                Closure* src = clvalue(luaA_toobject(L, -1));
                Closures::push_clone(L, src);
                Closure* cloned = clvalue(luaA_toobject(L, -1));
                if (cloned)
                    Closures::ProtectedClosures.insert(cloned);
                lua_remove(L, -2);
                lua_pushvalue(L, -2);
                lua_pushvalue(L, -2);
                lua_rawset(L, clonedIdx);
                lua_pop(L, 1);
            }
            else
            {
                lua_pop(L, 1);
            }
        }

        clonedTbl->readonly = 1;
        lua_replace(L, valIdx);
    }
}

static void PushUnhookedClosure(lua_State* L, int idx)
{
    idx = lua_absindex(L, idx);
    if (lua_isfunction(L, idx))
    {
        Closure* cl = clvalue(luaA_toobject(L, idx));
        auto it = Closures::HookRecords.find(cl);
        if (it != Closures::HookRecords.end() && it->second.OriginalRef != LUA_NOREF)
        {
            lua_getref(L, it->second.OriginalRef);
            return;
        }
    }
    lua_pushvalue(L, idx);
}

static bool IsOriginalProxy(lua_State* L, int idx)
{
    if (!lua_getmetatable(L, idx))
        return false;
    lua_rawgetfield(L, -1, ("__original_target"));
    const bool ok = !lua_isnil(L, -1);
    lua_pop(L, 2);
    return ok;
}

static void UnwrapOriginalTarget(lua_State* L, int idx)
{
    idx = lua_absindex(L, idx);
    if (lua_getmetatable(L, idx))
    {
        lua_rawgetfield(L, -1, ("__original_target"));
        if (!lua_isnil(L, -1))
        {
            lua_remove(L, -2);
            return;
        }
        lua_pop(L, 2);
    }
    lua_pushvalue(L, idx);
}

static void PushOriginalInstanceProxy(lua_State* L, int instIdx);

static int OriginalMethodThunk(lua_State* L)
{
    const int nargs = lua_gettop(L);
    lua_pushvalue(L, lua_upvalueindex(1)); // unhooked method
    if (nargs >= 1)
    {
        if (IsOriginalProxy(L, 1))
            UnwrapOriginalTarget(L, 1);
        else
            lua_pushvalue(L, 1);
        for (int i = 2; i <= nargs; ++i)
            lua_pushvalue(L, i);
    }
    lua_call(L, nargs, LUA_MULTRET);
    return lua_gettop(L) - nargs;
}

static void ReadOriginalIndex(lua_State* L, int targetIdx, int keyIdx)
{
    targetIdx = lua_absindex(L, targetIdx);
    keyIdx = lua_absindex(L, keyIdx);

    if (!lua_getmetatable(L, targetIdx))
    {
        if (lua_istable(L, targetIdx))
        {
            lua_pushvalue(L, keyIdx);
            lua_rawget(L, targetIdx);
        }
        else
        {
            lua_pushnil(L);
        }
        return;
    }
    const int origMtIdx = lua_gettop(L);
    lua_rawgetfield(L, origMtIdx, ("__index"));
    const int idxType = lua_type(L, -1);
    if (idxType == LUA_TFUNCTION)
    {
        PushUnhookedClosure(L, -1);
        lua_remove(L, -2); // pop hooked __index
        lua_remove(L, -2); // pop origMtIdx
        lua_pushvalue(L, targetIdx);
        lua_pushvalue(L, keyIdx);
        lua_call(L, 2, 1);
        return;
    }
    if (idxType == LUA_TTABLE)
    {
        lua_remove(L, -2); // pop origMtIdx
        lua_pushvalue(L, keyIdx);
        lua_gettable(L, -2);
        lua_remove(L, -2); // pop __index table
        return;
    }
    lua_pop(L, 2);
    lua_pushnil(L);
}

static void PushOriginalInstanceProxy(lua_State* L, int instIdx)
{
    instIdx = lua_absindex(L, instIdx);
    lua_newuserdata(L, 0);
    const int proxyIdx = lua_gettop(L);

    lua_newtable(L);
    const int mtIdx = lua_gettop(L);

    lua_pushstring(L, ("__type"));
    lua_pushstring(L, ("Instance"));
    lua_rawset(L, mtIdx);

    lua_pushstring(L, ("__original_target"));
    lua_pushvalue(L, instIdx);
    lua_rawset(L, mtIdx);

    lua_pushstring(L, ("__index"));
    lua_pushcfunction(
        L,
        [](lua_State* LS) -> int
        {
            UnwrapOriginalTarget(LS, 1);
            const int realIdx = lua_gettop(LS);
            ReadOriginalIndex(LS, realIdx, 2);
            const int resIdx = lua_gettop(LS);

            if (lua_isfunction(LS, resIdx))
            {
                PushUnhookedClosure(LS, resIdx);
                lua_pushcclosure(LS, OriginalMethodThunk, ("orig_method"), 1);
                return 1;
            }
            const char* tn = luaL_typename(LS, resIdx);
            if (tn && std::strcmp(tn, ("Instance")) == 0)
            {
                PushOriginalInstanceProxy(LS, resIdx);
                return 1;
            }
            return 1;
        },
        ("orig_inst_index"));
    lua_rawset(L, mtIdx);

    lua_pushstring(L, ("__namecall"));
    lua_pushcfunction(
        L,
        [](lua_State* LS) -> int
        {
            const char* method = lua_namecallatom(LS, nullptr);
            if (!method)
                luaL_error(LS, ("missing namecall method"));

            const int nargs = lua_gettop(LS);
            UnwrapOriginalTarget(LS, 1);
            const int realIdx = lua_gettop(LS);

            lua_pushstring(LS, method);
            const int keyIdx = lua_gettop(LS);
            ReadOriginalIndex(LS, realIdx, keyIdx);
            if (!lua_isfunction(LS, -1))
                luaL_error(LS, ("%s is not a valid member"), method);

            PushUnhookedClosure(LS, -1);
            lua_pushvalue(LS, realIdx);
            for (int i = 2; i <= nargs; ++i)
                lua_pushvalue(LS, i);
            lua_call(LS, nargs, LUA_MULTRET);
            return lua_gettop(LS) - (keyIdx + 1);
        },
        ("orig_inst_namecall"));
    lua_rawset(L, mtIdx);

    lua_pushstring(L, ("__newindex"));
    lua_pushcfunction(
        L,
        [](lua_State* LS) -> int
        {
            UnwrapOriginalTarget(LS, 1);
            const int realIdx = lua_gettop(LS);
            if (lua_getmetatable(LS, realIdx))
            {
                lua_rawgetfield(LS, -1, ("__newindex"));
                if (lua_isfunction(LS, -1))
                {
                    PushUnhookedClosure(LS, -1);
                    lua_pushvalue(LS, realIdx);
                    lua_pushvalue(LS, 2);
                    lua_pushvalue(LS, 3);
                    lua_call(LS, 3, 0);
                    return 0;
                }
            }
            lua_pushvalue(LS, 2);
            lua_pushvalue(LS, 3);
            lua_settable(LS, realIdx);
            return 0;
        },
        ("orig_inst_newindex"));
    lua_rawset(L, mtIdx);

    lua_pushstring(L, ("__tostring"));
    lua_pushcfunction(
        L,
        [](lua_State* LS) -> int
        {
            UnwrapOriginalTarget(LS, 1);
            luaL_tolstring(LS, -1, nullptr);
            return 1;
        },
        ("orig_inst_tostring"));
    lua_rawset(L, mtIdx);

    lua_pushstring(L, ("__eq"));
    lua_pushcfunction(
        L,
        [](lua_State* LS) -> int
        {
            UnwrapOriginalTarget(LS, 1);
            UnwrapOriginalTarget(LS, 2);
            lua_pushboolean(LS, lua_equal(LS, -2, -1) != 0);
            return 1;
        },
        ("orig_inst_eq"));
    lua_rawset(L, mtIdx);

    lua_setmetatable(L, proxyIdx);
}

static void PushOriginalTableProxy(lua_State* L, int tblIdx)
{
    tblIdx = lua_absindex(L, tblIdx);
    lua_newtable(L);
    const int proxyIdx = lua_gettop(L);

    lua_newtable(L);
    const int mtIdx = lua_gettop(L);

    lua_pushstring(L, ("__original_target"));
    lua_pushvalue(L, tblIdx);
    lua_rawset(L, mtIdx);

    lua_pushstring(L, ("__index"));
    lua_pushcfunction(
        L,
        [](lua_State* LS) -> int
        {
            UnwrapOriginalTarget(LS, 1);
            const int realIdx = lua_gettop(LS);
            lua_pushvalue(LS, 2);
            if (lua_rawget(LS, realIdx) != LUA_TNIL)
                return 1;
            lua_pop(LS, 1);
            ReadOriginalIndex(LS, realIdx, 2);
            return 1;
        },
        ("orig_tbl_index"));
    lua_rawset(L, mtIdx);

    lua_pushstring(L, ("__newindex"));
    lua_pushcfunction(
        L,
        [](lua_State* LS) -> int
        {
            UnwrapOriginalTarget(LS, 1);
            const int realIdx = lua_gettop(LS);
            if (lua_getmetatable(LS, realIdx))
            {
                lua_rawgetfield(LS, -1, ("__newindex"));
                if (lua_isfunction(LS, -1))
                {
                    PushUnhookedClosure(LS, -1);
                    lua_pushvalue(LS, realIdx);
                    lua_pushvalue(LS, 2);
                    lua_pushvalue(LS, 3);
                    lua_call(LS, 3, 0);
                    return 0;
                }
            }
            lua_pushvalue(LS, 2);
            lua_pushvalue(LS, 3);
            lua_rawset(LS, realIdx);
            return 0;
        },
        ("orig_tbl_newindex"));
    lua_rawset(L, mtIdx);

    lua_pushstring(L, ("__call"));
    lua_pushcfunction(
        L,
        [](lua_State* LS) -> int
        {
            const int nargs = lua_gettop(LS);
            UnwrapOriginalTarget(LS, 1);
            const int realIdx = lua_gettop(LS);
            if (lua_getmetatable(LS, realIdx))
            {
                lua_rawgetfield(LS, -1, ("__call"));
                if (lua_isfunction(LS, -1))
                {
                    PushUnhookedClosure(LS, -1);
                    lua_pushvalue(LS, realIdx);
                    for (int i = 2; i <= nargs; ++i)
                        lua_pushvalue(LS, i);
                    lua_call(LS, nargs, LUA_MULTRET);
                    return lua_gettop(LS) - (realIdx + 2);
                }
            }
            luaL_error(LS, ("attempt to call a table value"));
            return 0;
        },
        ("orig_tbl_call"));
    lua_rawset(L, mtIdx);

    lua_setmetatable(L, proxyIdx);
}

int getoriginalenv(lua_State* L)
{
    if (lua_gettop(L) >= 1 && !lua_isnil(L, 1))
    {
        const int t = lua_type(L, 1);
        if (t == LUA_TTABLE)
        {
            PushOriginalTableProxy(L, 1);
            return 1;
        }
        const char* tn = luaL_typename(L, 1);
        if (t == LUA_TUSERDATA && tn && std::strcmp(tn, ("Instance")) == 0)
        {
            PushOriginalInstanceProxy(L, 1);
            return 1;
        }
        luaL_argerror(L, 1, ("expected table, Instance, or nil"));
    }

    if (g_originalEnvGlobal != L->global)
    {
        g_originalEnvRef = LUA_NOREF;
        g_originalEnvGlobal = L->global;
    }

    if (g_originalEnvRef == LUA_NOREF)
    {
        lua_State* RobloxState = L->global->mainthread;
        lua_rawcheckstack(L, 6);
        luaC_threadbarrier(L);
        luaC_threadbarrier(RobloxState);

        LuaTable* snap = luaH_clone(L, RobloxState->gt);
        sethvalue(L, L->top, snap);
        incr_top(L);
        const int snapIdx = lua_gettop(L);

        if (Shared::ExploitThread && Shared::ExploitThread->gt)
        {
            sethvalue(L, L->top, Shared::ExploitThread->gt);
            incr_top(L);
            const int genvIdx = lua_gettop(L);

            lua_pushnil(L);
            while (lua_next(L, genvIdx) != 0)
            {
                lua_pushvalue(L, -2);
                lua_pushvalue(L, -2);
                lua_rawset(L, snapIdx);
                lua_pop(L, 1);
            }
            lua_pop(L, 1);
        }

        lua_getglobal(L, ("getoriginalenv"));
        if (!lua_isnil(L, -1))
        {
            lua_pushstring(L, ("getoriginalenv"));
            lua_pushvalue(L, -2);
            lua_rawset(L, snapIdx);
        }
        lua_pop(L, 1);

        std::unordered_set<LuaTable*> seenTables;
        seenTables.insert(snap);

        lua_pushnil(L);
        while (lua_next(L, snapIdx) != 0)
        {
            const int vtt = lua_type(L, -1);
            if (vtt == LUA_TFUNCTION || vtt == LUA_TTABLE)
            {
                const char* keyStr = lua_type(L, -2) == LUA_TSTRING ? lua_tostring(L, -2) : nullptr;
                if (!keyStr || (std::strcmp(keyStr, "_G") != 0 && std::strcmp(keyStr, "shared") != 0))
                {
                    ProtectSnapshotValue(L, -1, seenTables);
                    lua_pushvalue(L, -2);
                    lua_pushvalue(L, -2);
                    lua_rawset(L, snapIdx);
                }
            }
            lua_pop(L, 1);
        }

        snap->readonly = 1;
        lua_pushvalue(L, snapIdx);
        g_originalEnvRef = lua_ref(L, -1);
        lua_pop(L, 2);
    }

    lua_getref(L, g_originalEnvRef);
    return 1;
}

static bool TValueContainsTarget(const TValue* val, const TValue* target)
{
    if (!val || !target)
        return false;
    if (ttisupval(val))
        val = upvalue(val)->v;
    return luaO_rawequalObj(val, target) != 0;
}

static int FindObjectReferencesImpl(lua_State* L)
{
    const TValue* target = luaA_toobject(L, 1);
    lua_newtable(L);
    const int resultIdx = lua_gettop(L);
    LuaTable* resultTable = hvalue(luaA_toobject(L, resultIdx));

    struct RefCtx
    {
        lua_State* L;
        const TValue* target;
        LuaTable* resultTable;
        int resultIdx;
        int outCount;
    } ctx{L, target, resultTable, resultIdx, 0};

    const size_t oldThreshold = L->global->GCthreshold;
    L->global->GCthreshold = SIZE_MAX;

    luaM_visitgco(L, &ctx,
                  [](void* rawCtx, lua_Page*, GCObject* obj) -> bool
                  {
                      auto* c = static_cast<RefCtx*>(rawCtx);
                      if (isdead(c->L->global, obj))
                          return false;

                      bool matches = false;
                      if (obj->gch.tt == LUA_TTABLE)
                      {
                          LuaTable* t = gco2h(obj);
                          if (t == c->resultTable)
                              return false;

                          for (int i = 0; i < t->sizearray && !matches; ++i)
                          {
                              if (TValueContainsTarget(&t->array[i], c->target))
                                  matches = true;
                          }
                          const int nodeCount = sizenode(t);
                          for (int i = 0; i < nodeCount && !matches; ++i)
                          {
                              const LuaNode* n = &t->node[i];
                              if (ttisnil(&n->val))
                                  continue;
                              if (TValueContainsTarget(&n->val, c->target))
                                  matches = true;
                          }
                          if (matches)
                          {
                              lua_rawcheckstack(c->L, 3);
                              luaC_threadbarrier(c->L);
                              lua_pushinteger(c->L, ++c->outCount);
                              sethvalue(c->L, c->L->top, t);
                              incr_top(c->L);
                              lua_rawset(c->L, c->resultIdx);
                          }
                      }
                      else if (obj->gch.tt == LUA_TFUNCTION)
                      {
                          Closure* cl = gco2cl(obj);
                          if (cl->isC)
                          {
                              for (int i = 0; i < cl->nupvalues && !matches; ++i)
                              {
                                  if (TValueContainsTarget(&cl->c.upvals[i], c->target))
                                      matches = true;
                              }
                          }
                          else
                          {
                              for (int i = 0; i < cl->nupvalues && !matches; ++i)
                              {
                                  if (TValueContainsTarget(&cl->l.uprefs[i], c->target))
                                      matches = true;
                              }
                          }
                          if (matches)
                          {
                              lua_rawcheckstack(c->L, 3);
                              luaC_threadbarrier(c->L);
                              lua_pushinteger(c->L, ++c->outCount);
                              setclvalue(c->L, c->L->top, cl);
                              incr_top(c->L);
                              lua_rawset(c->L, c->resultIdx);
                          }
                      }
                      return false;
                  });

    L->global->GCthreshold = oldThreshold;
    lua_pushvalue(L, resultIdx);
    return 1;
}

int getobjectreferences(lua_State* L)
{
    luaL_checkany(L, 1);
    return FindObjectReferencesImpl(L);
}

int getfunctionreferences(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TFUNCTION);
    return FindObjectReferencesImpl(L);
}

static void RegisterMessageBoxGlobal(lua_State* L)
{
    static const char* const kMessageBoxLua = R"LUA(
local MessageBox = {}
MessageBox.Icons = {
    Error = 0x10,
    Question = 0x20,
    Warning = 0x30,
    Information = 0x40,
}

function MessageBox.new(options)
    options = typeof(options) == "table" and options or {}
    local shouldYield = options.Yield ~= false
    local duration = typeof(options.Duration) == "number" and options.Duration or nil
    local callbacks = {}
    if typeof(options.Callback) == "function" then
        table.insert(callbacks, options.Callback)
    end

    local closed = false
    local doneEvent = Instance.new("BindableEvent")
    local delayThread = nil

    local function resolve(choice)
        if closed then
            return
        end
        closed = true
        if delayThread then
            pcall(task.cancel, delayThread)
            delayThread = nil
        end
        for _, cb in ipairs(callbacks) do
            task.spawn(cb, choice)
        end
        doneEvent:Fire(choice)
    end

    local box = {}
    function box:OnChoice(fn)
        if typeof(fn) == "function" then
            table.insert(callbacks, fn)
        end
    end

    function box:Show()
        if closed then
            return nil
        end
        if duration and duration > 0 then
            delayThread = task.delay(duration, function()
                resolve("TimedOut")
            end)
        end
        if shouldYield then
            return doneEvent.Event:Wait()
        end
        return nil
    end

    function box:Close()
        resolve("ForceClosed")
    end

    return box
end

return MessageBox
)LUA";

    std::string bytecode = Execution::CompileScript(kMessageBoxLua);
    if (luau_load(L, "=MessageBox", bytecode.data(), bytecode.size(), 0) != LUA_OK)
    {
        lua_pop(L, 1);
        return;
    }
    if (Closure* cl = clvalue(luaA_toobject(L, -1)))
        if (cl && cl->l.p)
            task_scheduler::SetProtoCapabilities(cl->l.p, &MaxCapabilities);

    if (lua_pcall(L, 0, 1, 0) == LUA_OK)
        lua_setglobal(L, "MessageBox");
    else
        lua_pop(L, 1);
}

void register_lib(lua_State* L)
{
    Environment->make_global(L, ("getgenv"), getgenv, Miscellaneous::funcnameinc++);
    Environment->make_global(L, ("decompile"), decompile, Miscellaneous::funcnameinc++);
    Environment->make_global(L, ("saveinstance"), saveinstance, Miscellaneous::funcnameinc++);
    Environment->make_global(L, ("saveplace"), saveplace, Miscellaneous::funcnameinc++);
    lua_newtable(L);
    lua_pushcfunction(L, saveinstanceoptions_new, ("SaveInstanceOptions.new"));
    lua_setfield(L, -2, ("new"));
    lua_setglobal(L, ("SaveInstanceOptions"));
    Environment->make_global(L, ("identifyexecutor"), identifyexecutor, Miscellaneous::funcnameinc++);
    Environment->make_global(L, ("getexecutorname"), getexecutorname, Miscellaneous::funcnameinc++);
    Environment->make_global(L, ("getexecutorversion"), getexecutorversion, Miscellaneous::funcnameinc++);
    Environment->make_global(L, ("get_process_identifier"), get_process_identifier, Miscellaneous::funcnameinc++);
    Environment->make_aliases(L, setthreadidentity, Miscellaneous::funcnameinc,
                              {("setthreadidentity"), ("set_thread_identity"), ("setidentity"), ("setthreadcontext")});
    Environment->make_aliases(L, getthreadidentity, Miscellaneous::funcnameinc,
                              {("getthreadidentity"), ("get_thread_identity"), ("getidentity"), ("getthreadcontext")});
    Environment->make_global(L, ("setfpscap"), setfpscap, Miscellaneous::funcnameinc++);
    Environment->make_global(L, ("getfpscap"), getfpscap, Miscellaneous::funcnameinc++);
    Environment->make_global(L, ("setfflag"), setfflag, Miscellaneous::funcnameinc++);
    Environment->make_global(L, ("getfflag"), getfflag, Miscellaneous::funcnameinc++);
    Environment->make_aliases(L, getfflagtype, Miscellaneous::funcnameinc, {("getfflagtype"), ("getfastflagtype")});
    Environment->make_global(L, ("GetObjects"), GetObjects, Miscellaneous::funcnameinc++);
    Environment->make_global(L, ("getobjects"), getobjects, Miscellaneous::funcnameinc++);
    Environment->make_aliases(L, queueonteleport, Miscellaneous::funcnameinc,
                              {("queueonteleport"), ("queue_on_teleport"), ("queueteleport")});
    Environment->make_aliases(L, clearteleportqueue, Miscellaneous::funcnameinc,
                              {("clearteleportqueue"), ("clear_teleport_queue"), ("clearqueueonteleport")});
    Environment->make_aliases(L, gethui, Miscellaneous::funcnameinc,
                              {("gethui"), ("get_hidden_ui"), ("get_hidden_gui")});
    // Register `getoriginalenv` without storing it in shared globals: a plain
    // shared key can be overwritten (existing keys bypass __newindex). Instead
    // the shared metatable serves it from __index and rejects assignment.
    {
        lua_pushcclosure(L, getoriginalenv, ("getoriginalenv"), 0);
        const int getOriginalEnvIdx = lua_gettop(L);
        Closures::ProtectedClosures.insert(clvalue(luaA_toobject(L, getOriginalEnvIdx)));

        // (No shared key was registered; assignment to `getoriginalenv`
        //  will reach __newindex on an absent key.)

        if (lua_getmetatable(L, LUA_GLOBALSINDEX))
        {
            const int mtIdx = lua_gettop(L);
            lua_setreadonly(L, mtIdx, false);

            // Original __index value saved as upvalue; serve getoriginalenv first.
            lua_getfield(L, mtIdx, ("__index")); // original __index
            lua_pushvalue(L, getOriginalEnvIdx); // getoriginalenv
            lua_pushcclosure(
                L,
                [](lua_State* LS) -> int
                {
                    if (lua_type(LS, 2) == LUA_TSTRING && std::strcmp(lua_tostring(LS, 2), ("getoriginalenv")) == 0)
                    {
                        lua_pushvalue(LS, lua_upvalueindex(2));
                        return 1;
                    }
                    if (lua_type(LS, lua_upvalueindex(1)) == LUA_TTABLE)
                    {
                        lua_pushvalue(LS, lua_upvalueindex(1));
                        lua_pushvalue(LS, 2);
                        lua_gettable(LS, -2);
                        return 1;
                    }
                    lua_pushvalue(LS, lua_upvalueindex(1));
                    lua_pushvalue(LS, 1);
                    lua_pushvalue(LS, 2);
                    lua_call(LS, 2, 1);
                    return 1;
                },
                ("shared_index"), 2);
            lua_setfield(L, mtIdx, ("__index"));

            lua_pushcclosure(
                L,
                [](lua_State* LS) -> int
                {
                    if (lua_type(LS, 2) == LUA_TSTRING && std::strcmp(lua_tostring(LS, 2), ("getoriginalenv")) == 0)
                        luaL_error(LS, ("getoriginalenv is read-only"));
                    lua_pushvalue(LS, 2);
                    lua_pushvalue(LS, 3);
                    lua_rawset(LS, 1);
                    return 0;
                },
                ("shared_newindex"), 0);
            lua_setfield(L, mtIdx, ("__newindex"));

            lua_setreadonly(L, mtIdx, true);
            lua_pop(L, 1); // metatable
        }

        lua_pop(L, 1); // getoriginalenv pushed at start
    }

    Environment->make_global(L, ("getobjectreferences"), getobjectreferences, Miscellaneous::funcnameinc++);
    Environment->make_global(L, ("getfunctionreferences"), getfunctionreferences, Miscellaneous::funcnameinc++);
    RegisterMessageBoxGlobal(L);

    std::thread(
        []()
        {
            if (Tovek::DecompilerPath().empty())
                return;
            // Sweep/adopt leftover servers before the early spawn so a stale
            // orphan can't keep port 3000 occupied.
            Tovek::GuardExistingServers();
            cpr::Response probe = cpr::Get(cpr::Url{ModuleInfo::DecompilerProbeUrl}, cpr::Timeout{150});
            if (probe.status_code == 0)
            {
                std::wstring err;
                Tovek::LaunchServer(err);
            }
        })
        .detach();
}

void ResetLibraryState()
{
    g_originalEnvRef = LUA_NOREF;
    g_originalEnvGlobal = nullptr;
}
} // namespace Miscellaneous
