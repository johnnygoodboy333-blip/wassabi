#include "core/updater/updater.hpp"

#include "core/diagnostics/log.hpp"
#include "core/features/feature_gates.hpp"
#include "core/module_info.hpp"
#include "core/trust/build_identity.hpp"
#include "core/trust/signature.hpp"

#include <Windows.h>

#include <bcrypt.h>
#include <cpr/cpr.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>
#include <unordered_map>

#pragma comment(lib, "bcrypt.lib")

namespace Updater
{
namespace
{
std::atomic<bool> g_Started{false};
std::atomic<bool> g_Updating{false};
std::mutex g_StatusMutex;
std::string g_StatusMessage;

struct PendingUpdate
{
    bool available = false;
    std::string tagName;
    std::string dllUrl;
    std::string decompilerUrl;
    std::string sigUrl;
    std::string expectedDllSha;
    std::string expectedDecSha;
    std::filesystem::path dllPath;
};

std::mutex g_PendingMutex;
PendingUpdate g_Pending;

void SetStatusMessage(std::string msg)
{
    std::lock_guard<std::mutex> lock(g_StatusMutex);
    g_StatusMessage = std::move(msg);
}

std::filesystem::path CurrentModulePath()
{
    HMODULE mod = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&CurrentModulePath), &mod) ||
        !mod)
    {
        return {};
    }

    wchar_t buf[MAX_PATH] = {};
    const DWORD len = GetModuleFileNameW(mod, buf, MAX_PATH);
    if (len == 0 || len >= MAX_PATH)
        return {};

    std::filesystem::path p(std::wstring(buf, len));
    std::error_code ec;
    if (!std::filesystem::exists(p, ec))
        return {};
    return p;
}

void CleanupOldFiles(const std::filesystem::path& dir)
{
    std::error_code ec;
    for (const wchar_t* name : {L"Module.dll.old", L"Module.dll.tmp", L"decompiler.exe.old", L"decompiler.exe.tmp"})
    {
        const auto target = dir / name;
        if (std::filesystem::exists(target, ec))
            std::filesystem::remove(target, ec);
    }
}

struct Semver
{
    int major = 0;
    int minor = 0;
    int patch = 0;
    bool valid = false;
};

Semver ParseSemver(const std::string& raw)
{
    std::string s = raw;
    if (!s.empty() && (s[0] == 'v' || s[0] == 'V'))
        s.erase(s.begin());

    Semver out{};
    if (sscanf_s(s.c_str(), "%d.%d.%d", &out.major, &out.minor, &out.patch) == 3)
        out.valid = true;
    return out;
}

bool IsNewerVersion(const Semver& remote, const Semver& local)
{
    if (!remote.valid || !local.valid)
        return false;
    if (remote.major != local.major)
        return remote.major > local.major;
    if (remote.minor != local.minor)
        return remote.minor > local.minor;
    return remote.patch > local.patch;
}

bool IsSameVersion(const Semver& remote, const Semver& local)
{
    return remote.valid && local.valid && remote.major == local.major && remote.minor == local.minor &&
           remote.patch == local.patch;
}

std::string Sha256Hex(const void* data, size_t size)
{
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    DWORD hashLen = 0;
    DWORD cbData = 0;

    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0)
        return {};

    std::string result;
    if (BCryptGetProperty(alg, BCRYPT_HASH_LENGTH, reinterpret_cast<PUCHAR>(&hashLen), sizeof(hashLen), &cbData, 0) ==
            0 &&
        hashLen == 32 && BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) == 0)
    {
        if (BCryptHashData(hash, reinterpret_cast<PUCHAR>(const_cast<void*>(data)), static_cast<ULONG>(size), 0) == 0)
        {
            std::array<unsigned char, 32> digest{};
            if (BCryptFinishHash(hash, digest.data(), hashLen, 0) == 0)
            {
                static constexpr char kHex[] = "0123456789abcdef";
                result.reserve(64);
                for (unsigned char b : digest)
                {
                    result.push_back(kHex[(b >> 4) & 0xF]);
                    result.push_back(kHex[b & 0xF]);
                }
            }
        }
        BCryptDestroyHash(hash);
    }

    BCryptCloseAlgorithmProvider(alg, 0);
    return result;
}

std::string FileSha256Hex(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in)
        return {};
    const auto sz = in.tellg();
    if (sz <= 0)
        return {};
    std::string buf(static_cast<size_t>(sz), '\0');
    in.seekg(0);
    if (!in.read(buf.data(), sz))
        return {};
    return Sha256Hex(buf.data(), buf.size());
}

std::unordered_map<std::string, std::string> ParseSha256Sums(const std::string& body)
{
    std::unordered_map<std::string, std::string> map;
    std::istringstream iss(body);
    std::string line;
    while (std::getline(iss, line))
    {
        std::istringstream ls(line);
        std::string hash, name;
        if (ls >> hash >> name)
        {
            std::transform(hash.begin(), hash.end(), hash.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (hash.size() == 64)
                map[name] = hash;
        }
    }
    return map;
}

bool DownloadAndSwap(const std::filesystem::path& targetPath, const std::string& url, const std::string& expectedSha,
                     const std::string& sigUrl = {})
{
    const cpr::Response res =
        cpr::Get(cpr::Url{url}, cpr::Header{{"User-Agent", ModuleInfo::UpdaterUserAgent}}, cpr::Timeout{60000});
    if (res.status_code != 200 || res.text.empty())
    {
        LOGF("Updater", "Download failed for %s (status=%ld)", url.c_str(), res.status_code);
        return false;
    }

    if (!expectedSha.empty())
    {
        const std::string actualSha = Sha256Hex(res.text.data(), res.text.size());
        if (actualSha != expectedSha)
        {
            LOGF("Updater", "SHA-256 mismatch for %s (expected=%s actual=%s)", url.c_str(), expectedSha.c_str(),
                 actualSha.c_str());
            return false;
        }
    }

    if (!sigUrl.empty())
    {
        const cpr::Response sigRes =
            cpr::Get(cpr::Url{sigUrl}, cpr::Header{{"User-Agent", ModuleInfo::UpdaterUserAgent}}, cpr::Timeout{15000});
        if (sigRes.status_code != 200 || sigRes.text.empty())
        {
            LOGF("Updater", "Release signature download failed for %s (status=%ld)", sigUrl.c_str(),
                 sigRes.status_code);
            return false;
        }
        const Signature::VerificationResult verify = Signature::VerifyFileWithSidecar(res.text, sigRes.text);
        if (!verify.valid)
        {
            LOGF("Updater", "Release signature rejected: %s", verify.reason.c_str());
            return false;
        }
        LOGF("Updater", "Release signature verified (build=%s)", verify.buildId.c_str());
    }

    const std::filesystem::path tmpPath = targetPath.wstring() + L".tmp";
    const std::filesystem::path oldPath = targetPath.wstring() + L".old";

    {
        std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
        if (!out)
        {
            LOGF("Updater", "Failed to open temp file for writing");
            return false;
        }
        out.write(res.text.data(), static_cast<std::streamsize>(res.text.size()));
        if (!out)
        {
            out.close();
            std::error_code ec;
            std::filesystem::remove(tmpPath, ec);
            return false;
        }
    }

    std::error_code ec;
    const bool hadExisting = std::filesystem::exists(targetPath, ec);
    if (hadExisting)
    {
        if (!MoveFileExW(targetPath.c_str(), oldPath.c_str(), MOVEFILE_REPLACE_EXISTING))
        {
            LOGF("Updater", "Failed to rename active binary to .old (err=%lu)", GetLastError());
            std::filesystem::remove(tmpPath, ec);
            return false;
        }
    }

    if (!MoveFileExW(tmpPath.c_str(), targetPath.c_str(), MOVEFILE_REPLACE_EXISTING))
    {
        LOGF("Updater", "Failed to move new binary into place (err=%lu)", GetLastError());
        if (hadExisting)
            MoveFileExW(oldPath.c_str(), targetPath.c_str(), MOVEFILE_REPLACE_EXISTING);
        std::filesystem::remove(tmpPath, ec);
        return false;
    }

    return true;
}

bool ApplyPendingUpdate()
{
    if (!BuildIdentity::Anchors::Updater() || !BuildIdentity::IsTrusted())
    {
        LOG_ERROR("Updater", "Watermark updater anchor failed; refusing to apply update");
        EventLog::Emit("Update", "status=rejected reason=integrity_anchor");
        SetStatusMessage("Update rejected (integrity check failed)");
        return false;
    }

    PendingUpdate pending;
    {
        std::lock_guard<std::mutex> lock(g_PendingMutex);
        if (!g_Pending.available)
            return false;
        pending = g_Pending;
    }

    if (g_Updating.exchange(true))
        return false;

    SetStatusMessage("Updating " + pending.tagName + "...");

    bool ok = DownloadAndSwap(pending.dllPath, pending.dllUrl, pending.expectedDllSha, pending.sigUrl);
    if (ok && !pending.decompilerUrl.empty())
    {
        const std::filesystem::path decPath = pending.dllPath.parent_path() / ModuleInfo::DecompilerFileNameW;
        const std::string currentDecSha = FileSha256Hex(decPath);
        if (pending.expectedDecSha.empty() || currentDecSha != pending.expectedDecSha)
            DownloadAndSwap(decPath, pending.decompilerUrl, pending.expectedDecSha);
    }

    if (ok)
    {
        {
            std::lock_guard<std::mutex> lock(g_PendingMutex);
            g_Pending.available = false;
        }
        LOGF("Updater", "Updated SherSploitt to %s; restart Roblox to apply", pending.tagName.c_str());
        SetStatusMessage("Update " + pending.tagName + " ready (restart)");
        EventLog::Emit("Update", "status=applied tag=" + pending.tagName);
    }
    else
    {
        SetStatusMessage("Update " + pending.tagName + " failed");
        EventLog::Emit("Update", "status=apply_failed tag=" + pending.tagName);
    }

    g_Updating.store(false);
    return ok;
}

void RunUpdateCheck()
{
    const std::filesystem::path dllPath = CurrentModulePath();
    if (dllPath.empty())
    {
        LOGF("Updater", "Skipping auto-update: module path unavailable on disk");
        EventLog::Emit("Update", "status=skipped reason=module_path_unavailable");
        return;
    }

    const std::filesystem::path dir = dllPath.parent_path();
    CleanupOldFiles(dir);

    const Semver localVer = ParseSemver(ModuleInfo::Version);
    const cpr::Response apiRes =
        cpr::Get(cpr::Url{ModuleInfo::AutoUpdateUrl},
                 cpr::Header{{"User-Agent", ModuleInfo::UpdaterUserAgent}, {"Accept", "application/vnd.github+json"}},
                 cpr::Timeout{10000});

    if (apiRes.status_code != 200 || apiRes.text.empty())
    {
        LOGF("Updater", "Release check failed (status=%ld)", apiRes.status_code);
        EventLog::Emit("Update", "status=check_failed http_status=" + std::to_string(apiRes.status_code));
        return;
    }

    nlohmann::json release;
    try
    {
        release = nlohmann::json::parse(apiRes.text);
    }
    catch (...)
    {
        LOGF("Updater", "Failed to parse GitHub release JSON");
        EventLog::Emit("Update", "status=parse_failed");
        return;
    }

    const std::string tagName = release.value("tag_name", "");
    const Semver remoteVer = ParseSemver(tagName);
    const bool newerVersion = IsNewerVersion(remoteVer, localVer);
    const bool sameVersion = IsSameVersion(remoteVer, localVer);
    if (!newerVersion && !sameVersion)
    {
        LOGF("Updater", "Up to date (local=%s latest=%s)", ModuleInfo::Version, tagName.c_str());
        EventLog::Emit("Update", std::string("status=up_to_date local=") + ModuleInfo::Version + " latest=" + tagName);
        return;
    }

    std::string dllUrl;
    std::string decompilerUrl;
    std::string sumsUrl;
    std::string sigUrl;
    if (release.contains("assets") && release["assets"].is_array())
    {
        for (const auto& asset : release["assets"])
        {
            const std::string name = asset.value("name", "");
            const std::string url = asset.value("browser_download_url", "");
            if (name == ModuleInfo::ModuleAssetName)
                dllUrl = url;
            else if (name == ModuleInfo::DecompilerAssetName)
                decompilerUrl = url;
            else if (name == ModuleInfo::ChecksumsAssetName)
                sumsUrl = url;
            else if (name == Signature::SidecarAssetName)
                sigUrl = url;
        }
    }

    if (dllUrl.empty())
    {
        LOGF("Updater", "Release %s has no %s asset", tagName.c_str(), ModuleInfo::ModuleAssetName);
        EventLog::Emit("Update", "status=missing_asset tag=" + tagName);
        return;
    }

    std::unordered_map<std::string, std::string> sums;
    if (!sumsUrl.empty())
    {
        const cpr::Response sumsRes =
            cpr::Get(cpr::Url{sumsUrl}, cpr::Header{{"User-Agent", ModuleInfo::UpdaterUserAgent}}, cpr::Timeout{10000});
        if (sumsRes.status_code == 200)
            sums = ParseSha256Sums(sumsRes.text);
    }

    const std::string expectedDllSha =
        sums.count(ModuleInfo::ModuleAssetName) ? sums[ModuleInfo::ModuleAssetName] : std::string{};
    const std::string expectedDecSha =
        sums.count(ModuleInfo::DecompilerAssetName) ? sums[ModuleInfo::DecompilerAssetName] : std::string{};

    if (sameVersion)
    {
        const std::string currentDllSha = FileSha256Hex(dllPath);
        if (expectedDllSha.empty() || currentDllSha.empty() || currentDllSha == expectedDllSha || sigUrl.empty())
        {
            LOGF("Updater", "Up to date (local=%s latest=%s sha=%s sig=%s)", ModuleInfo::Version, tagName.c_str(),
                 currentDllSha.c_str(), sigUrl.empty() ? "missing" : "present");
            EventLog::Emit("Update",
                           std::string("status=up_to_date local=") + ModuleInfo::Version + " latest=" + tagName);
            return;
        }
        LOGF("Updater", "Newer build detected for %s (local_sha=%s remote_sha=%s)", tagName.c_str(),
             currentDllSha.c_str(), expectedDllSha.c_str());
    }

    if (sigUrl.empty())
    {
        LOGF("Updater", "Release %s has no %s asset; refusing unverified update", tagName.c_str(),
             Signature::SidecarAssetName);
        EventLog::Emit("Update", "status=rejected reason=missing_signature tag=" + tagName);
        SetStatusMessage("Update " + tagName + " rejected (missing signature)");
        return;
    }

    {
        std::lock_guard<std::mutex> lock(g_PendingMutex);
        g_Pending.available = true;
        g_Pending.tagName = tagName;
        g_Pending.dllUrl = dllUrl;
        g_Pending.decompilerUrl = decompilerUrl;
        g_Pending.sigUrl = sigUrl;
        g_Pending.expectedDllSha = expectedDllSha;
        g_Pending.expectedDecSha = expectedDecSha;
        g_Pending.dllPath = dllPath;
    }

    if (FeatureGates::AutoUpdateEnabled())
    {
        EventLog::Emit("Update", "status=available tag=" + tagName + " auto_update=true");
        ApplyPendingUpdate();
    }
    else
    {
        LOGF("Updater", "Update %s available (auto-update disabled)", tagName.c_str());
        SetStatusMessage("Update " + tagName + " available");
        EventLog::Emit("Update", "status=available tag=" + tagName + " auto_update=false");
    }
}
} // namespace

void StartBackgroundCheck()
{
    if (g_Started.exchange(true))
        return;

    std::thread(
        []()
        {
            try
            {
                RunUpdateCheck();
            }
            catch (...)
            {
                LOGF("Updater", "Unhandled exception during update check");
                EventLog::Emit("Update", "status=exception");
            }
        })
        .detach();
}

std::string GetStatusMessage()
{
    std::lock_guard<std::mutex> lock(g_StatusMutex);
    return g_StatusMessage;
}

bool IsUpdateAvailable()
{
    std::lock_guard<std::mutex> lock(g_PendingMutex);
    return g_Pending.available;
}

bool IsUpdating()
{
    return g_Updating.load();
}

std::string GetAvailableVersion()
{
    std::lock_guard<std::mutex> lock(g_PendingMutex);
    return g_Pending.available ? g_Pending.tagName : std::string{};
}

void TriggerUpdate(bool applyIfFound)
{
    if (g_Updating.load())
        return;

    std::thread(
        [applyIfFound]()
        {
            try
            {
                if (IsUpdateAvailable())
                {
                    if (applyIfFound)
                        ApplyPendingUpdate();
                    return;
                }
                SetStatusMessage("Checking for updates...");
                RunUpdateCheck();
                if (!IsUpdateAvailable() && GetStatusMessage() == "Checking for updates...")
                    SetStatusMessage("Up to date");
                else if (applyIfFound && IsUpdateAvailable())
                    ApplyPendingUpdate();
            }
            catch (...)
            {
                LOGF("Updater", "Unhandled exception during manual update");
                g_Updating.store(false);
            }
        })
        .detach();
}
} // namespace Updater
