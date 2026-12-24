#include "client/env/hooks/hooks.hpp"

#include "client/env/libs/closures/closures.hpp"
#include "client/env/libs/http/http.hpp"
#include "client/env/libs/misc/misc.hpp"
#include "client/env/libs/oth/oth.hpp"
#include "client/env/libs/reflection/reflection.hpp"
#include "client/env/libs/signals/signals.hpp"
#include "core/globals.hpp"

#include <lapi.h>
#include <ldebug.h>
#include <lgc.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

lua_CFunction original_index = nullptr;
lua_CFunction original_newindex = nullptr;
lua_CFunction original_namecall = nullptr;
static const char g_NativeInstanceIndexKey = 0;

static std::string AsciiLowerCopy(std::string_view value)
{
    std::string out;
    out.reserve(value.size());
    for (unsigned char c : value)
        out.push_back(static_cast<char>(c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c));
    return out;
}

static const std::vector<const char*> blocked_func_names = {
    //   "Load", dude, it isnt malicious
    "OpenScreenshotsFolder",
    "OpenVideosFolder",
    "ListFilesInFolderAsync",
    "OpenFileInWebBrowser",
    "OpenFolder",
    "RevealFileInFolder",
    "SendInternalAsync",
    "SendAsync",
    "PromptJoinAsync",
    "AddCoreScriptLocal",
    "SaveScriptProfilingData",
    "GetRobuxBalance",
    "PerformPurchase",
    "PerformPurchaseV2",
    "PerformBulkPurchase",
    "PerformSubscriptionPurchase",
    "PerformSubscriptionPurchaseV2",
    "PerformCancelSubscription",
    "PromptPurchase",
    "PromptProductPurchase",
    "PromptGamePassPurchase",
    "PromptBundlePurchase",
    "PromptBulkPurchase",
    "PromptRobloxPurchase",
    "PromptThirdPartyPurchase",
    "PromptPremiumPurchase",
    "PromptSubscriptionPurchase",
    "PromptCancelSubscription",
    "PromptNativePurchase",
    "PromptNativePurchaseWithLocalPlayer",
    "PromptNativePurchaseWithLocalPlayerWithPaymentSessionId",
    "PromptNativePurchaseWithPaymentSessionId",
    "PromptCollectiblesPurchase",
    "PrepareCollectiblesPurchase",
    "GetUserSubscriptionPaymentHistoryAsync",
    "GetUserSubscriptionDetailsInternalAsync",
    "GetUserSubscriptionStatusAsync",
    "ReportAbuse",
    "ReportAbuseV3",
    "TakeScreenshot",
    "ToggleRecording",
    "OpenBrowserWindow",
    "OpenNativeOverlay",
    "ExecuteJavaScript",
    "ReturnToJavaScript",
    "SendCommand",
    "EmitHybridEvent",
    "OpenWeChatAuthWindow",
    "OpenWindow",
    "OpenWindowV2",
    "MutateWindow",
    "CloseWindow",
    "BroadcastNotification",
    "OpenUrl",
    "DetectUrl",
    "RegisterLuaUrl",
    "StartLuaUrlDelivery",
    "StopLuaUrlDelivery",
    "SwitchToSettingsApp",
    "SupportsSwitchToSettingsApp",
    "GetLastLuaUrl",
    "GetAndClearLastPendingUrl",
    "IsUrlRegistered",
    "StartVideoCaptureAsync",
    "RequestInternal",
    "requestInternal",
    "RequestAsync",
    "GetAsync",
    "PostAsync",
    "GetAsyncFullUrl",
    "PostAsyncFullUrl",
    "RequestLimitedAsync",
    "HttpRequestAsync",
    "GetApiV1",
    "InvokeAsync",
    "RegisterOpenCloud",
    "CaptureScreenshot",
    "CreatePostAsync",
    "DeleteCapture",
    "DeleteCapturesAsync",
    "PromptAgeCheck",
    "GetCaptureFilePathAsync",
    "GetCaptureUploadDataAsync",
    "GetCaptureSizeAsync",
    "GetCaptureStorageSizeAsync",
    "RetrieveCaptures",
    "SaveCaptureToExternalStorage",
    "SaveCapturesToExternalStorageAsync",
    "SaveScreenshotCapture",
    "PromptSaveCapturesToGallery",
    "PromptShareCapture",
    "PostToFeedAsync",
    "Call",
    "GetLast",
    "GetMessageId",
    "GetProtocolMethodRequestMessageId",
    "GetProtocolMethodResponseMessageId",
    "MakeRequest",
    "Publish",
    "PublishProtocolMethodRequest",
    "PublishProtocolMethodResponse",
    "Subscribe",
    "SubscribeToProtocolMethodRequest",
    "SubscribeToProtocolMethodResponse",
    "GetCredentialsHeaders",
    "GetDeviceAccessToken",
    "GetDeviceIntegrityToken",
    "GetDeviceIntegrityTokenYield",
    "NoPromptApplyProfileConfiguration",
    "NoPromptCreateOutfit",
    "NoPromptDeleteOutfit",
    "NoPromptRenameOutfit",
    "NoPromptSaveAvatar",
    "NoPromptSaveAvatarThumbnailCustomization",
    "NoPromptSetFavorite",
    "NoPromptUpdateOutfit",
    "PerformCreateOutfitWithDescription",
    "PerformDeleteOutfit",
    "PerformRenameOutfit",
    "PerformSaveAvatarWithDescription",
    "PerformSetFavorite",
    "PerformUpdateOutfit",
    "PromptCreateOutfit",
    "PromptDeleteOutfit",
    "PromptRenameOutfit",
    "PromptSaveAvatar",
    "PromptSetFavorite",
    "PromptUpdateOutfit",
    "SetAllowInventoryReadAccess",
    "PromptAllowInventoryReadAccess",
    "SignalCreateOutfitFailed",
    "SignalCreateOutfitPermissionDenied",
    "SignalDeleteOutfitFailed",
    "SignalDeleteOutfitPermissionDenied",
    "SignalRenameOutfitFailed",
    "SignalRenameOutfitPermissionDenied",
    "SignalSaveAvatarPermissionDenied",
    "SignalSetFavoriteFailed",
    "SignalSetFavoritePermissionDenied",
    "SignalUpdateOutfitFailed",
    "SignalUpdateOutfitPermissionDenied",
    "GetLocalFileContents",
    "SetBaseUrl",
    "FetchAssetWithFormat",
    "RegisterUGCValidationFunction",
    "PerformManagedUpdate",
    "SetPurchasePromptIsShown",
    "DumpToFileAsync",
    "Run",
    //"OpenInBrowser_DONOTUSE", doesnt exit
    //    "TryInstallPlugin", this aint no studio
    // "PromptImportFile", doesnt exist
    //   "PromptImportFiles", doesnt exist
    // "UninstallPlugin", x2
};
static const std::unordered_set<std::string> blocked_funcs = []
{
    std::unordered_set<std::string> out;
    for (const char* name : blocked_func_names)
        out.insert(AsciiLowerCopy(name));
    return out;
}();

static const std::vector<const char*> blocked_service_names = {
    "BrowserService",      "ScriptContext",  "ScriptProfilerService", "MicroProfilerService", "TestService",
    "StudioService",       "AccountService", "MessageBusService",     "OpenCloudService",     "HttpRbxApiService",
    "AvatarEditorService", "CaptureService", "LinkingService",        "FileManagerService", // wheres PaymentsProtocol
    "TextChatService",     "WebViewService",
};
static const std::unordered_set<std::string> blocked_services = []
{
    std::unordered_set<std::string> out;
    for (const char* name : blocked_service_names)
        out.insert(AsciiLowerCopy(name));
    return out;
}();

namespace
{
constexpr int kBlockListSchemaVersion = 4;

std::shared_mutex g_blockListMutex;
std::set<std::string, std::less<>> g_disabled_funcs;
std::set<std::string, std::less<>> g_disabled_services;
BlockList::Status g_blockListStatus;

// Only entries that can hurt the user start blocked: sandbox escapes, purchases,
// credential and token access, local file reads/writes, screen capture, browser
// and webview windows, silent account changes, abuse reports and authenticated
// Roblox API calls. Everything else stays visible in Settings > Blocklist but
// starts unblocked.
const char* const kDefaultDisabledFuncNames[] = {
    // folder and shell helpers
    "OpenScreenshotsFolder",
    "OpenVideosFolder",
    "ListFilesInFolderAsync",
    "OpenFileInWebBrowser",
    "OpenFolder",
    "RevealFileInFolder",
    // chat and join prompts
    "SendInternalAsync",
    "SendAsync",
    "PromptJoinAsync",
    // read-only URL and capture queries
    "DetectUrl",
    "GetLastLuaUrl",
    "GetAndClearLastPendingUrl",
    "IsUrlRegistered",
    "SupportsSwitchToSettingsApp",
    "SwitchToSettingsApp",
    "GetCaptureUploadDataAsync",
    "GetCaptureSizeAsync",
    "GetCaptureStorageSizeAsync",
    "RetrieveCaptures",
    // prompts the user still has to confirm
    "PromptAgeCheck",
    "PromptCreateOutfit",
    "PromptDeleteOutfit",
    "PromptRenameOutfit",
    "PromptSaveAvatar",
    "PromptSetFavorite",
    "PromptUpdateOutfit",
    "PromptAllowInventoryReadAccess",
    // avatar service failure signals
    "SignalCreateOutfitFailed",
    "SignalCreateOutfitPermissionDenied",
    "SignalDeleteOutfitFailed",
    "SignalDeleteOutfitPermissionDenied",
    "SignalRenameOutfitFailed",
    "SignalRenameOutfitPermissionDenied",
    "SignalSaveAvatarPermissionDenied",
    "SignalSetFavoriteFailed",
    "SignalSetFavoritePermissionDenied",
    "SignalUpdateOutfitFailed",
    "SignalUpdateOutfitPermissionDenied",
};
const char* const kDefaultDisabledServiceNames[] = {
    "FileManagerService",
    "TextChatService",
    "CaptureService",
    // Popular hubs (Infinite Yield and friends) resolve game:GetService for a
    // fixed list of services at load time; when one of them throws, the whole
    // script aborts with "Invalid Service: <name>" before the UI ever opens.
    // Keep these available by default - users can still turn them back on in
    // Settings > Blocklist.
    "AvatarEditorService",
    "LinkingService",
    "BrowserService",
    "FileManagerService",
    "TextChatService",
    "CaptureService",
    "StudioService",
    "MicroProfilerService",
    "TestService",
};

std::filesystem::path BlockListConfigPath()
{
    if (!Shared::workspace_folder.empty())
        return Shared::workspace_folder.parent_path() / "blocklist.json";
    return {};
}

void SaveBlockListConfigLocked()
{
    const auto path = BlockListConfigPath();
    if (path.empty())
        return;
    try
    {
        nlohmann::json root;
        root["schema"] = kBlockListSchemaVersion;
        root["disabled_functions"] = nlohmann::json::array();
        for (const auto& name : g_disabled_funcs)
            root["disabled_functions"].push_back(name);
        root["disabled_services"] = nlohmann::json::array();
        for (const auto& name : g_disabled_services)
            root["disabled_services"].push_back(name);

        std::error_code ec;
        std::filesystem::create_directories(path.parent_path(), ec);
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        if (out)
            out << root.dump(2);
    }
    catch (...)
    {
    }
}

void LoadBlockListConfig()
{
    std::unique_lock<std::shared_mutex> lock(g_blockListMutex);
    g_disabled_funcs.clear();
    g_disabled_services.clear();

    BlockList::Status status;
    status.schemaVersion = kBlockListSchemaVersion;
    int loaded_schema = kBlockListSchemaVersion;
    const auto path = BlockListConfigPath();
    if (!path.empty())
    {
        try
        {
            std::ifstream in(path, std::ios::binary);
            if (in)
            {
                nlohmann::json root;
                try
                {
                    root = nlohmann::json::parse(in);
                }
                catch (...)
                {
                    status.hadInvalid = true;
                    status.note = "invalid JSON; defaults applied";
                    root = nlohmann::json();
                }

                if (!root.is_null())
                {
                    if (!root.is_object())
                    {
                        status.hadInvalid = true;
                        status.note = "root is not an object; defaults applied";
                    }
                    else
                    {
                        loaded_schema = root.value("schema", 0);
                        if (loaded_schema < 0 || loaded_schema > kBlockListSchemaVersion)
                        {
                            status.incompatible = true;
                            status.hadInvalid = true;
                            status.schemaVersion = loaded_schema;
                            status.note = "unsupported schema " + std::to_string(loaded_schema) + " (supported " +
                                          std::to_string(kBlockListSchemaVersion) + "); file left untouched";
                        }
                        else
                        {
                            const auto load =
                                [&](const nlohmann::json& value, std::set<std::string, std::less<>>& target)
                            {
                                if (!value.is_array())
                                {
                                    status.hadInvalid = true;
                                    return;
                                }
                                for (const auto& item : value)
                                {
                                    if (item.is_string())
                                    {
                                        const std::string name = AsciiLowerCopy(item.get<std::string>());
                                        if (!name.empty() && name.size() <= 128)
                                            target.insert(name);
                                        else
                                            status.hadInvalid = true;
                                    }
                                    else
                                    {
                                        status.hadInvalid = true;
                                    }
                                }
                            };
                            if (root.contains("disabled_functions"))
                                load(root["disabled_functions"], g_disabled_funcs);
                            if (root.contains("disabled_services"))
                                load(root["disabled_services"], g_disabled_services);
                        }
                    }
                }
            }
        }
        catch (...)
        {
            status.hadInvalid = true;
            status.note = "failed to read config; defaults applied";
        }
    }

    if (!status.incompatible)
    {
        // Configs older than schema 4 predate the "only dangerous entries start
        // blocked" policy. g_disabled_funcs / g_disabled_services hold entries whose
        // block is disabled (allowed), so make sure every default-dangerous entry
        // is NOT in those sets and therefore starts blocked.
        if (loaded_schema < kBlockListSchemaVersion)
        {
            for (const char* name : kDefaultDisabledFuncNames)
                g_disabled_funcs.erase(AsciiLowerCopy(name));
            for (const char* name : kDefaultDisabledServiceNames)
                g_disabled_services.insert(AsciiLowerCopy(name));
        }
        else if (loaded_schema == 2)
        {
            // Schema 2 predates CaptureService being default-off; keep the rest of
            // the user's explicit service choices intact.
            g_disabled_services.erase("CaptureService");
        }

        // Schemas before 4 were written while AvatarEditorService and friends were
        // hard-blocked, so existing configs carry them as "blocked" even though
        // they are default-off now. Make sure the default-dangerous services stay
        // blocked unless the user explicitly re-enabled the block in a schema >= 4
        // config (Settings > Blocklist).
        if (loaded_schema < kBlockListSchemaVersion)
        {
            for (const char* name : kDefaultDisabledServiceNames)
                g_disabled_services.erase(AsciiLowerCopy(name));
        }

        // Drop names that are not in the current blocklist (e.g. from an older
        // client build) and surface them as conflicts instead of silently keeping
        // dead toggles around.
        for (auto it = g_disabled_funcs.begin(); it != g_disabled_funcs.end();)
        {
            if (blocked_funcs.find(*it) == blocked_funcs.end())
            {
                status.unknownFunctions.push_back(*it);
                it = g_disabled_funcs.erase(it);
            }
            else
            {
                ++it;
            }
        }
        for (auto it = g_disabled_services.begin(); it != g_disabled_services.end();)
        {
            if (blocked_services.find(*it) == blocked_services.end())
            {
                status.unknownServices.push_back(*it);
                it = g_disabled_services.erase(it);
            }
            else
            {
                ++it;
            }
        }

        const bool migrated = loaded_schema < kBlockListSchemaVersion;
        if (migrated || status.hadInvalid || !status.unknownFunctions.empty() || !status.unknownServices.empty())
        {
            status.migrated = migrated;
            status.schemaVersion = kBlockListSchemaVersion;
            SaveBlockListConfigLocked();

            std::string note;
            if (migrated)
                note = "migrated from schema " + std::to_string(loaded_schema) + " to " +
                       std::to_string(kBlockListSchemaVersion);
            if (status.hadInvalid)
                note += (note.empty() ? "" : "; ") + std::string("invalid entries repaired");
            if (!status.unknownFunctions.empty() || !status.unknownServices.empty())
            {
                const size_t unknownCount = status.unknownFunctions.size() + status.unknownServices.size();
                note += (note.empty() ? "" : "; ") + std::string("removed ") + std::to_string(unknownCount) +
                        " unknown entr" + (unknownCount == 1 ? "y" : "ies");
                std::string names;
                size_t shown = 0;
                const auto appendName = [&](const std::string& name)
                {
                    if (shown >= 4)
                        return;
                    if (!names.empty())
                        names += ", ";
                    names += name;
                    ++shown;
                };
                for (const auto& name : status.unknownFunctions)
                    appendName(name);
                for (const auto& name : status.unknownServices)
                    appendName(name);
                if (!names.empty())
                {
                    if (unknownCount > shown)
                        names += ", +" + std::to_string(unknownCount - shown) + " more";
                    note += " (" + names + ")";
                }
            }
            status.note = note;
        }
        else if (status.note.empty())
        {
            status.note = "schema " + std::to_string(kBlockListSchemaVersion) + " ok";
        }
    }

    g_blockListStatus = status;
}

bool IsBlockedFunction(std::string_view name)
{
    const std::string key = AsciiLowerCopy(name);
    if (blocked_funcs.find(key) == blocked_funcs.end())
        return false;
    std::shared_lock<std::shared_mutex> lock(g_blockListMutex);
    return g_disabled_funcs.find(key) == g_disabled_funcs.end();
}

bool IsBlockedService(std::string_view name)
{
    const std::string key = AsciiLowerCopy(name);
    if (blocked_services.find(key) == blocked_services.end())
        return false;
    std::shared_lock<std::shared_mutex> lock(g_blockListMutex);
    return g_disabled_services.find(key) == g_disabled_services.end();
}
} // namespace

namespace BlockList
{
const std::vector<const char*>& Functions()
{
    return blocked_func_names;
}

const std::vector<const char*>& Services()
{
    return blocked_service_names;
}

bool IsFunctionBlocked(std::string_view name)
{
    return IsBlockedFunction(name);
}

bool IsServiceBlocked(std::string_view name)
{
    return IsBlockedService(name);
}

void SetFunctionBlocked(std::string_view name, bool blocked)
{
    const std::string key = AsciiLowerCopy(name);
    if (blocked_funcs.find(key) == blocked_funcs.end())
        return;
    std::unique_lock<std::shared_mutex> lock(g_blockListMutex);
    const bool changed = blocked ? g_disabled_funcs.erase(key) > 0 : g_disabled_funcs.insert(key).second;
    if (changed)
        SaveBlockListConfigLocked();
}

void SetServiceBlocked(std::string_view name, bool blocked)
{
    const std::string key = AsciiLowerCopy(name);
    if (blocked_services.find(key) == blocked_services.end())
        return;
    std::unique_lock<std::shared_mutex> lock(g_blockListMutex);
    const bool changed = blocked ? g_disabled_services.erase(key) > 0 : g_disabled_services.insert(key).second;
    if (changed)
        SaveBlockListConfigLocked();
}

Status GetStatus()
{
    std::shared_lock<std::shared_mutex> lock(g_blockListMutex);
    return g_blockListStatus;
}
} // namespace BlockList

static inline std::string_view sanitize_key_view(const char* str, size_t len, std::string& scratch)
{
    if (!str || len == 0)
        return {};
    if (!std::memchr(str, '\0', len) && !std::memchr(str, '\1', len))
        return std::string_view(str, len);

    scratch.clear();
    scratch.reserve(len);
    for (size_t i = 0; i < len; i++)
    {
        if (str[i] != '\0' && str[i] != '\1')
            scratch += str[i];
    }
    return scratch;
}

static inline bool has_hooked_c_closure()
{
    return Closures::HookedCClosureCount.load(std::memory_order_acquire) > 0;
}

static bool is_executor_state(lua_State* L)
{
    if (!L || !L->userdata)
        return false;

    if (Oth::g_trampolineGameThread.load(std::memory_order_acquire) > 0)
        return false;

    auto* data = static_cast<RobloxExtraSpace*>(L->userdata);

    if (!data->Script.expired())
        return false;

    if (Oth::g_inTrampoline.load(std::memory_order_acquire) && data->Capabilities != Shared::MaxCapabilities)
        return false;

    if (data->Capabilities == Shared::MaxCapabilities)
        return true;

    if (Shared::ExploitThread && L == Shared::ExploitThread)
        return true;
    if (Shared::RobloxState && L->global != Shared::RobloxState->global)
        return false;
    if (L->ci && L->base_ci)
    {
        std::shared_lock<std::shared_mutex> lk(Shared::ExecutorClosuresMutex, std::defer_lock);
        for (CallInfo* ci = L->ci; ci > L->base_ci; --ci)
        {
            if (!ci->func || !ttisfunction(ci->func))
                continue;
            Closure* cl = clvalue(ci->func);
            if (!cl->isC)
            {
                if (cl->l.p && cl->l.p->userdata == &Shared::MaxCapabilities)
                    return true;
            }
            else
            {
                if (!lk.owns_lock())
                    lk.lock();
                if (Shared::ExecutorClosures.contains(cl))
                    return true;
            }
        }
    }

    return false;
}

static int BindToRenderStep_Wrapper(lua_State* L)
{
    Signals::RecordRenderStepBinding(L);
    lua_pushvalue(L, lua_upvalueindex(1));
    lua_insert(L, 1);
    lua_call(L, lua_gettop(L) - 1, LUA_MULTRET);
    return lua_gettop(L);
}

static int UnbindFromRenderStep_Wrapper(lua_State* L)
{
    Signals::ForgetRenderStepBindingByArg(L);
    lua_pushvalue(L, lua_upvalueindex(1));
    lua_insert(L, 1);
    lua_call(L, lua_gettop(L) - 1, LUA_MULTRET);
    return lua_gettop(L);
}

static bool push_executor_method(lua_State* L, std::string_view key)
{
    if (key.empty() || (key[0] != 'H' && key[0] != 'G'))
        return false;

    lua_CFunction function = nullptr;
    const char* registryKey = nullptr;
    const char* debugName = nullptr;
    if (key == "HttpGet")
    {
        function = module::core::environment::c_http::http_get;
        registryKey = "module.instance_method.HttpGet";
        debugName = "HttpGet";
    }
    else if (key == "HttpGetAsync")
    {
        function = module::core::environment::c_http::http_get;
        registryKey = "module.instance_method.HttpGetAsync";
        debugName = "HttpGetAsync";
    }
    else if (key == "HttpPost")
    {
        function = module::core::environment::c_http::http_post;
        registryKey = "module.instance_method.HttpPost";
        debugName = "HttpPost";
    }
    else if (key == "HttpPostAsync")
    {
        function = module::core::environment::c_http::http_post;
        registryKey = "module.instance_method.HttpPostAsync";
        debugName = "HttpPostAsync";
    }
    else if (key == "GetObjects")
    {
        function = Miscellaneous::GetObjects;
        registryKey = "module.instance_method.GetObjects";
        debugName = "GetObjects";
    }
    else if (key == "GetObjectsAsync")
    {
        function = Miscellaneous::GetObjects;
        registryKey = "module.instance_method.GetObjectsAsync";
        debugName = "GetObjectsAsync";
    }
    else
        return false;

    lua_rawgetfield(L, LUA_REGISTRYINDEX, registryKey);
    if (!lua_isfunction(L, -1))
    {
        lua_pop(L, 1);
        lua_Continuation cont = (function == module::core::environment::c_http::http_get)
                                    ? module::core::environment::c_http::http_get_cont
                                    : nullptr;
        lua_pushcclosurek(L, function, debugName, 0, cont);
        lua_pushvalue(L, -1);
        lua_rawsetfield(L, LUA_REGISTRYINDEX, registryKey);
    }
    return true;
}

static inline void sync_executor_tls_capabilities(lua_State* L)
{
    if (!L || !L->userdata)
        return;

    auto* data = static_cast<RobloxExtraSpace*>(L->userdata);
    if (data->Capabilities != Shared::MaxCapabilities)
        return;

    const uintptr_t identity_ptr =
        Roblox::GetIdentityStruct(*reinterpret_cast<uintptr_t*>(Offsets::RobloxThread::IdentityPtr));
    if (!identity_ptr)
        return;

    auto* tlsId = reinterpret_cast<uint64_t*>(identity_ptr);
    auto* tlsCaps = reinterpret_cast<uint64_t*>(identity_ptr + Offsets::Capabilities::Capabilities);
    if (*tlsId != static_cast<uint64_t>(data->Identity) || (*tlsCaps & 0x3FULL) != 0x3FULL)
    {
        *tlsId = static_cast<uint64_t>(data->Identity);
        *tlsCaps = data->Capabilities;
    }
}

static bool SafeReadPtr(uintptr_t addr, uintptr_t& out)
{
    if (!addr || addr < 0x10000)
        return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<const void*>(addr), &mbi, sizeof(mbi)) != sizeof(mbi))
        return false;
    if ((mbi.State & MEM_COMMIT) == 0 || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0)
        return false;
    out = *reinterpret_cast<const uintptr_t*>(addr);
    return true;
}

static uintptr_t InstancePtrFromValue(lua_State* L, int idx)
{
    if (!L || lua_type(L, idx) != LUA_TUSERDATA)
        return 0;
    const void* ud = lua_touserdata(L, idx);
    if (!ud)
        return 0;
    return *static_cast<const uintptr_t*>(ud);
}

static bool IsHiddenGuiOrDescendantPtr(uintptr_t instance, uintptr_t hidden)
{
    if (!instance || !hidden)
        return false;
    uintptr_t cur = instance;
    for (int depth = 0; cur && depth < 64; ++depth)
    {
        if (cur == hidden)
            return true;
        uintptr_t parent = 0;
        if (!SafeReadPtr(cur + Offsets::Instance::Parent, parent))
            break;
        cur = parent;
    }
    return false;
}

static bool IsHiddenGuiOrDescendant(lua_State* L, int idx)
{
    const uintptr_t hidden = Shared::HiddenGuiPtr.load(std::memory_order_acquire);
    if (!hidden)
        return false;
    return IsHiddenGuiOrDescendantPtr(InstancePtrFromValue(L, idx), hidden);
}

static lua_CFunction g_origPreloadAsync = nullptr;
static Closure* g_hookedPreloadAsyncClosure = nullptr;

struct ScopedMaxCapabilities
{
    lua_State* L;
    RobloxExtraSpace* data = nullptr;
    int oldIdentity = 0;
    uint64_t oldCaps = 0;
    uintptr_t identityPtr = 0;
    uint64_t oldTlsId = 0;
    uint64_t oldTlsCaps = 0;

    explicit ScopedMaxCapabilities(lua_State* state) : L(state)
    {
        if (L && L->userdata)
        {
            data = static_cast<RobloxExtraSpace*>(L->userdata);
            oldIdentity = data->Identity;
            oldCaps = data->Capabilities;
            data->Identity = 8;
            data->Capabilities = MaxCapabilities;
        }
        if (Offsets::RobloxThread::IdentityPtr)
        {
            // Same caching as setthreadidentity: the TLS slot can be null on
            // some threads, so reuse the last valid block.
            static uintptr_t cachedRaw = 0;
            uintptr_t raw = *reinterpret_cast<uintptr_t*>(Offsets::RobloxThread::IdentityPtr);
            if (!raw)
                raw = cachedRaw;
            if (raw)
                cachedRaw = raw;
            if (raw)
            {
                identityPtr = Roblox::GetIdentityStruct(raw);
                if (identityPtr)
                {
                    oldTlsId = *reinterpret_cast<uint64_t*>(identityPtr);
                    oldTlsCaps = *reinterpret_cast<uint64_t*>(identityPtr + Offsets::Capabilities::Capabilities);
                    *reinterpret_cast<uint64_t*>(identityPtr) = 8;
                    *reinterpret_cast<uint64_t*>(identityPtr + Offsets::Capabilities::Capabilities) = MaxCapabilities;
                }
            }
        }
    }

    ~ScopedMaxCapabilities()
    {
        if (data)
        {
            data->Identity = oldIdentity;
            data->Capabilities = oldCaps;
        }
        if (identityPtr)
        {
            *reinterpret_cast<uint64_t*>(identityPtr) = oldTlsId;
            *reinterpret_cast<uint64_t*>(identityPtr + Offsets::Capabilities::Capabilities) = oldTlsCaps;
        }
    }
};

static void ExpandInstanceExcludingHiddenLua(lua_State* W, int instIdx, uintptr_t hidden, int outTblIdx, int& outPos)
{
    const int absInst = lua_absindex(W, instIdx);
    const int absOut = lua_absindex(W, outTblIdx);

    lua_pushcfunction(
        W,
        [](lua_State* L1) -> int
        {
            lua_getfield(L1, 1, ("GetChildren"));
            lua_pushvalue(L1, 1);
            lua_call(L1, 1, 1);
            return 1;
        },
        ("getChildren"));
    lua_pushvalue(W, absInst);
    if (lua_pcall(W, 1, 1, 0) != LUA_OK || !lua_istable(W, -1))
    {
        lua_pop(W, 1);
        return;
    }

    const int childrenIdx = lua_gettop(W);
    const int n = static_cast<int>(lua_objlen(W, childrenIdx));
    for (int i = 1; i <= n; ++i)
    {
        lua_rawgeti(W, childrenIdx, i);
        const uintptr_t childPtr = InstancePtrFromValue(W, -1);
        if (lua_isuserdata(W, -1) && IsHiddenGuiOrDescendantPtr(childPtr, hidden))
        {
            lua_pop(W, 1);
        }
        else if (lua_isuserdata(W, -1) && childPtr && IsHiddenGuiOrDescendantPtr(hidden, childPtr))
        {
            ExpandInstanceExcludingHiddenLua(W, -1, hidden, absOut, outPos);
            lua_pop(W, 1);
        }
        else
        {
            lua_rawseti(W, absOut, ++outPos);
        }
    }
    lua_pop(W, 1);
}

static void FilterPreloadAsyncList(lua_State* L, int listIdx)
{
    const int absList = lua_absindex(L, listIdx);
    if (!lua_istable(L, absList))
        return;

    const uintptr_t hidden = Shared::HiddenGuiPtr.load(std::memory_order_acquire);
    if (!hidden)
        return;

    const int n = static_cast<int>(lua_objlen(L, absList));
    bool hasUserdata = false;
    for (int i = 1; i <= n; ++i)
    {
        lua_rawgeti(L, absList, i);
        if (lua_isuserdata(L, -1))
            hasUserdata = true;
        lua_pop(L, 1);
        if (hasUserdata)
            break;
    }
    if (!hasUserdata)
        return;

    TString* savedNamecall = L->namecall;
    const int savedSlot = L->cachedslot;
    const int top = lua_gettop(L);

    lua_State* E = Shared::ExploitThread;
    if (!E || E->global != L->global)
        E = L;
    lua_State* W = lua_newthread(E);
    {
        ScopedMaxCapabilities capGuard(W);
        lua_pushvalue(L, absList);
        lua_xmove(L, W, 1);
        const int wListIdx = lua_gettop(W);

        bool needsRewrite = false;
        for (int i = 1; i <= n; ++i)
        {
            lua_rawgeti(W, wListIdx, i);
            if (lua_isuserdata(W, -1))
            {
                const uintptr_t ptr = InstancePtrFromValue(W, -1);
                if (IsHiddenGuiOrDescendantPtr(ptr, hidden) || IsHiddenGuiOrDescendantPtr(hidden, ptr))
                    needsRewrite = true;
            }
            lua_pop(W, 1);
            if (needsRewrite)
                break;
        }

        if (needsRewrite)
        {
            lua_createtable(W, n, 0);
            const int outIdx = lua_gettop(W);
            int outPos = 0;
            for (int i = 1; i <= n; ++i)
            {
                lua_rawgeti(W, wListIdx, i);
                if (lua_isuserdata(W, -1))
                {
                    const uintptr_t ptr = InstancePtrFromValue(W, -1);
                    if (IsHiddenGuiOrDescendantPtr(ptr, hidden))
                    {
                        lua_pop(W, 1);
                    }
                    else if (ptr && IsHiddenGuiOrDescendantPtr(hidden, ptr))
                    {
                        ExpandInstanceExcludingHiddenLua(W, -1, hidden, outIdx, outPos);
                        lua_pop(W, 1);
                    }
                    else
                    {
                        lua_rawseti(W, outIdx, ++outPos);
                    }
                }
                else
                {
                    lua_rawseti(W, outIdx, ++outPos);
                }
            }
            lua_xmove(W, L, 1);
            lua_replace(L, absList);
        }
        lua_settop(W, 0);
    }
    lua_pop(E, 1); // worker thread
    lua_settop(L, top);
    L->namecall = savedNamecall;
    L->cachedslot = savedSlot;
}

static int PreloadAsync_Hook(lua_State* L)
{
    if (!is_executor_state(L) && Shared::HiddenGuiPtr.load(std::memory_order_acquire) != 0 && lua_gettop(L) >= 2 &&
        lua_istable(L, 2))
    {
        FilterPreloadAsyncList(L, 2);
    }
    return g_origPreloadAsync(L);
}

static void EnsurePreloadAsyncHooked(Closure* cl)
{
    if (!cl || !cl->isC || cl->c.f == PreloadAsync_Hook)
        return;
    if (g_origPreloadAsync == nullptr)
        g_origPreloadAsync = cl->c.f;
    // C method closures can have multiple wrapper objects across Lua states;
    // hook every copy that still points at the original implementation.
    if (cl->c.f == g_origPreloadAsync)
    {
        g_hookedPreloadAsyncClosure = cl;
        cl->c.f = PreloadAsync_Hook;
    }
}

static int GuardedServiceLookup(lua_State* L)
{
    if (is_executor_state(L) && lua_isstring(L, 2))
    {
        size_t len = 0;
        const char* str = lua_tolstring(L, 2, &len);
        std::string scratch;
        const std::string_view name = str ? sanitize_key_view(str, len, scratch) : std::string_view{};
        if (IsBlockedService(name))
        {
            luaL_error(L, "attempt to access blocked service '%.*s'", static_cast<int>(name.size()), name.data());
            return 0;
        }
    }
    const int nargs = lua_gettop(L);
    lua_pushvalue(L, lua_upvalueindex(1));
    lua_insert(L, 1);
    lua_call(L, nargs, LUA_MULTRET);
    return lua_gettop(L);
}

int index_hook(lua_State* L)
{
    sync_executor_tls_capabilities(L);

    if (!is_executor_state(L))
    {
        const int res = original_index(L);
        if (res == 1)
        {
            if (Shared::HiddenGuiPtr.load(std::memory_order_acquire) != 0 && IsHiddenGuiOrDescendant(L, -1))
            {
                lua_pop(L, 1);
                lua_pushnil(L);
                return 1;
            }
            if (lua_isstring(L, 2) && lua_isfunction(L, -1))
            {
                const char* keyStr = lua_tostring(L, 2);
                if (keyStr && std::strcmp(keyStr, ("PreloadAsync")) == 0)
                    EnsurePreloadAsyncHooked(clvalue(luaA_toobject(L, -1)));
            }
        }
        return res;
    }

    std::string scratch;
    std::string_view key;
    if (lua_isstring(L, 2))
    {
        size_t len = 0;
        const char* str = lua_tolstring(L, 2, &len);
        if (str)
            key = sanitize_key_view(str, len, scratch);
    }

    if (key.empty())
        return original_index(L);

    if (IsBlockedFunction(key))
    {
        luaL_error(L, "attempt to access blocked function '%.*s'", static_cast<int>(key.size()), key.data());
        return 0;
    }
    if (IsBlockedService(key))
    {
        luaL_error(L, "attempt to access blocked service '%.*s'", static_cast<int>(key.size()), key.data());
        return 0;
    }

    if (push_executor_method(L, key))
        return 1;
    else if (key == "BindToRenderStep")
    {
        int res = original_index(L);
        if (res == 1 && lua_isfunction(L, -1))
        {
            lua_pushcclosure(L, BindToRenderStep_Wrapper, "BindToRenderStep", 1);
            return 1;
        }
        return res;
    }
    else if (key == "UnbindFromRenderStep")
    {
        int res = original_index(L);
        if (res == 1 && lua_isfunction(L, -1))
        {
            lua_pushcclosure(L, UnbindFromRenderStep_Wrapper, "UnbindFromRenderStep", 1);
            return 1;
        }
        return res;
    }

    const char* keyCStr = scratch.empty() ? key.data() : scratch.c_str();
    if (key == "GetService" || key == "FindService")
    {
        const int n = original_index(L);
        if (n == 1 && lua_isfunction(L, -1))
        {
            lua_pushcclosure(L, GuardedServiceLookup, "GetService", 1);
            return 1;
        }
        return n;
    }
    if (Reflection::try_push_overridden_property(L, 1, keyCStr))
        return 1;
    Reflection::ScopedScriptable scopedScriptable(L, 1, keyCStr);
    return original_index(L);
}

int newindex_hook(lua_State* L)
{
    sync_executor_tls_capabilities(L);

    if (!is_executor_state(L) || !lua_isstring(L, 2))
        return original_newindex(L);

    size_t len = 0;
    const char* str = lua_tolstring(L, 2, &len);
    std::string scratch;
    std::string_view key = str ? sanitize_key_view(str, len, scratch) : std::string_view{};
    if (lua_isfunction(L, 3))
        Reflection::TrackCallbackValue(L, 1, 2, 3);
    else if (lua_isnil(L, 3))
        Reflection::ClearTrackedCallback(L, 1, 2);

    const char* keyCStr = scratch.empty() ? (key.empty() ? "" : key.data()) : scratch.c_str();
    Reflection::ScopedScriptable scopedScriptable(L, 1, keyCStr);
    return original_newindex(L);
}

static std::mutex g_namecallYieldMutex;
static std::unordered_map<uint64_t, int> g_namecallYieldNargs;

static inline uint64_t MakeNamecallYieldKey(lua_State* L) noexcept
{
    const int depth = (L && L->ci && L->base_ci) ? static_cast<int>(L->ci - L->base_ci) : 0;
    return reinterpret_cast<uintptr_t>(L) ^ (static_cast<uint64_t>(depth & 0xFFFF) << 48);
}

static inline int RecordNamecallResult(lua_State* L, int nargs, int ret)
{
    if (ret < 0 || L->status == LUA_YIELD)
    {
        std::lock_guard<std::mutex> lk(g_namecallYieldMutex);
        g_namecallYieldNargs[MakeNamecallYieldKey(L)] = nargs;
    }
    return ret;
}

int namecall_hook(lua_State* L)
{
    Closures::RestoreNamecallAtom(L);
    sync_executor_tls_capabilities(L);
    const int entryNargs = lua_gettop(L);
    const bool executorState = is_executor_state(L);

    std::string scratch;
    std::string_view key;
    if (L->namecall)
    {
        const char* str = L->namecall->data;
        size_t len = L->namecall->len;
        if (str)
            key = sanitize_key_view(str, len, scratch);
    }

    if (key.empty())
        return RecordNamecallResult(L, entryNargs, original_namecall(L));

    // Track RenderStep bindings from every state, including game scripts.
    if (key == "BindToRenderStep")
    {
        Signals::RecordRenderStepBinding(L);
        return RecordNamecallResult(L, entryNargs, original_namecall(L));
    }
    if (key == "UnbindFromRenderStep")
    {
        Signals::ForgetRenderStepBindingByArg(L);
        return RecordNamecallResult(L, entryNargs, original_namecall(L));
    }

    if (!executorState && !has_hooked_c_closure() && Shared::HiddenGuiPtr.load(std::memory_order_acquire) == 0)
        return RecordNamecallResult(L, entryNargs, original_namecall(L));

    if (!executorState && Shared::HiddenGuiPtr.load(std::memory_order_acquire) != 0)
    {
        if (key == "GetChildren" || key == "GetDescendants" || key == "children")
        {
            const int res = original_namecall(L);
            if (res == 1 && lua_istable(L, -1))
            {
                const int tblIdx = lua_gettop(L);
                const int n = static_cast<int>(lua_objlen(L, tblIdx));
                lua_createtable(L, n, 0);
                const int outIdx = lua_gettop(L);
                int outPos = 0;
                for (int i = 1; i <= n; ++i)
                {
                    lua_rawgeti(L, tblIdx, i);
                    if (!IsHiddenGuiOrDescendant(L, -1))
                        lua_rawseti(L, outIdx, ++outPos);
                    else
                        lua_pop(L, 1);
                }
                lua_remove(L, tblIdx);
            }
            return RecordNamecallResult(L, entryNargs, res);
        }
        if (key == "FindFirstChild" || key == "FindFirstChildOfClass" || key == "FindFirstChildWhichIsA" ||
            key == "WaitForChild")
        {
            const int res = original_namecall(L);
            if (res == 1 && IsHiddenGuiOrDescendant(L, -1))
            {
                lua_pop(L, 1);
                lua_pushnil(L);
            }
            return RecordNamecallResult(L, entryNargs, res);
        }
        if (key == "PreloadAsync" && lua_isuserdata(L, 1) && lua_gettop(L) >= 2 && lua_istable(L, 2))
        {
            FilterPreloadAsyncList(L, 2);
            return RecordNamecallResult(L, entryNargs, original_namecall(L));
        }
    }

    if (!executorState && !has_hooked_c_closure())
        return RecordNamecallResult(L, entryNargs, original_namecall(L));

    if (executorState)
    {
        if (key == "GetService" || key == "FindService")
        {
            if (lua_isstring(L, 2))
            {
                size_t serviceLen = 0;
                const char* serviceName = lua_tolstring(L, 2, &serviceLen);
                std::string serviceScratch;
                const std::string_view serviceKey =
                    serviceName ? sanitize_key_view(serviceName, serviceLen, serviceScratch) : std::string_view{};
                if (IsBlockedService(serviceKey))
                {
                    luaL_error(L, "attempt to access blocked service '%.*s'", static_cast<int>(serviceKey.size()),
                               serviceKey.data());
                    return 0;
                }
            }
        }

        if (IsBlockedService(key))
        {
            luaL_error(L, "attempt to access blocked service '%.*s'", static_cast<int>(key.size()), key.data());
            return 0;
        }

        if (IsBlockedFunction(key))
        {
            luaL_error(L, "attempt to access blocked function '%.*s'", static_cast<int>(key.size()), key.data());
            return 0;
        }

        if (push_executor_method(L, key))
        {
            Closure* method = clvalue(luaA_toobject(L, -1));
            bool isHooked = false;
            {
                std::shared_lock<std::shared_mutex> lk(Closures::HookRecordsMutex);
                isHooked = Closures::HookRecords.contains(method);
            }
            if (isHooked)
            {
                lua_insert(L, 1);
                luaD_callint(L, L->base, LUA_MULTRET, lua_isyieldable(L) != 0);
                return RecordNamecallResult(L, entryNargs, Closures::finish_yieldable_call(L));
            }
            lua_pop(L, 1);
        }
        if (key == "HttpGet" || key == "HttpGetAsync")
            return RecordNamecallResult(L, entryNargs, module::core::environment::c_http::http_get(L));
        else if (key == "HttpPost" || key == "HttpPostAsync")
            return RecordNamecallResult(L, entryNargs, module::core::environment::c_http::http_post(L));
        else if (key == "GetObjects" || key == "GetObjectsAsync")
            return RecordNamecallResult(L, entryNargs, Miscellaneous::GetObjects(L));
    }

    if (!has_hooked_c_closure() || (Shared::RobloxState && L->global != Shared::RobloxState->global))
        return RecordNamecallResult(L, entryNargs, original_namecall(L));
    TString* methodName = L->namecall;
    const int methodSlot = L->cachedslot;
    lua_pushlightuserdata(L, const_cast<char*>(&g_NativeInstanceIndexKey));
    lua_rawget(L, LUA_REGISTRYINDEX);
    lua_pushvalue(L, 1);
    lua_pushlstring(L, key.data(), key.size());
    const int lookupStatus = lua_pcall(L, 2, 1, 0);
    L->namecall = methodName;
    L->cachedslot = methodSlot;
    if (lookupStatus != LUA_OK)
    {
        lua_pop(L, 1);
        return RecordNamecallResult(L, entryNargs, original_namecall(L));
    }
    if (lua_isfunction(L, -1))
    {
        Closure* method = clvalue(luaA_toobject(L, -1));
        bool isHooked = false;
        {
            std::shared_lock<std::shared_mutex> lk(Closures::HookRecordsMutex);
            isHooked = Closures::HookRecords.contains(method);
        }
        if (isHooked)
        {
            lua_insert(L, 1);
            luaD_callint(L, L->base, LUA_MULTRET, lua_isyieldable(L) != 0);
            return RecordNamecallResult(L, entryNargs, Closures::finish_yieldable_call(L));
        }
    }
    lua_pop(L, 1);
    return RecordNamecallResult(L, entryNargs, original_namecall(L));
}

static int namecall_cont(lua_State* L, int status)
{
    int savedNargs = 0;
    {
        std::lock_guard<std::mutex> lk(g_namecallYieldMutex);
        const uint64_t key = MakeNamecallYieldKey(L);
        auto it = g_namecallYieldNargs.find(key);
        if (it != g_namecallYieldNargs.end())
        {
            savedNargs = it->second;
            g_namecallYieldNargs.erase(it);
        }
    }
    module::core::environment::c_http::check_http_error(L, status);
    const int top = lua_gettop(L);
    return (top > savedNargs) ? (top - savedNargs) : 0;
}

static std::unordered_map<Closure*, lua_CFunction> g_extraIndexOriginals;
static std::shared_mutex g_extraIndexMutex;

static int extra_index_hook(lua_State* L)
{
    sync_executor_tls_capabilities(L);

    Closure* cl = curr_func(L);
    lua_CFunction orig = nullptr;
    {
        std::shared_lock<std::shared_mutex> lk(g_extraIndexMutex);
        auto it = g_extraIndexOriginals.find(cl);
        if (it != g_extraIndexOriginals.end())
            orig = it->second;
    }

    if (!orig)
        return 0;

    if (!is_executor_state(L) || !lua_isstring(L, 2))
        return orig(L);

    size_t len = 0;
    const char* str = lua_tolstring(L, 2, &len);
    std::string scratch;
    std::string_view key = str ? sanitize_key_view(str, len, scratch) : std::string_view{};
    if (key.empty())
        return orig(L);

    const char* keyCStr = scratch.empty() ? key.data() : scratch.c_str();
    if (Reflection::try_push_overridden_property(L, 1, keyCStr))
        return 1;
    Reflection::ScopedScriptable scopedScriptable(L, 1, keyCStr);
    return orig(L);
}

void EnsureExtraIndexHook(lua_State* L, int udIndex)
{
    udIndex = lua_absindex(L, udIndex);
    if (!lua_getmetatable(L, udIndex))
        return;
    lua_rawgetfield(L, -1, "__index");
    if (lua_isfunction(L, -1))
    {
        Closure* idxCl = clvalue(luaA_toobject(L, -1));
        if (idxCl && idxCl->isC && idxCl->c.f != index_hook && idxCl->c.f != extra_index_hook)
        {
            std::unique_lock<std::shared_mutex> lk(g_extraIndexMutex);
            if (!g_extraIndexOriginals.contains(idxCl))
            {
                g_extraIndexOriginals[idxCl] = idxCl->c.f;
                idxCl->c.f = extra_index_hook;
            }
        }
    }
    lua_pop(L, 2);
}

bool IsInstanceNamecallFunction(lua_CFunction function)
{
    return function == namecall_hook || function == original_namecall;
}

bool IsInstanceMetamethodFunction(lua_CFunction function)
{
    return function == index_hook || function == original_index || function == newindex_hook ||
           function == original_newindex || function == namecall_hook || function == original_namecall;
}

void initialize_hooks(lua_State* L)
{
    LoadBlockListConfig();
    int original_top = lua_gettop(L);

    lua_getglobal(L, "game");

    luaL_getmetafield(L, -1, "__index");
    if (lua_type(L, -1) == LUA_TFUNCTION)
    {
        Closure* index_closure = clvalue(luaA_toobject(L, -1));
        if (original_index == nullptr)
            original_index = index_closure->c.f;
        lua_pushlightuserdata(L, const_cast<char*>(&g_NativeInstanceIndexKey));
        lua_rawget(L, LUA_REGISTRYINDEX);
        if (!lua_isfunction(L, -1))
        {
            lua_pop(L, 1);
            Closure* native = Closures::clone_closure(L, index_closure);
            native->c.f = original_index;
            Closures::push_closure(L, native);
            lua_pushlightuserdata(L, const_cast<char*>(&g_NativeInstanceIndexKey));
            lua_insert(L, -2);
            lua_rawset(L, LUA_REGISTRYINDEX);
        }
        else
            lua_pop(L, 1);
        index_closure->c.f = index_hook;
    }
    lua_pop(L, 1);

    luaL_getmetafield(L, -1, "__newindex");
    if (lua_type(L, -1) == LUA_TFUNCTION)
    {
        Closure* newindex_closure = clvalue(luaA_toobject(L, -1));
        if (original_newindex == nullptr)
            original_newindex = newindex_closure->c.f;
        newindex_closure->c.f = newindex_hook;
    }
    lua_pop(L, 1);

    luaL_getmetafield(L, -1, "__namecall");
    if (lua_type(L, -1) == LUA_TFUNCTION)
    {
        Closure* namecall_closure = clvalue(luaA_toobject(L, -1));
        if (original_namecall == nullptr)
            original_namecall = namecall_closure->c.f;
        namecall_closure->c.f = namecall_hook;
        if (namecall_closure->c.cont == nullptr)
            namecall_closure->c.cont = namecall_cont;
    }
    lua_pop(L, 1);

    lua_settop(L, original_top);
}
