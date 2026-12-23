#include "core/bridge/bridge.hpp"

#include "client/env/hooks/hooks.hpp"
#include "core/autoexec/autoexec.hpp"
#include "core/diagnostics/log.hpp"
#include "core/embed/embedded_scripts.hpp"
#include "core/emulator/emu_bridge.hpp"
#include "core/features/feature_gates.hpp"
#include "core/globals.hpp"
#include "core/instances/instance_manager.hpp"
#include "core/mcp/mcp_server.hpp"
#include "core/module_info.hpp"
#include "core/saveinstance_config.hpp"
#include "core/updater/updater.hpp"
#include "renderer/anti_afk.hpp"
#include "renderer/graphics.hpp"
#include "renderer/ui/ui.hpp"

#include <Windows.h>

#include <cpp-httplib/httplib.h>
#include <cpr/cpr.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace Bridge
{
namespace
{
using json = nlohmann::json;

std::atomic<bool> g_running{false};
std::atomic<unsigned short> g_port{0};
std::string g_token;
std::mutex g_tokenMutex;
std::unique_ptr<httplib::Server> g_server;

std::string GenerateToken()
{
    static const char* const hex = "0123456789abcdef";
    std::random_device device;
    std::string token;
    token.reserve(32);
    for (size_t i = 0; i < 32; ++i)
        token.push_back(hex[device() & 0xF]);
    return token;
}

std::filesystem::path DataFolder()
{
    wchar_t local[MAX_PATH]{};
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
    if (n == 0 || n >= MAX_PATH)
        return std::filesystem::path(L".");
    return std::filesystem::path(local) / L"Orion";
}

void WriteRegistration(unsigned short port, const std::string& token)
{
    std::error_code ec;
    const auto folder = DataFolder();
    std::filesystem::create_directories(folder, ec);
    const auto path = folder / (L"bridge-" + std::to_wstring(GetCurrentProcessId()) + L".json");
    json j{{"port", port}, {"token", token}, {"pid", GetCurrentProcessId()}, {"version", ModuleInfo::Version}};
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (out)
        out << j.dump();
}

// ---------------------------------------------------------------------------
// Serialization helpers
// ---------------------------------------------------------------------------
json SaveInstanceToJson(const SaveInstanceSettings::Config& c)
{
    return json{
        {"useGameName", c.useGameName},
        {"addTimestamp", c.addTimestamp},
        {"uniqueFileNames", c.uniqueFileNames},
        {"copyToClipboard", c.copyToClipboard},
        {"openFolderAfterSave", c.openFolderAfterSave},
        {"customFileName", c.customFileName},
        {"outputSubfolder", c.outputSubfolder},
        {"outputFormat", c.outputFormat},
        {"resume", c.resume},
        {"skipSaveInstance", c.skipSaveInstance},
        {"decompileScripts", c.decompileScripts},
        {"decompileLimit", c.decompileLimit},
        {"decompilerFlags", c.decompilerFlags},
        {"savePlayers", c.savePlayers},
        {"savePlayerCharacters", c.savePlayerCharacters},
        {"saveNilInstances", c.saveNilInstances},
        {"ignoreArchivable", c.ignoreArchivable},
        {"noscripts", c.noscripts},
        {"skipDerivedProps", c.skipDerivedProps},
        {"skipPartNoise", c.skipPartNoise},
        {"skipLegacyNoise", c.skipLegacyNoise},
        {"skipUiNoise", c.skipUiNoise},
        {"skipVisualExtras", c.skipVisualExtras},
        {"ignoreNames", c.ignoreNames},
        {"ignoreClasses", c.ignoreClasses},
        {"skipProperties", c.skipProperties},
        {"chunkStartMs", c.chunkStartMs},
        {"chunkStepMs", c.chunkStepMs},
        {"chunkMaxMs", c.chunkMaxMs},
        {"instanceTimeoutMs", c.instanceTimeoutMs},
        {"showProgressWindow", c.showProgressWindow},
    };
}

template <typename T> void ReadField(const json& j, const char* key, T& out)
{
    if (j.contains(key) && !j[key].is_null())
    {
        try
        {
            out = j[key].get<T>();
        }
        catch (...)
        {
        }
    }
}

void ApplySaveInstanceJson(const json& j, SaveInstanceSettings::Config& c)
{
    ReadField(j, "useGameName", c.useGameName);
    ReadField(j, "addTimestamp", c.addTimestamp);
    ReadField(j, "uniqueFileNames", c.uniqueFileNames);
    ReadField(j, "copyToClipboard", c.copyToClipboard);
    ReadField(j, "openFolderAfterSave", c.openFolderAfterSave);
    ReadField(j, "customFileName", c.customFileName);
    ReadField(j, "outputSubfolder", c.outputSubfolder);
    ReadField(j, "outputFormat", c.outputFormat);
    ReadField(j, "resume", c.resume);
    ReadField(j, "skipSaveInstance", c.skipSaveInstance);
    ReadField(j, "decompileScripts", c.decompileScripts);
    ReadField(j, "decompileLimit", c.decompileLimit);
    ReadField(j, "decompilerFlags", c.decompilerFlags);
    ReadField(j, "savePlayers", c.savePlayers);
    ReadField(j, "savePlayerCharacters", c.savePlayerCharacters);
    ReadField(j, "saveNilInstances", c.saveNilInstances);
    ReadField(j, "ignoreArchivable", c.ignoreArchivable);
    ReadField(j, "noscripts", c.noscripts);
    ReadField(j, "skipDerivedProps", c.skipDerivedProps);
    ReadField(j, "skipPartNoise", c.skipPartNoise);
    ReadField(j, "skipLegacyNoise", c.skipLegacyNoise);
    ReadField(j, "skipUiNoise", c.skipUiNoise);
    ReadField(j, "skipVisualExtras", c.skipVisualExtras);
    ReadField(j, "ignoreNames", c.ignoreNames);
    ReadField(j, "ignoreClasses", c.ignoreClasses);
    ReadField(j, "skipProperties", c.skipProperties);
    ReadField(j, "chunkStartMs", c.chunkStartMs);
    ReadField(j, "chunkStepMs", c.chunkStepMs);
    ReadField(j, "chunkMaxMs", c.chunkMaxMs);
    ReadField(j, "instanceTimeoutMs", c.instanceTimeoutMs);
    ReadField(j, "showProgressWindow", c.showProgressWindow);
}

json SettingsJson()
{
    using namespace module::core::graphics;
    json settings{
        {"antiAfk", antiafk::enabled.load()},
        {"autoExec", FeatureGates::AutoExecEnabled()},
        {"internalUI", FeatureGates::InternalUI()},
        {"fpsOverlay", FeatureGates::FpsOverlayEnabled()},
        {"mcp", FeatureGates::McpEnabled()},
        {"logs", FeatureGates::Logs()},
        {"oth", FeatureGates::OthEnabled()},
        {"raknet", FeatureGates::RaknetEnabled()},
        {"net", FeatureGates::NetEnabled()},
        {"autoUpdate", FeatureGates::AutoUpdateEnabled()},
        {"toggleKey", c_graphics::get_toggle_key_name(c_graphics::get_toggle_key())},
        {"toggleKeyVk", static_cast<unsigned>(c_graphics::get_toggle_key())},
    };
    return settings;
}

json StateJson()
{
    const auto self = Instances::GetSelf();
    json update{
        {"message", Updater::GetStatusMessage()},
        {"available", Updater::IsUpdateAvailable()},
        {"updating", Updater::IsUpdating()},
        {"availableVersion", Updater::GetAvailableVersion()},
    };
    return json{
        {"version", ModuleInfo::Version},
        {"brand", ModuleInfo::BrandTitle},
        {"pid", GetCurrentProcessId()},
        {"self",
         {{"id", self.id},
          {"ordinal", self.ordinal},
          {"username", self.username},
          {"placeId", self.placeId},
          {"jobId", self.jobId},
          {"pid", self.pid},
          {"port", self.port}}},
        {"settings", SettingsJson()},
        {"update", update},
        {"emulatorAttached", EmuBridge::Api() != nullptr},
    };
}

json InstanceInfoJson(const Instances::InstanceInfo& info)
{
    return json{
        {"id", info.id},           {"pid", info.pid},       {"port", info.port},         {"createdMs", info.createdMs},
        {"ordinal", info.ordinal}, {"isSelf", info.isSelf}, {"username", info.username}, {"placeId", info.placeId},
        {"jobId", info.jobId},
    };
}

const char* ModeLabel(Instances::DispatchMode mode)
{
    switch (mode)
    {
    case Instances::DispatchMode::All:
        return "All";
    case Instances::DispatchMode::Selected:
        return "Selected";
    case Instances::DispatchMode::Current:
    default:
        return "Current";
    }
}

json BatchJson(const Instances::DispatchBatch& b)
{
    json instances = json::array();
    for (const auto& run : b.instances)
    {
        json logs = json::array();
        for (const auto& l : run.logs)
            logs.push_back({{"timestamp", l.timestamp}, {"message", l.message}, {"error", l.error}});
        instances.push_back(json{
            {"instanceId", run.instanceId},
            {"ordinal", run.ordinal},
            {"pid", run.pid},
            {"isSelf", run.isSelf},
            {"username", run.username},
            {"status", Instances::RunStatusLabel(run.status)},
            {"message", run.message},
            {"logs", logs},
            {"startedMs", run.startedMs},
            {"finishedMs", run.finishedMs},
        });
    }
    return json{
        {"batchId", b.batchId},           {"mode", ModeLabel(b.mode)}, {"targetCount", b.targetCount},
        {"payloadBytes", b.payloadBytes}, {"startedMs", b.startedMs},  {"finishedMs", b.finishedMs},
        {"finished", b.finished()},       {"instances", instances},
    };
}

// ---------------------------------------------------------------------------
// MCP / Lua helpers
// ---------------------------------------------------------------------------
bool ParseJsonToolResult(const std::string& text, json& out, std::string& error)
{
    json parsed = json::parse(text, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object())
    {
        error = text.empty() ? "Empty response from game" : text;
        return false;
    }
    if (parsed.contains("error") && parsed["error"].is_string())
    {
        error = parsed["error"].get<std::string>();
        return false;
    }
    out = std::move(parsed);
    return true;
}

bool RunToolJson(const std::string& name, const json& args, json& out, std::string& error)
{
    // The game thread only drains the callback queue once a DataModel/Lua
    // environment is ready. On the Roblox home screen (or during loading) the
    // MCP job would otherwise wait for its full timeout and repeated UI polls
    // would exhaust the bridge thread pool.
    if (!Shared::IsInitializedOnGame.load(std::memory_order_acquire))
    {
        error = "Game is not loaded yet";
        return false;
    }
    std::string text;
    if (!Mcp::RunToolDirect(name, args.dump(), text))
    {
        error = text.empty() ? "Tool failed" : text;
        return false;
    }
    return ParseJsonToolResult(text, out, error);
}

// Runs Luau that returns a JSON string and parses that string.
bool RunLuaJson(const std::string& code, json& out, std::string& error)
{
    if (!Shared::IsInitializedOnGame.load(std::memory_order_acquire))
    {
        error = "Game is not loaded yet";
        return false;
    }
    json args{{"code", code}, {"wait_ms", 12000}};
    std::string text;
    if (!Mcp::RunToolDirect("execute_luau", args.dump(), text))
    {
        error = text.empty() ? "Luau execution failed" : text;
        return false;
    }
    json envelope = json::parse(text, nullptr, false);
    if (envelope.is_discarded() || !envelope.is_object())
    {
        error = "Malformed Lua tool response";
        return false;
    }
    if (!envelope.value("ok", false))
    {
        error = envelope.value("error", std::string("Lua execution failed"));
        return false;
    }
    if (!envelope.contains("returns") || !envelope["returns"].is_array() || envelope["returns"].empty() ||
        !envelope["returns"][0].is_string())
    {
        error = "Lua script did not return JSON";
        return false;
    }
    json parsed = json::parse(envelope["returns"][0].get<std::string>(), nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object())
    {
        error = "Lua script returned malformed JSON";
        return false;
    }
    if (parsed.contains("error") && parsed["error"].is_string())
    {
        error = parsed["error"].get<std::string>();
        return false;
    }
    out = std::move(parsed);
    return true;
}

json PathArray(const json& params)
{
    const json& p = params.contains("path") ? params["path"] : json();
    if (p.is_array())
    {
        json clean = json::array();
        for (const auto& item : p)
            if (item.is_string())
                clean.push_back(item.get<std::string>());
        if (clean.empty())
            clean.push_back("game");
        else if (clean[0].get<std::string>() != "game")
            clean.insert(clean.begin(), "game");
        return clean;
    }
    if (p.is_string())
    {
        std::string s = p.get<std::string>();
        json clean = json::array({"game"});
        size_t start = 0;
        while (start <= s.size())
        {
            const size_t dot = s.find('.', start);
            const std::string part = s.substr(start, dot == std::string::npos ? std::string::npos : dot - start);
            if (!part.empty() && !(clean.size() == 1 && part == "game"))
                clean.push_back(part);
            if (dot == std::string::npos)
                break;
            start = dot + 1;
        }
        return clean;
    }
    return json::array({"game"});
}

std::vector<int> PathIndices(const json& params)
{
    std::vector<int> out;
    if (params.contains("indices") && params["indices"].is_array())
    {
        for (const auto& v : params["indices"])
            out.push_back(v.is_number() ? v.get<int>() : -1);
    }
    return out;
}

std::string IndicesLua(const std::vector<int>& indices)
{
    std::string out = "{";
    for (size_t i = 0; i < indices.size(); ++i)
    {
        if (i > 0)
            out += ",";
        out += std::to_string(indices[i]);
    }
    out += "}";
    return out;
}

bool ExplorerProps(const json& params, json& out, std::string& error)
{
    const json path = PathArray(params);
    const std::string indicesLua = IndicesLua(PathIndices(params));
    std::string code = EmbeddedScripts::Get(EmbeddedScripts::Id::BridgeResolvePath);
    code += "\nlocal path = " + path.dump() + "\n";
    code += "\nlocal indices = " + indicesLua + "\n";
    code += EmbeddedScripts::Get(EmbeddedScripts::Id::BridgeExplorerProps);
    return RunLuaJson(code, out, error);
}

bool ExplorerSetProperty(const json& params, json& out, std::string& error)
{
    const json path = PathArray(params);
    const std::string propName = params.value("name", std::string{});
    if (propName.empty())
    {
        error = "Property name is required";
        return false;
    }
    std::string expr;
    if (params.contains("expr") && params["expr"].is_string())
        expr = params["expr"].get<std::string>();
    else if (params.contains("value"))
    {
        const json& v = params["value"];
        if (v.is_boolean())
            expr = v.get<bool>() ? "true" : "false";
        else if (v.is_number())
            expr = v.dump();
        else if (v.is_string())
            expr = json(v.get<std::string>()).dump();
        else
            expr = v.dump();
    }
    if (expr.empty())
    {
        error = "Value is required";
        return false;
    }
    const std::string indicesLua = IndicesLua(PathIndices(params));
    std::string code = EmbeddedScripts::Get(EmbeddedScripts::Id::BridgeResolvePath);
    code += "\nlocal path = " + path.dump() + "\n";
    code += "\nlocal indices = " + indicesLua + "\n";
    code += "local propName = " + json(propName).dump() + "\n";
    code += "local expr = " + json(expr).dump() + "\n";
    code += EmbeddedScripts::Get(EmbeddedScripts::Id::BridgeExplorerSetProp);
    return RunLuaJson(code, out, error);
}

bool ExplorerDelete(const json& params, json& out, std::string& error)
{
    const json path = PathArray(params);
    if (path.size() <= 1)
    {
        error = "Cannot delete the DataModel";
        return false;
    }
    const std::string indicesLua = IndicesLua(PathIndices(params));
    std::string code = EmbeddedScripts::Get(EmbeddedScripts::Id::BridgeResolvePath);
    code += "\nlocal path = " + path.dump() + "\n";
    code += "\nlocal indices = " + indicesLua + "\n";
    code += EmbeddedScripts::Get(EmbeddedScripts::Id::BridgeExplorerDelete);
    return RunLuaJson(code, out, error);
}

bool EmulatorStateJson(json& out)
{
    const orion::emu_api::Api* api = EmuBridge::Api();
    if (!api)
    {
        out = json{{"attached", false}};
        return true;
    }
    json flags = json::array();
    for (uint32_t i = 0; i < api->flag_count && api->flags; ++i)
    {
        const auto& f = api->flags[i];
        int value = 0;
        if (api->flag_get && f.name)
            value = api->flag_get(f.name);
        flags.push_back(json{
            {"name", f.name ? f.name : ""},
            {"mask", f.mask},
            {"effect", f.effect == orion::emu_api::Effect::Live ? "live" : "next launch"},
            {"note", f.note ? f.note : ""},
            {"value", value},
        });
    }
    char statusBuf[4096]{};
    int statusLen = 0;
    if (api->status)
        statusLen = api->status(statusBuf, sizeof(statusBuf));
    int consoleOpen = -2;
    if (api->console)
        consoleOpen = api->console(-1);
    out = json{
        {"attached", true},
        {"build", api->build ? api->build : "attached"},
        {"flags", flags},
        {"seed", api->seed ? api->seed() : 0u},
        {"moduleStatus", api->module_status && api->module_status() ? api->module_status() : ""},
        {"status", statusLen > 0 ? std::string(statusBuf, static_cast<size_t>(statusLen)) : std::string()},
        {"console", consoleOpen},
    };
    return true;
}

// ---------------------------------------------------------------------------
// ScriptBlox browser
// ---------------------------------------------------------------------------
std::string UrlEncodeComponent(const std::string& value)
{
    static const char* const hex = "0123456789ABCDEF";
    std::string out;
    out.reserve(value.size() * 3);
    for (const unsigned char c : value)
    {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
            c == '.' || c == '~')
            out.push_back(static_cast<char>(c));
        else
        {
            out.push_back('%');
            out.push_back(hex[c >> 4]);
            out.push_back(hex[c & 0x0F]);
        }
    }
    return out;
}

bool BrowserFetchScriptBlox(const std::string& query, int page, json& out, std::string& error)
{
    std::string url;
    if (query.empty())
        url = "https://scriptblox.com/api/script/fetch?page=" + std::to_string(page);
    else
        url = "https://scriptblox.com/api/script/search?q=" + UrlEncodeComponent(query) +
              "&page=" + std::to_string(page) + "&mode=free";

    const cpr::Response response = cpr::Get(
        cpr::Url{url},
        cpr::Header{{"User-Agent", "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) "
                                   "Chrome/131.0.0.0 Safari/537.36"},
                    {"Accept", "application/json,text/html;q=0.9,*/*;q=0.8"},
                    {"Accept-Language", "en-US,en;q=0.9"}},
        cpr::Timeout{20000});
    if (response.status_code == 0)
    {
        error = "ScriptBlox request failed (network error)";
        return false;
    }
    if (response.status_code != 200)
    {
        error = "ScriptBlox HTTP " + std::to_string(response.status_code);
        return false;
    }

    const json root = json::parse(response.text, nullptr, false);
    if (root.is_discarded() || !root.is_object())
    {
        error = "Invalid ScriptBlox response";
        return false;
    }
    const auto resultIt = root.find("result");
    if (resultIt == root.end() || !resultIt->is_object() || !resultIt->contains("scripts") ||
        !(*resultIt)["scripts"].is_array())
    {
        error = "ScriptBlox returned no results";
        return false;
    }
    const json& result = *resultIt;
    int totalPages = 1;
    if (result.contains("totalPages") && result["totalPages"].is_number())
        totalPages = (std::max)(1, result["totalPages"].get<int>());

    auto getString = [](const json& object, const char* key) -> std::string
    {
        auto it = object.find(key);
        if (it == object.end() || it->is_null())
            return {};
        if (it->is_string())
            return it->get<std::string>();
        if (it->is_number() || it->is_boolean())
            return it->dump();
        return {};
    };
    auto getInt = [](const json& object, const char* key) -> int
    {
        auto it = object.find(key);
        if (it == object.end())
            return 0;
        if (it->is_number())
            return it->get<int>();
        if (it->is_string())
        {
            try
            {
                return std::stoi(it->get<std::string>());
            }
            catch (...)
            {
            }
        }
        return 0;
    };
    auto getBool = [](const json& object, const char* key) -> bool
    {
        auto it = object.find(key);
        if (it == object.end())
            return false;
        if (it->is_boolean())
            return it->get<bool>();
        if (it->is_number())
            return it->get<double>() != 0;
        return false;
    };

    json items = json::array();
    for (const auto& item : result["scripts"])
    {
        if (!item.is_object())
            continue;
        std::string title = getString(item, "title");
        if (title.empty())
            title = "Untitled";
        const std::string slug = getString(item, "slug");
        const auto gameIt = item.find("game");
        std::string gameName;
        if (gameIt != item.end() && gameIt->is_object())
            gameName = getString(*gameIt, "name");
        const bool isKey = getBool(item, "key");
        const bool keyless = getBool(item, "keyless") || !isKey;
        std::string source = getString(item, "script");
        std::string image = getString(item, "image");
        if (image.empty() && gameIt != item.end() && gameIt->is_object())
            image = getString(*gameIt, "imageUrl");
        if (!image.empty() && image.rfind("http", 0) != 0)
            image = image[0] == '/' ? ("https://scriptblox.com" + image) : ("https://scriptblox.com/" + image);
        std::string author;
        const auto creditsIt = item.find("credits");
        if (creditsIt != item.end() && creditsIt->is_array() && !creditsIt->empty() && (*creditsIt)[0].is_string())
            author = (*creditsIt)[0].get<std::string>();
        if (source.empty() && !slug.empty())
            source = "loadstring(game:HttpGet(\"https://scriptblox.com/raw/" + slug + "\"))()";
        items.push_back(json{{"title", title},
                             {"game", gameName},
                             {"author", author},
                             {"slug", slug},
                             {"source", source},
                             {"image", image},
                             {"views", getInt(item, "views")},
                             {"likes", getInt(item, "likeCount")},
                             {"verified", getBool(item, "verified")},
                             {"key", isKey},
                             {"keyless", keyless},
                             {"patched", getBool(item, "isPatched")}});
    }
    out = json{{"page", page}, {"totalPages", totalPages}, {"items", items}};
    return true;
}

json ToolStateJson()
{
    const auto st = module::core::graphics::ui::ExternalToolGet();
    return json{{"tool", st.tool},
                {"hasTarget", st.has_target},
                {"onScreen", st.on_screen},
                {"pickSerial", st.pick_serial},
                {"pickedFullName", st.picked_full_name},
                {"selected", st.selected}};
}

// ---------------------------------------------------------------------------
// Method dispatch
// ---------------------------------------------------------------------------
json Dispatch(const std::string& method, const json& params, bool& ok, std::string& error)
{
    ok = true;
    try
    {
        if (method == "ping")
            return json{{"pong", true}, {"version", ModuleInfo::Version}};

        if (method == "state")
            return StateJson();

        if (method == "mcp.info")
        {
            return json{{"running", Mcp::IsRunning()},
                        {"port", Mcp::Port()},
                        {"url", Mcp::Url()},
                        {"command", Mcp::ClientCommand()}};
        }

        if (method == "external.set")
        {
            const bool enabled = params.value("enabled", true);
            module::core::graphics::ui::SetExternalUIMode(enabled);
            return json{{"external", module::core::graphics::ui::IsExternalUIMode()}};
        }

        if (method == "tools.set")
        {
            const std::string tool = params.value("tool", std::string("none"));
            int t = 4;
            if (tool == "select")
                t = 0;
            else if (tool == "move")
                t = 1;
            else if (tool == "rotate")
                t = 2;
            else if (tool == "scale")
                t = 3;
            std::vector<std::string> parts;
            if (params.contains("path") && params["path"].is_array())
            {
                for (const auto& p : params["path"])
                    if (p.is_string())
                        parts.push_back(p.get<std::string>());
            }
            std::vector<int> indices;
            if (params.contains("indices") && params["indices"].is_array())
            {
                for (const auto& v : params["indices"])
                    if (v.is_number())
                        indices.push_back(v.get<int>());
            }
            module::core::graphics::ui::ExternalToolSet(t, parts, indices);
            return ToolStateJson();
        }

        if (method == "tools.poll")
            return ToolStateJson();

        if (method == "browser.fetch")
        {
            const std::string query = params.value("query", std::string{});
            const int page = std::clamp(params.value("page", 1), 1, 100);
            json out;
            if (!BrowserFetchScriptBlox(query, page, out, error))
            {
                ok = false;
                return json::object();
            }
            return out;
        }

        if (method == "unload")
        {
            // Matches the internal UI's Unload button (exit(0)). Delay briefly
            // so the bridge HTTP response reaches the UI before the process exits.
            std::thread(
                []
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(350));
                    ExitProcess(0);
                })
                .detach();
            return json{{"ok", true}};
        }

        if (method == "settings.set")
        {
            const std::string key = params.value("key", std::string{});
            if (key == "toggleKeyVk")
            {
                module::core::graphics::c_graphics::set_toggle_key(params.value("value", 45));
            }
            else
            {
                const bool value = params.value("value", false);
                if (key == "antiAfk")
                {
                    antiafk::set_enabled(value);
                }
                else if (key == "autoExec")
                    FeatureGates::SetAutoExecEnabled(value);
                else if (key == "internalUI")
                {
                    FeatureGates::SetInternalUIEnabled(value);
                    module::core::graphics::c_graphics::set_ui_visible(value);
                }
                else if (key == "fpsOverlay")
                    FeatureGates::SetFpsOverlayEnabled(value);
                else if (key == "mcp")
                    FeatureGates::SetMcpEnabled(value);
                else if (key == "logs")
                    FeatureGates::SetLogsEnabled(value);
                else if (key == "oth")
                    FeatureGates::SetOthEnabled(value);
                else if (key == "raknet")
                    FeatureGates::SetRaknetEnabled(value);
                else if (key == "net")
                    FeatureGates::SetNetEnabled(value);
                else if (key == "autoUpdate")
                    FeatureGates::SetAutoUpdateEnabled(value);
                else
                {
                    ok = false;
                    error = "Unknown setting: " + key;
                    return json::object();
                }
            }
            return SettingsJson();
        }

        if (method == "saveinstance.get")
            return SaveInstanceToJson(SaveInstanceSettings::Get());

        if (method == "saveinstance.set")
        {
            auto cfg = SaveInstanceSettings::Get();
            ApplySaveInstanceJson(params.contains("config") ? params["config"] : params, cfg);
            SaveInstanceSettings::Normalize(cfg);
            SaveInstanceSettings::Store(cfg);
            return SaveInstanceToJson(SaveInstanceSettings::Get());
        }

        if (method == "saveinstance.run")
        {
            const uint64_t batchId = Instances::DispatchScript("saveinstance()", Instances::DispatchMode::Current);
            return json{{"batchId", batchId}};
        }

        if (method == "autoexec.list")
        {
            const auto self = Instances::GetSelf();
            json scripts = json::array();
            for (const auto& entry : AutoExec::ListScripts(self.placeId))
            {
                scripts.push_back(json{{"name", entry.name},
                                       {"fullPath", entry.fullPath},
                                       {"placeId", entry.placeId},
                                       {"enabled", entry.enabled}});
            }
            return json{{"placeId", self.placeId}, {"scripts", scripts}};
        }
        if (method == "autoexec.toggle")
        {
            const bool result =
                AutoExec::SetScriptEnabled(params.value("fullPath", std::string{}), params.value("enabled", true));
            return json{{"ok", result}};
        }
        if (method == "autoexec.save")
        {
            const std::string name = params.value("name", std::string("script.lua"));
            const std::string content = params.value("content", std::string{});
            const uint64_t placeId = params.value("placeId", uint64_t(0));
            const bool result = AutoExec::SaveScript(name, content, placeId);
            return json{{"ok", result}, {"name", name}, {"placeId", placeId}};
        }
        if (method == "autoexec.read")
        {
            std::string source;
            if (!AutoExec::ReadScript(params.value("fullPath", std::string{}), source))
            {
                ok = false;
                error = "Could not read autoexec script";
                return json::object();
            }
            return json{{"content", source}};
        }

        if (method == "blocklist.get")
        {
            const auto status = BlockList::GetStatus();
            json services = json::array();
            json functions = json::array();
            for (const char* name : BlockList::Services())
                services.push_back(
                    json{{"name", name ? name : ""}, {"blocked", BlockList::IsServiceBlocked(name ? name : "")}});
            for (const char* name : BlockList::Functions())
                functions.push_back(
                    json{{"name", name ? name : ""}, {"blocked", BlockList::IsFunctionBlocked(name ? name : "")}});
            return json{{"schema", status.schemaVersion},
                        {"migrated", status.migrated},
                        {"note", status.note},
                        {"services", services},
                        {"functions", functions}};
        }
        if (method == "blocklist.set")
        {
            const std::string kind = params.value("kind", std::string("function"));
            const std::string name = params.value("name", std::string{});
            const bool blocked = params.value("blocked", true);
            if (kind == "service")
                BlockList::SetServiceBlocked(name, blocked);
            else
                BlockList::SetFunctionBlocked(name, blocked);
            return json{{"ok", true}};
        }

        if (method == "emulator.state")
        {
            json result;
            EmulatorStateJson(result);
            return result;
        }
        if (method == "emulator.setflag")
        {
            const orion::emu_api::Api* api = EmuBridge::Api();
            if (!api || !api->flag_set)
            {
                ok = false;
                error = "Emulator not attached";
                return json::object();
            }
            const std::string name = params.value("name", std::string{});
            const int value = params.value("value", 0);
            return json{{"result", api->flag_set(name.c_str(), value)}};
        }
        if (method == "emulator.console")
        {
            const orion::emu_api::Api* api = EmuBridge::Api();
            if (!api || !api->console)
            {
                ok = false;
                error = "Emulator not attached";
                return json::object();
            }
            const int open = params.value("open", 1);
            if (open < 0)
                return json{{"result", api->console(-1)}};
            // Opening the console on the client can block inside AllocConsole/console
            // setup. Run it on a worker so bridge requests keep being served.
            static std::mutex consoleMutex;
            static int consoleDesired = -1;
            static std::atomic<bool> consoleWorker{false};
            {
                std::lock_guard<std::mutex> lock(consoleMutex);
                consoleDesired = open ? 1 : 0;
            }
            if (!consoleWorker.exchange(true, std::memory_order_acq_rel))
            {
                std::thread(
                    []()
                    {
                        for (;;)
                        {
                            int want = -1;
                            {
                                std::lock_guard<std::mutex> lock(consoleMutex);
                                want = consoleDesired;
                                consoleDesired = -1;
                                if (want < 0)
                                {
                                    consoleWorker.store(false, std::memory_order_release);
                                    return;
                                }
                            }
                            const orion::emu_api::Api* current = EmuBridge::Api();
                            if (current && current->console)
                                current->console(want);
                        }
                    })
                    .detach();
            }
            return json{{"result", open ? 1 : 0}, {"pending", true}};
        }
        if (method == "emulator.seed")
        {
            const orion::emu_api::Api* api = EmuBridge::Api();
            if (!api || !api->seed_set)
            {
                ok = false;
                error = "Emulator not attached";
                return json::object();
            }
            return json{{"result", api->seed_set(params.value("profile", std::string{}).c_str())}};
        }

        if (method == "updater.state" || method == "updater.check")
        {
            if (method == "updater.check")
                Updater::TriggerUpdate(false);
            return json{{"message", Updater::GetStatusMessage()},
                        {"available", Updater::IsUpdateAvailable()},
                        {"updating", Updater::IsUpdating()},
                        {"availableVersion", Updater::GetAvailableVersion()}};
        }
        if (method == "updater.trigger")
        {
            Updater::TriggerUpdate(params.value("apply", true));
            return json{{"message", Updater::GetStatusMessage()},
                        {"available", Updater::IsUpdateAvailable()},
                        {"updating", Updater::IsUpdating()}};
        }

        if (method == "logs.list")
        {
            auto snapshot = log_mgr.snapshot();
            const size_t limit = static_cast<size_t>(std::clamp(params.value("limit", 500), 1, 2000));
            const size_t start = snapshot->size() > limit ? snapshot->size() - limit : 0;
            json entries = json::array();
            for (size_t i = start; i < snapshot->size(); ++i)
            {
                const auto& e = (*snapshot)[i];
                if (!e.visible)
                    continue;
                entries.push_back(json{{"content", e.content},
                                       {"level", LogLevelToString(e.level)},
                                       {"source", e.source},
                                       {"message", e.message},
                                       {"color", e.color}});
            }
            return json{{"entries", entries}, {"total", snapshot->size()}};
        }
        if (method == "logs.clear")
        {
            log_mgr.clear_log_info();
            return json{{"ok", true}};
        }

        if (method == "instances.list")
        {
            json instances = json::array();
            for (const auto& info : Instances::GetInstances())
                instances.push_back(InstanceInfoJson(info));
            json batches = json::array();
            auto list = Instances::GetBatches();
            const size_t start = list.size() > 50 ? list.size() - 50 : 0;
            for (size_t i = start; i < list.size(); ++i)
                batches.push_back(BatchJson(list[i]));
            return json{
                {"self", InstanceInfoJson(Instances::GetSelf())}, {"instances", instances}, {"batches", batches}};
        }
        if (method == "dispatch.exec")
        {
            const std::string code = params.value("code", std::string{});
            if (code.empty())
            {
                error = "Nothing to execute";
                return json::object();
            }
            const std::string mode = params.value("mode", std::string("current"));
            uint64_t batchId = 0;
            if (mode == "all")
                batchId = Instances::DispatchScript(code, Instances::DispatchMode::All);
            else if (mode == "selected")
            {
                std::vector<std::string> ids;
                if (params.contains("ids") && params["ids"].is_array())
                    for (const auto& id : params["ids"])
                        if (id.is_string())
                            ids.push_back(id.get<std::string>());
                if (ids.empty())
                {
                    error = "No instances selected";
                    return json::object();
                }
                batchId = Instances::DispatchScriptToTargets(code, ids);
            }
            else
                batchId = Instances::DispatchScript(code, Instances::DispatchMode::Current);
            if (batchId == 0)
            {
                error = "No execution target available";
                return json::object();
            }
            return json{{"batchId", batchId}};
        }

        if (method == "game.console")
        {
            json args{{"since", params.value("since", 0)}, {"limit", std::clamp(params.value("limit", 200), 1, 500)}};
            if (params.contains("contains") && params["contains"].is_string())
                args["contains"] = params["contains"];
            json out;
            if (!RunToolJson("get_console", args, out, error))
            {
                ok = false;
                return json::object();
            }
            return out;
        }

        if (method == "game.info")
        {
            json out;
            if (!RunToolJson("get_game_info", json::object(), out, error))
            {
                ok = false;
                return json::object();
            }
            return out;
        }

        if (method == "explorer.tree")
        {
            json args{{"depth", params.value("depth", 4)}, {"max_children", params.value("max_children", 80)}};
            if (params.contains("path"))
                args["path"] = params["path"];
            json out;
            if (!RunToolJson("explorer_get_children", args, out, error))
            {
                ok = false;
                return json::object();
            }
            return out;
        }
        if (method == "explorer.props")
        {
            json out;
            if (!ExplorerProps(params, out, error))
            {
                ok = false;
                return json::object();
            }
            return out;
        }
        if (method == "explorer.setprop")
        {
            json out;
            if (!ExplorerSetProperty(params, out, error))
            {
                ok = false;
                return json::object();
            }
            return out;
        }
        if (method == "explorer.delete")
        {
            json out;
            if (!ExplorerDelete(params, out, error))
            {
                ok = false;
                return json::object();
            }
            return out;
        }
        if (method == "explorer.decompile")
        {
            json args{{"path", PathArray(params)}, {"max_chars", params.value("max_chars", 250000)}};
            json out;
            if (!RunToolJson("decompile_script", args, out, error))
            {
                ok = false;
                return json::object();
            }
            return out;
        }

        ok = false;
        error = "Unknown bridge method: " + method;
        return json::object();
    }
    catch (const std::exception& ex)
    {
        ok = false;
        error = ex.what();
        return json::object();
    }
}

void HandlePost(const httplib::Request& req, httplib::Response& res)
{
    res.set_header("Content-Type", "application/json");

    std::string token;
    {
        std::lock_guard<std::mutex> lock(g_tokenMutex);
        token = g_token;
    }
    const std::string auth = req.get_header_value("Authorization");
    if (auth != "Bearer " + token)
    {
        res.status = 401;
        res.set_content(json{{"ok", false}, {"error", "Unauthorized"}}.dump(), "application/json");
        return;
    }

    json body = json::parse(req.body, nullptr, false);
    if (body.is_discarded() || !body.is_object() || !body.contains("method") || !body["method"].is_string())
    {
        res.status = 400;
        res.set_content(json{{"ok", false}, {"error", "Malformed request"}}.dump(), "application/json");
        return;
    }

    bool ok = true;
    std::string error;
    const json params = body.contains("params") && body["params"].is_object() ? body["params"] : json::object();
    json result = Dispatch(body["method"].get<std::string>(), params, ok, error);
    if (ok)
        res.set_content(json{{"ok", true}, {"result", result}}.dump(-1, ' ', false, json::error_handler_t::replace),
                        "application/json");
    else
        res.set_content(json{{"ok", false}, {"error", error}}.dump(-1, ' ', false, json::error_handler_t::replace),
                        "application/json");
}

void ServerThread()
{
    const std::string token = GenerateToken();
    {
        std::lock_guard<std::mutex> lock(g_tokenMutex);
        g_token = token;
    }

    auto server = std::make_unique<httplib::Server>();
    server->new_task_queue = [] { return new httplib::ThreadPool(8); };
    server->set_payload_max_length(112 * 1024 * 1024);
    server->set_read_timeout(30, 0);
    server->set_write_timeout(30, 0);
    server->Post("/bridge", HandlePost);

    unsigned short bound = 0;
    for (unsigned short port = 6970; port <= 6984; ++port)
    {
        if (server->bind_to_port("127.0.0.1", port))
        {
            bound = port;
            break;
        }
    }
    if (bound == 0)
    {
        LOG_ERROR("Bridge", "No free bridge port in 6970-6984; external UI bridge disabled");
        return;
    }

    {
        std::lock_guard<std::mutex> lock(g_tokenMutex);
        g_server = std::move(server);
    }
    g_port.store(bound);
    g_running.store(true);
    WriteRegistration(bound, token);
    LOGF("Bridge", "Listening on 127.0.0.1:%u", static_cast<unsigned>(bound));
    g_server->listen_after_bind();
    g_running.store(false);
    LOG_INFO("Bridge", "Bridge listen loop returned");
}
} // namespace

void Initialize()
{
    static std::atomic<bool> started{false};
    if (started.exchange(true))
        return;
    std::thread(ServerThread).detach();
}

bool IsRunning()
{
    return g_running.load();
}

unsigned short Port()
{
    return g_port.load();
}
} // namespace Bridge
