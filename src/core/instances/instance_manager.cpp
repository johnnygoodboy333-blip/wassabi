#include "core/instances/instance_manager.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "core/diagnostics/health.hpp"
#include "core/diagnostics/log.hpp"
#include "core/diagnostics/secure_file.hpp"
#include "core/execution/execution_types.hpp"
#include "core/module_info.hpp"
#include "core/scheduler/scheduler.hpp"

#include <WinSock2.h>

#include <Windows.h>

#include <WS2tcpip.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace
{
constexpr size_t kTokenLength = 32;
constexpr uint32_t kRequestMagic = 0x50445831u;  // "PDX1"
constexpr uint32_t kResponseMagic = 0x50445832u; // "PDR1"
constexpr uint32_t kCommandExecute = 1u;
constexpr uint32_t kCommandPing = 2u;
constexpr uint32_t kMaxPayloadBytes = 8u * 1024u * 1024u;
constexpr uint32_t kMaxMessageBytes = 16u * 1024u;
constexpr uint32_t kMaxResponseMessageBytes = 64u * 1024u;
constexpr DWORD kServerRequestTimeoutMs = 5000;
constexpr DWORD kServerWaitTimeoutMs = 10000;
constexpr DWORD kClientConnectTimeoutMs = 2500;
constexpr DWORD kClientIoTimeoutMs = 14000;
constexpr DWORD kClientSendTimeoutMs = 5000;
constexpr DWORD kRegistryRefreshMs = 1500;
constexpr size_t kBatchRetention = 32;
constexpr size_t kMaxRecentRequests = 256;
constexpr int kMaxConcurrentConnections = 64;

enum ResponseStatus : uint32_t
{
    kStatusSuccess = 0,
    kStatusFailed = 1,
    kStatusQueued = 2,
    kStatusRejected = 3,
};

constexpr uint32_t kStatusInFlight = 0xFFFFFFFFu;

std::atomic<int> g_activeConnections{0};

struct CachedResponse
{
    uint32_t status = kStatusFailed;
    std::string message;
};

struct ManagerState
{
    std::mutex mutex;
    Instances::InstanceInfo self;
    std::vector<Instances::InstanceInfo> snapshot;
    std::deque<std::shared_ptr<Instances::DispatchBatch>> batches;
    std::atomic<uint64_t> nextBatchId{1};
    std::atomic<uint64_t> nextRequestSeq{1};
    SOCKET listenSocket = INVALID_SOCKET;
    std::filesystem::path registryDir;
    std::filesystem::path selfPath;

    std::mutex recentMutex;
    std::unordered_map<uint64_t, CachedResponse> recent;
    std::deque<uint64_t> recentOrder;
};

std::atomic<bool> g_initialized{false};

ManagerState* State()
{
    static ManagerState* state = new ManagerState();
    return state;
}

uint64_t NowUnixMs()
{
    using namespace std::chrono;
    return static_cast<uint64_t>(duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());
}

std::string ClockTimestamp()
{
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char buffer[32]{};
    snprintf(buffer, sizeof(buffer), "%02u:%02u:%02u.%03u", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    return buffer;
}

std::string HexU64(uint64_t value)
{
    char buffer[32]{};
    snprintf(buffer, sizeof(buffer), "%016llX", static_cast<unsigned long long>(value));
    return buffer;
}

uint64_t GetProcessStartStamp(HANDLE process)
{
    FILETIME creation{}, exitTime{}, kernel{}, user{};
    if (!process || !GetProcessTimes(process, &creation, &exitTime, &kernel, &user))
        return 0;
    ULARGE_INTEGER value{};
    value.LowPart = creation.dwLowDateTime;
    value.HighPart = creation.dwHighDateTime;
    return value.QuadPart;
}

bool IsProcessAlive(uint32_t pid, uint64_t processStart)
{
    if (pid == 0)
        return false;

    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process)
        return GetLastError() == ERROR_ACCESS_DENIED;

    DWORD exitCode = 0;
    bool alive = GetExitCodeProcess(process, &exitCode) && exitCode == STILL_ACTIVE;
    if (alive && processStart != 0)
    {
        const uint64_t actualStart = GetProcessStartStamp(process);
        if (actualStart != 0 && actualStart != processStart)
            alive = false;
    }
    CloseHandle(process);
    return alive;
}

std::string GenerateToken()
{
    static const char* const hex = "0123456789abcdef";
    std::random_device device;
    const uint64_t seed = (static_cast<uint64_t>(device()) << 32) ^ static_cast<uint64_t>(device()) ^
                          (static_cast<uint64_t>(GetCurrentProcessId()) << 16) ^ NowUnixMs();
    std::mt19937_64 rng(seed);
    std::string token;
    token.reserve(kTokenLength);
    for (size_t i = 0; i < kTokenLength; ++i)
        token.push_back(hex[rng() & 0xF]);
    return token;
}

std::string GenerateInstanceId(uint32_t pid, uint64_t createdMs, const std::string& token)
{
    char buffer[128]{};
    snprintf(buffer, sizeof(buffer), "pid_%lu_%llx_%.8s", static_cast<unsigned long>(pid),
             static_cast<unsigned long long>(createdMs), token.c_str());
    return buffer;
}

bool TokenMatches(const std::string& expected, const char* received)
{
    if (expected.size() != kTokenLength)
        return false;
    unsigned char difference = 0;
    for (size_t i = 0; i < kTokenLength; ++i)
        difference |= static_cast<unsigned char>(received[i]) ^ static_cast<unsigned char>(expected[i]);
    return difference == 0;
}

bool RecvExact(SOCKET socket, void* buffer, size_t size)
{
    size_t total = 0;
    char* out = static_cast<char*>(buffer);
    while (total < size)
    {
        const int received = recv(socket, out + total, static_cast<int>(size - total), 0);
        if (received <= 0)
            return false;
        total += static_cast<size_t>(received);
    }
    return true;
}

bool SendExact(SOCKET socket, const void* buffer, size_t size)
{
    size_t total = 0;
    const char* in = static_cast<const char*>(buffer);
    while (total < size)
    {
        const int sent = send(socket, in + total, static_cast<int>(size - total), 0);
        if (sent <= 0)
            return false;
        total += static_cast<size_t>(sent);
    }
    return true;
}

void AppendBE32(std::string& out, uint32_t value)
{
    out.push_back(static_cast<char>((value >> 24) & 0xFF));
    out.push_back(static_cast<char>((value >> 16) & 0xFF));
    out.push_back(static_cast<char>((value >> 8) & 0xFF));
    out.push_back(static_cast<char>(value & 0xFF));
}

void AppendBE64(std::string& out, uint64_t value)
{
    for (int shift = 56; shift >= 0; shift -= 8)
        out.push_back(static_cast<char>((value >> shift) & 0xFF));
}

bool ReadBE32(SOCKET socket, uint32_t& out)
{
    unsigned char bytes[4]{};
    if (!RecvExact(socket, bytes, sizeof(bytes)))
        return false;
    out = (static_cast<uint32_t>(bytes[0]) << 24) | (static_cast<uint32_t>(bytes[1]) << 16) |
          (static_cast<uint32_t>(bytes[2]) << 8) | static_cast<uint32_t>(bytes[3]);
    return true;
}

bool ReadBE64(SOCKET socket, uint64_t& out)
{
    unsigned char bytes[8]{};
    if (!RecvExact(socket, bytes, sizeof(bytes)))
        return false;
    uint64_t value = 0;
    for (unsigned char byte : bytes)
        value = (value << 8) | byte;
    out = value;
    return true;
}

void SetSocketTimeouts(SOCKET socket, DWORD recvTimeoutMs, DWORD sendTimeoutMs)
{
    setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&recvTimeoutMs), sizeof(recvTimeoutMs));
    setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&sendTimeoutMs), sizeof(sendTimeoutMs));
}

std::string FormatWsaError(const char* prefix, int error)
{
    char buffer[160]{};
    snprintf(buffer, sizeof(buffer), "%s (WSA %d)", prefix ? prefix : "Socket error", error);
    return buffer;
}

std::filesystem::path GetRegistryDirectory()
{
    wchar_t buffer[MAX_PATH]{};
    const DWORD len = GetEnvironmentVariableW(L"LOCALAPPDATA", buffer, MAX_PATH);
    if (len > 0 && len < MAX_PATH)
        return std::filesystem::path(buffer) / L"Orion" / L"instances";

    wchar_t temp[MAX_PATH]{};
    const DWORD tempLen = GetTempPathW(MAX_PATH, temp);
    if (tempLen > 0 && tempLen < MAX_PATH)
        return std::filesystem::path(temp) / L"Orion" / L"instances";
    return std::filesystem::path(L"Orion") / L"instances";
}

bool ReadTextFileShared(const std::filesystem::path& path, std::string& out)
{
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return false;

    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0 || size.QuadPart > 256 * 1024)
    {
        CloseHandle(file);
        return false;
    }

    out.resize(static_cast<size_t>(size.QuadPart));
    size_t total = 0;
    while (total < out.size())
    {
        DWORD read = 0;
        const DWORD remaining = static_cast<DWORD>((std::min)(out.size() - total, static_cast<size_t>(MAXDWORD)));
        if (!ReadFile(file, out.data() + total, remaining, &read, nullptr) || read == 0)
        {
            CloseHandle(file);
            return false;
        }
        total += read;
    }
    CloseHandle(file);
    return true;
}

bool WriteTextFileAtomic(const std::filesystem::path& finalPath, const std::string& content)
{
    return SecureFile::WritePrivateFileAtomic(finalPath, content);
}

uint64_t ParseHex64(const std::string& text)
{
    if (text.empty())
        return 0;
    size_t consumed = 0;
    unsigned long long value = 0;
    try
    {
        value = std::stoull(text, &consumed, 16);
    }
    catch (const std::exception&)
    {
        return 0;
    }
    if (consumed != text.size())
        return 0;
    return static_cast<uint64_t>(value);
}

uint64_t ParseDec64(const std::string& text)
{
    if (text.empty())
        return 0;
    size_t consumed = 0;
    unsigned long long value = 0;
    try
    {
        value = std::stoull(text, &consumed, 10);
    }
    catch (const std::exception&)
    {
        return 0;
    }
    if (consumed != text.size())
        return 0;
    return static_cast<uint64_t>(value);
}

bool IsFileOlderThanMs(const std::filesystem::path& path, uint64_t ageMs)
{
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data))
        return false;

    ULARGE_INTEGER writeTime{};
    writeTime.LowPart = data.ftLastWriteTime.dwLowDateTime;
    writeTime.HighPart = data.ftLastWriteTime.dwHighDateTime;

    FILETIME nowFileTime{};
    GetSystemTimeAsFileTime(&nowFileTime);
    ULARGE_INTEGER now{};
    now.LowPart = nowFileTime.dwLowDateTime;
    now.HighPart = nowFileTime.dwHighDateTime;

    if (now.QuadPart <= writeTime.QuadPart)
        return false;
    return now.QuadPart - writeTime.QuadPart > ageMs * 10000ull;
}

bool ReadRegistrationFile(const std::filesystem::path& path, Instances::InstanceInfo& out)
{
    std::string content;
    if (!ReadTextFileShared(path, content))
        return false;

    try
    {
        const nlohmann::json json = nlohmann::json::parse(content);
        if (!json.is_object())
            return false;

        Instances::InstanceInfo info;
        info.id = json.value("id", std::string{});
        info.pid = json.value("pid", 0u);
        info.port = static_cast<uint16_t>(json.value("port", 0));
        info.token = json.value("token", std::string{});
        info.createdMs = ParseDec64(json.value("created_ms", std::string{}));
        info.processStart = ParseHex64(json.value("process_start", std::string{}));
        info.username = json.value("username", std::string{});
        info.placeId = ParseDec64(json.value("place_id", std::string{}));
        info.jobId = json.value("job_id", std::string{});
        info.isSelf = false;

        if (info.id.empty() || info.id.size() > 128 || info.pid == 0 || info.port == 0 ||
            info.token.size() != kTokenLength || info.createdMs == 0 || info.processStart == 0)
            return false;

        out = std::move(info);
        return true;
    }
    catch (...)
    {
        return false;
    }
}

bool WriteRegistration(ManagerState& state)
{
    if (state.self.port == 0 || state.selfPath.empty())
        return false;

    nlohmann::json json;
    json["id"] = state.self.id;
    json["pid"] = state.self.pid;
    json["port"] = state.self.port;
    json["token"] = state.self.token;
    json["created_ms"] = std::to_string(state.self.createdMs);
    json["process_start"] = HexU64(state.self.processStart);
    json["username"] = state.self.username;
    json["place_id"] = std::to_string(state.self.placeId);
    json["job_id"] = state.self.jobId;
    json["version"] = ModuleInfo::Version;
    return WriteTextFileAtomic(state.selfPath, json.dump());
}

void RefreshSnapshot(ManagerState& state)
{
    if (state.self.port != 0 && !state.selfPath.empty())
    {
        const DWORD attributes = GetFileAttributesW(state.selfPath.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES)
            WriteRegistration(state);
    }

    std::vector<std::filesystem::path> files;
    std::error_code ec;
    {
        std::filesystem::directory_iterator it(state.registryDir, ec);
        const std::filesystem::directory_iterator end;
        if (!ec)
        {
            while (it != end)
            {
                std::error_code entryError;
                if (it->is_regular_file(entryError))
                {
                    const std::filesystem::path path = it->path();
                    if (path.extension() == L".json")
                        files.push_back(path);
                }
                it.increment(ec);
                if (ec)
                    break;
            }
        }
    }

    std::vector<Instances::InstanceInfo> live;
    live.reserve(files.size() + 1);
    for (const auto& path : files)
    {
        Instances::InstanceInfo info;
        if (!ReadRegistrationFile(path, info))
        {
            if (path == state.selfPath)
                WriteRegistration(state);
            else if (IsFileOlderThanMs(path, 5000))
                DeleteFileW(path.c_str());
            continue;
        }
        if (!IsProcessAlive(info.pid, info.processStart))
        {
            if (path != state.selfPath)
                DeleteFileW(path.c_str());
            continue;
        }
        live.push_back(std::move(info));
    }

    bool foundSelf = false;
    for (auto& info : live)
    {
        if (info.id == state.self.id)
        {
            info.isSelf = true;
            foundSelf = true;
        }
        else
        {
            info.isSelf = false;
        }
    }
    if (!foundSelf)
    {
        Instances::InstanceInfo self = state.self;
        self.isSelf = true;
        live.push_back(std::move(self));
    }

    std::sort(live.begin(), live.end(),
              [](const Instances::InstanceInfo& lhs, const Instances::InstanceInfo& rhs)
              {
                  if (lhs.createdMs != rhs.createdMs)
                      return lhs.createdMs < rhs.createdMs;
                  return lhs.id < rhs.id;
              });

    std::vector<Instances::InstanceInfo> unique;
    unique.reserve(live.size());
    std::unordered_set<std::string> seen;
    std::unordered_set<uint32_t> seenPids;
    // Self keeps its PID slot even if a duplicate module in this process
    // registered first; a process is one execution target.
    seenPids.insert(state.self.pid);
    for (auto& info : live)
    {
        if (!seen.insert(info.id).second)
            continue;
        const bool isSelf = info.id == state.self.id;
        if (!isSelf && !seenPids.insert(info.pid).second)
            continue;
        info.ordinal = static_cast<int>(unique.size()) + 1;
        info.isSelf = isSelf;
        unique.push_back(std::move(info));
    }

    int selfOrdinal = state.self.ordinal;
    for (const auto& info : unique)
    {
        if (info.id == state.self.id)
        {
            selfOrdinal = info.ordinal;
            break;
        }
    }

    {
        std::lock_guard<std::mutex> lock(state.mutex);
        state.self.ordinal = selfOrdinal;
        state.self.isSelf = true;
        state.snapshot = std::move(unique);
    }
}

void RegistryWatcherLoop(ManagerState* state)
{
    while (true)
    {
        Health::Heartbeat("Instances");
        try
        {
            RefreshSnapshot(*state);
        }
        catch (...)
        {
        }
        Sleep(kRegistryRefreshMs);
    }
}

bool IsTerminalStatus(Instances::RunStatus status)
{
    return status == Instances::RunStatus::Success || status == Instances::RunStatus::Failed ||
           status == Instances::RunStatus::Queued;
}

void SetRunStatus(ManagerState& state, const std::shared_ptr<Instances::DispatchBatch>& batch, size_t index,
                  Instances::RunStatus status, const std::string& message, const std::string& logText,
                  bool logError = false)
{
    if (!batch || index >= batch->instances.size())
        return;

    const uint64_t now = NowUnixMs();
    const std::string timestamp = logText.empty() ? std::string{} : ClockTimestamp();

    std::lock_guard<std::mutex> lock(state.mutex);
    Instances::InstanceRunState& run = batch->instances[index];
    run.status = status;
    if (!message.empty())
        run.message = message;
    if (run.startedMs == 0)
        run.startedMs = now;
    if (!logText.empty())
        run.logs.push_back(Instances::RunLogEntry{timestamp, logText, logError});

    if (IsTerminalStatus(status))
    {
        if (run.finishedMs == 0)
            run.finishedMs = now;
        bool allFinished = !batch->instances.empty();
        for (const auto& entry : batch->instances)
        {
            if (!IsTerminalStatus(entry.status))
            {
                allFinished = false;
                break;
            }
        }
        if (allFinished && batch->finishedMs == 0)
            batch->finishedMs = now;
    }
}

std::string EndpointString(const Instances::InstanceInfo& target)
{
    char buffer[128]{};
    snprintf(buffer, sizeof(buffer), "%s:%u", ModuleInfo::CommHost, static_cast<unsigned>(target.port));
    return buffer;
}

uint64_t NextRequestId(ManagerState& state)
{
    // Seeded from process/time/token entropy at startup, so ids do not repeat
    // across process lifetimes even when Windows reuses a PID.
    return state.nextRequestSeq.fetch_add(1, std::memory_order_relaxed);
}

bool ConnectLoopback(uint16_t port, SOCKET& outSocket, std::string& outError)
{
    SOCKET socket = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (socket == INVALID_SOCKET)
    {
        outError = FormatWsaError("Could not create socket", WSAGetLastError());
        return false;
    }

    u_long nonBlocking = 1;
    ioctlsocket(socket, FIONBIO, &nonBlocking);

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    const int connectedResult = connect(socket, reinterpret_cast<sockaddr*>(&address), sizeof(address));
    DWORD lastError = 0;
    bool connected = false;

    if (connectedResult == 0)
    {
        connected = true;
    }
    else
    {
        lastError = static_cast<DWORD>(WSAGetLastError());
        if (lastError == WSAEWOULDBLOCK)
        {
            fd_set writeSet;
            FD_ZERO(&writeSet);
            FD_SET(socket, &writeSet);
            timeval timeout{};
            timeout.tv_sec = kClientConnectTimeoutMs / 1000;
            timeout.tv_usec = (kClientConnectTimeoutMs % 1000) * 1000;
            const int ready = select(0, nullptr, &writeSet, nullptr, &timeout);
            if (ready > 0 && FD_ISSET(socket, &writeSet))
            {
                int socketError = 0;
                int optionLength = sizeof(socketError);
                if (getsockopt(socket, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&socketError), &optionLength) ==
                        0 &&
                    socketError == 0)
                {
                    connected = true;
                }
                else
                {
                    lastError = static_cast<DWORD>(socketError != 0 ? socketError : WSAGetLastError());
                }
            }
            else if (ready == 0)
            {
                lastError = WSAETIMEDOUT;
            }
            else
            {
                lastError = static_cast<DWORD>(WSAGetLastError());
            }
        }
    }

    if (!connected)
    {
        closesocket(socket);
        char buffer[128]{};
        snprintf(buffer, sizeof(buffer), "Connection failed (WSA %lu)", static_cast<unsigned long>(lastError));
        outError = buffer;
        return false;
    }

    nonBlocking = 0;
    ioctlsocket(socket, FIONBIO, &nonBlocking);
    SetSocketTimeouts(socket, kClientIoTimeoutMs, kClientSendTimeoutMs);
    outSocket = socket;
    return true;
}

bool SendExecuteToInstance(const Instances::InstanceInfo& target, const std::string& script, uint64_t requestId,
                           uint32_t& outStatus, std::string& outMessage)
{
    if (target.port == 0)
    {
        outStatus = kStatusFailed;
        outMessage = "Instance has no control port";
        return false;
    }
    if (target.token.size() != kTokenLength)
    {
        outStatus = kStatusFailed;
        outMessage = "Invalid instance token";
        return false;
    }
    if (script.empty())
    {
        outStatus = kStatusFailed;
        outMessage = "Script is empty";
        return false;
    }
    if (script.size() > kMaxPayloadBytes)
    {
        outStatus = kStatusFailed;
        outMessage = "Script exceeds 8 MB limit";
        return false;
    }

    SOCKET socket = INVALID_SOCKET;
    std::string error;
    if (!ConnectLoopback(target.port, socket, error))
    {
        outStatus = kStatusFailed;
        outMessage = error;
        return false;
    }

    struct SocketGuard
    {
        SOCKET socket;
        ~SocketGuard()
        {
            if (socket != INVALID_SOCKET)
                closesocket(socket);
        }
    } guard{socket};

    std::string header;
    header.reserve(kTokenLength + 4 + 4 + 8 + 4);
    header.append(target.token);
    AppendBE32(header, kRequestMagic);
    AppendBE32(header, kCommandExecute);
    AppendBE64(header, requestId);
    AppendBE32(header, static_cast<uint32_t>(script.size()));

    if (!SendExact(socket, header.data(), header.size()) || !SendExact(socket, script.data(), script.size()))
    {
        outStatus = kStatusFailed;
        outMessage = FormatWsaError("Send failed", WSAGetLastError());
        return false;
    }

    uint32_t responseMagic = 0;
    uint64_t responseId = 0;
    uint32_t messageLength = 0;
    if (!ReadBE32(socket, responseMagic) || !ReadBE64(socket, responseId) || !ReadBE32(socket, outStatus) ||
        !ReadBE32(socket, messageLength))
    {
        outStatus = kStatusFailed;
        outMessage = FormatWsaError("No response from instance", WSAGetLastError());
        return false;
    }

    if (responseMagic != kResponseMagic)
    {
        outStatus = kStatusFailed;
        outMessage = "Invalid response from instance";
        return false;
    }
    if (responseId != requestId)
    {
        outStatus = kStatusFailed;
        outMessage = "Mismatched response id";
        return false;
    }
    if (messageLength > kMaxResponseMessageBytes)
    {
        outStatus = kStatusFailed;
        outMessage = "Response message too large";
        return false;
    }

    outMessage.assign(messageLength, '\0');
    if (messageLength > 0 && !RecvExact(socket, outMessage.data(), messageLength))
    {
        outStatus = kStatusFailed;
        outMessage = FormatWsaError("Truncated response", WSAGetLastError());
        return false;
    }
    return true;
}

bool SendControlResponse(SOCKET socket, uint64_t requestId, uint32_t status, std::string message)
{
    if (message.size() > kMaxMessageBytes)
        message.resize(kMaxMessageBytes);

    std::string response;
    response.reserve(4 + 8 + 4 + 4 + message.size());
    AppendBE32(response, kResponseMagic);
    AppendBE64(response, requestId);
    AppendBE32(response, status);
    AppendBE32(response, static_cast<uint32_t>(message.size()));
    response.append(message);
    return SendExact(socket, response.data(), response.size());
}

std::pair<uint32_t, std::string> ExecuteOnLocalInstanceImpl(const std::string& script)
{
    struct WaitState
    {
        std::mutex mutex;
        std::condition_variable condition;
        bool done = false;
        Execution::Result result;
    };

    auto wait = std::make_shared<WaitState>();
    try
    {
        task_scheduler::RequestExecutionTracked(script,
                                                [wait](const Execution::Result& result)
                                                {
                                                    {
                                                        std::lock_guard<std::mutex> lock(wait->mutex);
                                                        wait->result = result;
                                                        wait->done = true;
                                                    }
                                                    wait->condition.notify_all();
                                                });
    }
    catch (...)
    {
        return {kStatusFailed, "Could not queue execution"};
    }

    Execution::Result result;
    {
        std::unique_lock<std::mutex> lock(wait->mutex);
        if (!wait->condition.wait_for(lock, std::chrono::milliseconds(kServerWaitTimeoutMs),
                                      [&wait] { return wait->done; }))
            return {kStatusQueued, "Queued (waiting for game thread)"};
        result = wait->result;
    }

    switch (result.code)
    {
    case Execution::ResultCode::Success:
        return {kStatusSuccess, "Compiled and scheduled"};
    case Execution::ResultCode::CompileFailed:
        return {kStatusFailed, "Compile error: " + (result.error.empty() ? "compilation failed" : result.error)};
    case Execution::ResultCode::LoadFailed:
        return {kStatusFailed, "Load error: " + (result.error.empty() ? "bytecode load failed" : result.error)};
    case Execution::ResultCode::RuntimeFailed:
        return {kStatusFailed, "Execution error: " + (result.error.empty() ? "execution failed" : result.error)};
    case Execution::ResultCode::Cancelled:
        return {kStatusFailed, "Cancelled: " + (result.error.empty() ? "execution cancelled" : result.error)};
    case Execution::ResultCode::InvalidState:
        return {kStatusFailed,
                "Execution unavailable: " + (result.error.empty() ? "Lua state unavailable" : result.error)};
    }
    return {kStatusFailed, "Unknown execution result"};
}

std::pair<uint32_t, std::string> ExecuteOnLocalInstance(const std::string& script)
{
    // One bad request must degrade to a failed result for that caller only;
    // the control listener keeps serving the other instances.
    try
    {
        return ExecuteOnLocalInstanceImpl(script);
    }
    catch (const std::exception& error)
    {
        return {kStatusFailed, std::string("Execution request failed: ") + error.what()};
    }
    catch (...)
    {
        return {kStatusFailed, "Execution request failed"};
    }
}

void HandleControlConnectionImpl(ManagerState* state, SOCKET client)
{
    struct ConnectionGuard
    {
        SOCKET socket;
        ~ConnectionGuard()
        {
            if (socket != INVALID_SOCKET)
                closesocket(socket);
            g_activeConnections.fetch_sub(1, std::memory_order_relaxed);
        }
    } guard{client};

    SetSocketTimeouts(client, kServerRequestTimeoutMs, kServerRequestTimeoutMs);

    char receivedToken[kTokenLength]{};
    if (!RecvExact(client, receivedToken, sizeof(receivedToken)))
        return;
    if (!TokenMatches(state->self.token, receivedToken))
    {
        LOGF("Instances", "Rejected control connection with a bad token");
        return;
    }

    uint32_t magic = 0;
    uint32_t command = 0;
    uint64_t requestId = 0;
    uint32_t payloadLength = 0;
    if (!ReadBE32(client, magic) || magic != kRequestMagic)
        return;
    if (!ReadBE32(client, command) || !ReadBE64(client, requestId) || !ReadBE32(client, payloadLength))
        return;

    if (command == kCommandPing)
    {
        if (payloadLength != 0)
        {
            SendControlResponse(client, requestId, kStatusRejected, "Ping takes no payload");
            return;
        }
        int ordinal = 0;
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            ordinal = state->self.ordinal;
        }
        nlohmann::json info;
        info["ok"] = true;
        info["instanceId"] = state->self.id;
        info["pid"] = state->self.pid;
        info["port"] = state->self.port;
        info["ordinal"] = ordinal;
        info["version"] = ModuleInfo::Version;
        SendControlResponse(client, requestId, kStatusSuccess, info.dump());
        return;
    }
    if (command != kCommandExecute)
    {
        SendControlResponse(client, requestId, kStatusRejected, "Unsupported command");
        return;
    }
    if (payloadLength == 0)
    {
        SendControlResponse(client, requestId, kStatusFailed, "Empty script");
        return;
    }
    if (payloadLength > kMaxPayloadBytes)
    {
        SendControlResponse(client, requestId, kStatusFailed, "Script exceeds 8 MB limit");
        return;
    }

    std::string payload(payloadLength, '\0');
    if (!RecvExact(client, payload.data(), payload.size()))
        return;

    uint32_t status = kStatusFailed;
    std::string message;
    bool duplicate = false;
    {
        std::lock_guard<std::mutex> lock(state->recentMutex);
        const auto existing = state->recent.find(requestId);
        if (existing != state->recent.end())
        {
            duplicate = true;
            status = existing->second.status;
            message = existing->second.message;
            if (status == kStatusInFlight)
            {
                status = kStatusRejected;
                message = "Duplicate request ignored (already in progress)";
            }
        }
        else
        {
            state->recent.emplace(requestId, CachedResponse{kStatusInFlight, {}});
            state->recentOrder.push_back(requestId);
            while (state->recentOrder.size() > kMaxRecentRequests)
            {
                state->recent.erase(state->recentOrder.front());
                state->recentOrder.pop_front();
            }
        }
    }

    if (!duplicate)
    {
        const auto result = ExecuteOnLocalInstance(payload);
        status = result.first;
        message = result.second;
        std::lock_guard<std::mutex> lock(state->recentMutex);
        const auto entry = state->recent.find(requestId);
        if (entry != state->recent.end())
        {
            entry->second.status = status;
            entry->second.message = message;
        }
    }

    SendControlResponse(client, requestId, status, message);
}

void HandleControlConnection(ManagerState* state, SOCKET client)
{
    try
    {
        HandleControlConnectionImpl(state, client);
    }
    catch (const std::exception& error)
    {
        LOGF("Instances", "Control request failed: %s", error.what());
    }
    catch (...)
    {
        LOGF("Instances", "Control request failed with an unknown exception");
    }
}

void ControlServerLoop(ManagerState* state)
{
    SOCKET listenSocket = state->listenSocket;
    while (true)
    {
        Health::Heartbeat("Instances");
        SOCKET client = accept(listenSocket, nullptr, nullptr);
        if (client == INVALID_SOCKET)
        {
            const int errorCode = WSAGetLastError();
            if (errorCode == WSAENOTSOCK || errorCode == WSAEINVAL || errorCode == WSAEBADF)
            {
                closesocket(listenSocket);
                listenSocket = INVALID_SOCKET;
                while (listenSocket == INVALID_SOCKET)
                {
                    Sleep(1000);
                    Health::Heartbeat("Instances");
                    sockaddr_in address{};
                    address.sin_family = AF_INET;
                    address.sin_port = 0;
                    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                    SOCKET fresh = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
                    if (fresh == INVALID_SOCKET)
                        continue;
                    BOOL exclusive = TRUE;
                    setsockopt(fresh, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive),
                               sizeof(exclusive));
                    if (bind(fresh, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == SOCKET_ERROR ||
                        listen(fresh, SOMAXCONN) == SOCKET_ERROR)
                    {
                        closesocket(fresh);
                        continue;
                    }
                    sockaddr_in bound{};
                    int boundLength = sizeof(bound);
                    if (getsockname(fresh, reinterpret_cast<sockaddr*>(&bound), &boundLength) == SOCKET_ERROR)
                    {
                        closesocket(fresh);
                        continue;
                    }
                    listenSocket = fresh;
                    {
                        std::lock_guard<std::mutex> lock(state->mutex);
                        state->listenSocket = listenSocket;
                        state->self.port = ntohs(bound.sin_port);
                    }
                    WriteRegistration(*state);
                    LOGF("Instances", "Control listener recreated on %s:%u", ModuleInfo::CommHost,
                         static_cast<unsigned>(state->self.port));
                    Health::SetComponent("Instances", true, "control listener recreated");
                }
                continue;
            }
            Sleep(50);
            continue;
        }

        if (g_activeConnections.fetch_add(1, std::memory_order_relaxed) >= kMaxConcurrentConnections)
        {
            g_activeConnections.fetch_sub(1, std::memory_order_relaxed);
            closesocket(client);
            continue;
        }

        try
        {
            std::thread(HandleControlConnection, state, client).detach();
        }
        catch (...)
        {
            g_activeConnections.fetch_sub(1, std::memory_order_relaxed);
            closesocket(client);
        }
    }
}

void DispatchLocalWorker(ManagerState* state, std::shared_ptr<Instances::DispatchBatch> batch, size_t index,
                         std::shared_ptr<const std::string> payload)
{
    try
    {
        SetRunStatus(*state, batch, index, Instances::RunStatus::Running, "Dispatching locally",
                     "Dispatching through the local task scheduler");
        task_scheduler::RequestExecutionTracked(
            *payload,
            [state, batch, index](const Execution::Result& result)
            {
                try
                {
                    switch (result.code)
                    {
                    case Execution::ResultCode::Success:
                        SetRunStatus(*state, batch, index, Instances::RunStatus::Success, "Compiled and scheduled",
                                     "Execution scheduled on game thread");
                        break;
                    case Execution::ResultCode::CompileFailed:
                        SetRunStatus(*state, batch, index, Instances::RunStatus::Failed,
                                     "Compile error: " + (result.error.empty() ? "compilation failed" : result.error),
                                     "Compile error: " + (result.error.empty() ? "compilation failed" : result.error),
                                     true);
                        break;
                    case Execution::ResultCode::LoadFailed:
                        SetRunStatus(*state, batch, index, Instances::RunStatus::Failed,
                                     "Load error: " + (result.error.empty() ? "bytecode load failed" : result.error),
                                     "Load error: " + (result.error.empty() ? "bytecode load failed" : result.error),
                                     true);
                        break;
                    case Execution::ResultCode::RuntimeFailed:
                        SetRunStatus(*state, batch, index, Instances::RunStatus::Failed,
                                     "Execution error: " + (result.error.empty() ? "execution failed" : result.error),
                                     "Execution error: " + (result.error.empty() ? "execution failed" : result.error),
                                     true);
                        break;
                    case Execution::ResultCode::Cancelled:
                        SetRunStatus(*state, batch, index, Instances::RunStatus::Failed,
                                     "Cancelled: " + (result.error.empty() ? "execution cancelled" : result.error),
                                     "Cancelled: " + (result.error.empty() ? "execution cancelled" : result.error),
                                     true);
                        break;
                    case Execution::ResultCode::InvalidState:
                        SetRunStatus(
                            *state, batch, index, Instances::RunStatus::Failed,
                            "Execution unavailable: " + (result.error.empty() ? "Lua state unavailable" : result.error),
                            "Execution unavailable: " + (result.error.empty() ? "Lua state unavailable" : result.error),
                            true);
                        break;
                    }
                }
                catch (...)
                {
                }
            });
    }
    catch (const std::exception& error)
    {
        SetRunStatus(*state, batch, index, Instances::RunStatus::Failed,
                     std::string("Could not queue execution: ") + error.what(), "Local dispatch failed", true);
    }
    catch (...)
    {
        SetRunStatus(*state, batch, index, Instances::RunStatus::Failed, "Could not queue execution",
                     "Local dispatch failed", true);
    }
}

void DispatchRemoteWorker(ManagerState* state, std::shared_ptr<Instances::DispatchBatch> batch, size_t index,
                          std::shared_ptr<const std::string> payload, Instances::InstanceInfo target)
{
    const std::string endpoint = EndpointString(target);
    try
    {
        SetRunStatus(*state, batch, index, Instances::RunStatus::Sending, "Connecting",
                     "Connecting to instance " + endpoint);
        const uint64_t requestId = NextRequestId(*state);
        uint32_t status = kStatusFailed;
        std::string message;
        bool transportOk = false;
        try
        {
            transportOk = SendExecuteToInstance(target, *payload, requestId, status, message);
        }
        catch (const std::exception& error)
        {
            transportOk = false;
            message = std::string("Transport error: ") + error.what();
        }
        catch (...)
        {
            transportOk = false;
            message = "Transport error";
        }

        if (!transportOk)
        {
            if (message.empty())
                message = "Connection failed";
            SetRunStatus(*state, batch, index, Instances::RunStatus::Failed, message, "Failed: " + message, true);
            return;
        }

        if (status == kStatusSuccess)
        {
            if (message.empty())
                message = "Compiled and scheduled";
            SetRunStatus(*state, batch, index, Instances::RunStatus::Success, message, "Success: " + message);
        }
        else if (status == kStatusQueued)
        {
            if (message.empty())
                message = "Queued (waiting for game thread)";
            SetRunStatus(*state, batch, index, Instances::RunStatus::Queued, message, "Queued: " + message);
        }
        else if (status == kStatusFailed || status == kStatusRejected)
        {
            if (message.empty())
                message = "Remote execution failed";
            SetRunStatus(*state, batch, index, Instances::RunStatus::Failed, message, "Failed: " + message, true);
        }
        else
        {
            char detail[96]{};
            snprintf(detail, sizeof(detail), "Unexpected response status %u", static_cast<unsigned>(status));
            SetRunStatus(*state, batch, index, Instances::RunStatus::Failed, detail, detail, true);
        }
    }
    catch (const std::exception& error)
    {
        SetRunStatus(*state, batch, index, Instances::RunStatus::Failed, std::string("Dispatch error: ") + error.what(),
                     "Remote dispatch error", true);
    }
    catch (...)
    {
        SetRunStatus(*state, batch, index, Instances::RunStatus::Failed, "Dispatch error", "Remote dispatch error",
                     true);
    }
}

void InitializeImpl()
{
    ManagerState& state = *State();

    WSADATA wsa{};
    const bool winsockReady = WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
    if (!winsockReady)
        LOGF("Instances", "WSAStartup failed; control server disabled");

    state.registryDir = GetRegistryDirectory();
    {
        std::error_code ec;
        std::filesystem::create_directories(state.registryDir, ec);
        if (ec)
            LOGF("Instances", "Could not create registry directory: %s", ec.message().c_str());
    }

    state.self = {};
    state.self.id = std::string();
    state.self.pid = GetCurrentProcessId();
    state.self.createdMs = NowUnixMs();
    state.self.processStart = GetProcessStartStamp(GetCurrentProcess());
    state.self.token = GenerateToken();
    state.self.id = GenerateInstanceId(state.self.pid, state.self.createdMs, state.self.token);
    state.self.ordinal = 1;
    state.self.isSelf = true;
    uint64_t requestSeed = state.self.createdMs * 0x9E3779B97F4A7C15ull ^
                           (static_cast<uint64_t>(state.self.pid) << 32) ^
                           static_cast<uint64_t>(std::hash<std::string>{}(state.self.token));
    state.nextRequestSeq.store(requestSeed | 1ull, std::memory_order_relaxed);

    SOCKET listenSocket = INVALID_SOCKET;
    if (winsockReady)
    {
        listenSocket = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listenSocket != INVALID_SOCKET)
        {
            BOOL exclusive = TRUE;
            setsockopt(listenSocket, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive),
                       sizeof(exclusive));
            sockaddr_in address{};
            address.sin_family = AF_INET;
            address.sin_port = 0; // ephemeral loopback port assigned by the OS
            address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

            if (bind(listenSocket, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == SOCKET_ERROR ||
                listen(listenSocket, SOMAXCONN) == SOCKET_ERROR)
            {
                LOGF("Instances", "Control socket bind/listen failed: %d", WSAGetLastError());
                closesocket(listenSocket);
                listenSocket = INVALID_SOCKET;
            }
            else
            {
                sockaddr_in bound{};
                int boundLength = sizeof(bound);
                if (getsockname(listenSocket, reinterpret_cast<sockaddr*>(&bound), &boundLength) == SOCKET_ERROR)
                {
                    LOGF("Instances", "getsockname failed: %d", WSAGetLastError());
                    closesocket(listenSocket);
                    listenSocket = INVALID_SOCKET;
                }
                else
                {
                    state.self.port = ntohs(bound.sin_port);
                }
            }
        }
        else
        {
            LOGF("Instances", "Control socket creation failed: %d", WSAGetLastError());
        }
    }

    state.listenSocket = listenSocket;
    if (state.self.port != 0)
    {
        state.selfPath = state.registryDir / (state.self.id + ".json");
        if (WriteRegistration(state))
            LOGF("Instances", "Registered %s pid=%lu control=%s:%u", state.self.id.c_str(),
                 static_cast<unsigned long>(state.self.pid), ModuleInfo::CommHost,
                 static_cast<unsigned>(state.self.port));
        else
            LOGF("Instances", "Could not write instance registration file");
    }
    else
    {
        LOGF("Instances", "Running without a control listener; local execution remains available");
    }

    {
        std::lock_guard<std::mutex> lock(state.mutex);
        state.snapshot.clear();
        state.snapshot.push_back(state.self);
    }

    RefreshSnapshot(state);

    if (state.listenSocket != INVALID_SOCKET)
    {
        std::thread(ControlServerLoop, &state).detach();
        Health::SetComponent("Instances", true, "control listener ready");
    }
    else
    {
        Health::SetComponent("Instances", true, "registry only (no control listener)");
    }
    std::thread(RegistryWatcherLoop, &state).detach();

    g_initialized.store(true, std::memory_order_release);
}
} // namespace

namespace Instances
{
const char* RunStatusLabel(RunStatus status)
{
    switch (status)
    {
    case RunStatus::Pending:
        return "Pending";
    case RunStatus::Sending:
        return "Sending";
    case RunStatus::Running:
        return "Running";
    case RunStatus::Success:
        return "Success";
    case RunStatus::Failed:
        return "Failed";
    case RunStatus::Queued:
        return "Queued";
    }
    return "Unknown";
}

void Initialize()
{
    static std::once_flag once;
    std::call_once(once, []() { InitializeImpl(); });
}

bool IsInitialized()
{
    return g_initialized.load(std::memory_order_acquire);
}

InstanceInfo GetSelf()
{
    ManagerState& state = *State();
    std::lock_guard<std::mutex> lock(state.mutex);
    return state.self;
}

std::vector<InstanceInfo> GetInstances()
{
    ManagerState& state = *State();
    std::lock_guard<std::mutex> lock(state.mutex);
    return state.snapshot;
}

size_t ConnectedCount()
{
    ManagerState& state = *State();
    std::lock_guard<std::mutex> lock(state.mutex);
    return state.snapshot.size();
}

void UpdateSelfSession(const std::string& username, uint64_t placeId, const std::string& jobId)
{
    if (!IsInitialized())
        Initialize();
    ManagerState& state = *State();
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        if (state.self.username != username || state.self.placeId != placeId || state.self.jobId != jobId)
        {
            state.self.username = username;
            state.self.placeId = placeId;
            state.self.jobId = jobId;
            for (auto& info : state.snapshot)
            {
                if (info.id == state.self.id)
                {
                    info.username = username;
                    info.placeId = placeId;
                    info.jobId = jobId;
                }
            }
            changed = true;
        }
    }
    if (changed)
        WriteRegistration(state);
}

static uint64_t DispatchScriptImpl(const std::string& script, DispatchMode mode,
                                   const std::vector<std::string>* explicitTargets)
{
    if (script.empty())
        return 0;
    if (!IsInitialized())
        Initialize();

    ManagerState& state = *State();
    auto payload = std::make_shared<const std::string>(script);

    std::vector<InstanceInfo> targets;
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        if (mode == DispatchMode::All)
        {
            targets = state.snapshot;
        }
        else if (mode == DispatchMode::Selected && explicitTargets)
        {
            std::unordered_set<std::string> wanted(explicitTargets->begin(), explicitTargets->end());
            for (const auto& info : state.snapshot)
            {
                if (wanted.count(info.id) > 0)
                    targets.push_back(info);
            }
            if (wanted.count(state.self.id) > 0)
            {
                bool hasSelfInTargets = false;
                for (const auto& t : targets)
                {
                    if (t.id == state.self.id)
                    {
                        hasSelfInTargets = true;
                        break;
                    }
                }
                if (!hasSelfInTargets)
                {
                    InstanceInfo self = state.self;
                    self.isSelf = true;
                    targets.push_back(std::move(self));
                }
            }
        }

        bool hasSelf = false;
        for (auto& target : targets)
        {
            if (target.id == state.self.id)
            {
                target = state.self;
                target.isSelf = true;
                hasSelf = true;
            }
            else
            {
                target.isSelf = false;
            }
        }

        if (mode == DispatchMode::Current)
        {
            targets.clear();
            InstanceInfo self = state.self;
            self.isSelf = true;
            targets.push_back(std::move(self));
        }
        else if (mode == DispatchMode::All && !hasSelf)
        {
            InstanceInfo self = state.self;
            self.isSelf = true;
            targets.push_back(std::move(self));
        }
    }

    if (targets.empty())
        return 0;

    // A batch targets each instance id at most once, regardless of registry
    // duplicates or stale snapshot entries.
    std::vector<InstanceInfo> uniqueTargets;
    uniqueTargets.reserve(targets.size());
    std::unordered_set<std::string> seen;
    for (const auto& target : targets)
    {
        if (target.id.empty())
            continue;
        if (seen.insert(target.id).second)
            uniqueTargets.push_back(target);
    }
    targets.swap(uniqueTargets);

    auto batch = std::make_shared<DispatchBatch>();
    batch->batchId = state.nextBatchId.fetch_add(1, std::memory_order_relaxed);
    batch->mode = mode;
    batch->targetCount = static_cast<uint32_t>(targets.size());
    batch->payloadBytes = script.size();
    batch->startedMs = NowUnixMs();
    batch->instances.resize(targets.size());
    LOG_INFO("Instances", "Dispatch batch #%llu: %u target(s), %zu bytes",
             static_cast<unsigned long long>(batch->batchId), batch->targetCount, batch->payloadBytes);

    const std::string initialTimestamp = ClockTimestamp();
    for (size_t i = 0; i < targets.size(); ++i)
    {
        const InstanceInfo& target = targets[i];
        InstanceRunState& run = batch->instances[i];
        run.instanceId = target.id;
        run.ordinal = target.ordinal;
        run.pid = target.pid;
        run.isSelf = target.isSelf;
        run.username = target.username;
        run.status = RunStatus::Pending;
        run.startedMs = batch->startedMs;
        run.logs.push_back(
            RunLogEntry{initialTimestamp, "Request queued (" + std::to_string(script.size()) + " bytes)", false});
    }

    {
        std::lock_guard<std::mutex> lock(state.mutex);
        state.batches.push_back(batch);
        while (state.batches.size() > kBatchRetention)
            state.batches.pop_front();
    }

    const std::string selfId = state.self.id;
    for (size_t i = 0; i < targets.size(); ++i)
    {
        const InstanceInfo target = targets[i];
        try
        {
            if (target.isSelf || target.id == selfId)
                std::thread(DispatchLocalWorker, &state, batch, i, payload).detach();
            else
                std::thread(DispatchRemoteWorker, &state, batch, i, payload, target).detach();
        }
        catch (const std::exception& error)
        {
            SetRunStatus(state, batch, i, RunStatus::Failed, std::string("Could not start worker: ") + error.what(),
                         "Worker start failed", true);
        }
        catch (...)
        {
            SetRunStatus(state, batch, i, RunStatus::Failed, "Could not start worker", "Worker start failed", true);
        }
    }

    return batch->batchId;
}

uint64_t DispatchScript(const std::string& script, DispatchMode mode)
{
    return DispatchScriptImpl(script, mode, nullptr);
}

uint64_t DispatchScriptToTargets(const std::string& script, const std::vector<std::string>& targetIds)
{
    return DispatchScriptImpl(script, DispatchMode::Selected, &targetIds);
}

std::vector<DispatchBatch> GetBatches()
{
    ManagerState& state = *State();
    std::lock_guard<std::mutex> lock(state.mutex);
    std::vector<DispatchBatch> out;
    out.reserve(state.batches.size());
    for (const auto& batch : state.batches)
        out.push_back(*batch);
    return out;
}

bool GetLatestBatch(DispatchBatch& out)
{
    ManagerState& state = *State();
    std::lock_guard<std::mutex> lock(state.mutex);
    if (state.batches.empty())
        return false;
    out = *state.batches.back();
    return true;
}

size_t BatchCount()
{
    ManagerState& state = *State();
    std::lock_guard<std::mutex> lock(state.mutex);
    return state.batches.size();
}

bool GetBatchFromLatest(size_t offsetFromLatest, DispatchBatch& out)
{
    ManagerState& state = *State();
    std::lock_guard<std::mutex> lock(state.mutex);
    if (offsetFromLatest >= state.batches.size())
        return false;
    out = *state.batches[state.batches.size() - 1 - offsetFromLatest];
    return true;
}
} // namespace Instances
