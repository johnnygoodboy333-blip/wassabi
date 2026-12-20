#include "core/mcp/mcp_server.hpp"

#include <Windows.h>

#include <bcrypt.h>
#include <lstate.h>
#include <lualib.h>

#define CPPHTTPLIB_MBEDTLS_SUPPORT
#define CPPHTTPLIB_USE_NON_BLOCKING_GETADDRINFO
#include "core/diagnostics/log.hpp"
#include "core/features/feature_gates.hpp"
#include "core/module_info.hpp"
#include "renderer/ui/ui.hpp"

#include <cpp-httplib/httplib.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "bcrypt.lib")

namespace Mcp
{
namespace
{
using json = nlohmann::json;

constexpr uint16_t kFirstPort = 38210;
constexpr uint16_t kLastPort = 38229;
constexpr size_t kMaxResultChars = 200000;

std::atomic<bool> g_running{false};
std::atomic<uint16_t> g_port{0};
std::mutex g_stateMutex;
std::string g_token;
std::unique_ptr<httplib::Server> g_server;
std::thread g_listenThread;
std::atomic<long long> g_jobCounter{0};

// ---------------------------------------------------------------------------
// Token and info file. The token is generated once and kept in
// %LOCALAPPDATA%\Orion\mcp.token so the client configuration stays valid
// across game launches. Only this Windows user can read that folder.
// ---------------------------------------------------------------------------
std::filesystem::path DataFolder()
{
    wchar_t buffer[MAX_PATH]{};
    const DWORD len = GetEnvironmentVariableW(L"LOCALAPPDATA", buffer, MAX_PATH);
    if (len == 0 || len >= MAX_PATH)
        return {};
    return std::filesystem::path(std::wstring(buffer, len)) / L"Orion";
}

std::string RandomHex(size_t bytes)
{
    std::vector<unsigned char> raw(bytes);
    if (BCryptGenRandom(nullptr, raw.data(), static_cast<ULONG>(raw.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
        return {};
    static const char* const hex = "0123456789abcdef";
    std::string out;
    out.reserve(bytes * 2);
    for (const unsigned char b : raw)
    {
        out += hex[b >> 4];
        out += hex[b & 0xF];
    }
    return out;
}

std::string LoadOrCreateToken()
{
    const auto folder = DataFolder();
    if (folder.empty())
        return RandomHex(32);

    std::error_code ec;
    std::filesystem::create_directories(folder, ec);
    const auto path = folder / L"mcp.token";

    {
        std::ifstream in(path, std::ios::binary);
        std::string existing;
        if (in && std::getline(in, existing) && existing.size() == 64 &&
            existing.find_first_not_of("0123456789abcdef") == std::string::npos)
            return existing;
    }

    const std::string fresh = RandomHex(32);
    if (fresh.empty())
        return {};
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << fresh;
    return fresh;
}

bool ConstantTimeEquals(const std::string& a, const std::string& b)
{
    if (a.size() != b.size() || a.empty())
        return false;
    unsigned char diff = 0;
    for (size_t i = 0; i < a.size(); ++i)
        diff |= static_cast<unsigned char>(a[i]) ^ static_cast<unsigned char>(b[i]);
    return diff == 0;
}

// ---------------------------------------------------------------------------
// Running Luau on the game thread. Every tool is a Luau function body that
// runs inside task.spawn (so it may yield, e.g. decompile) as a "job"; the
// HTTP worker thread starts the job and then polls it.
// ---------------------------------------------------------------------------
struct LuaCall
{
    std::mutex mutex;
    std::condition_variable cv;
    bool done = false;
    bool ok = false;
    std::string out;
};

// Runs `driver` (a chunk taking `args...`) on the game thread. Strings and
// integers are the only argument types needed.
struct LuaArg
{
    bool isInteger = false;
    long long integer = 0;
    std::string text;
    static LuaArg Int(long long v)
    {
        LuaArg a;
        a.isInteger = true;
        a.integer = v;
        return a;
    }
    static LuaArg Str(std::string v)
    {
        LuaArg a;
        a.text = std::move(v);
        return a;
    }
};

bool CallLua(const std::string& driver, const std::vector<LuaArg>& args, std::string& out, int timeoutMs)
{
    auto call = std::make_shared<LuaCall>();
    module::core::graphics::ui::c_ui::queue_callback(
        [call, driver, args](lua_State* L)
        {
            std::string result;
            bool ok = false;
            const int top = lua_gettop(L);
            lua_getglobal(L, "loadstring");
            if (!lua_isfunction(L, -1))
            {
                result = "loadstring is unavailable on this Lua state";
            }
            else
            {
                lua_pushlstring(L, driver.data(), driver.size());
                lua_pushstring(L, "=mcp");
                if (lua_pcall(L, 2, 2, 0) != LUA_OK)
                {
                    const char* e = lua_tostring(L, -1);
                    result = e ? e : "loadstring failed";
                }
                else if (!lua_isfunction(L, -2))
                {
                    const char* e = lua_tostring(L, -1);
                    result = std::string("driver compile error: ") + (e ? e : "unknown");
                }
                else
                {
                    lua_pop(L, 1); // error slot; the function is now on top
                    for (const auto& a : args)
                    {
                        if (a.isInteger)
                            lua_pushinteger(L, static_cast<int>(a.integer));
                        else
                            lua_pushlstring(L, a.text.data(), a.text.size());
                    }
                    if (lua_pcall(L, static_cast<int>(args.size()), 1, 0) != LUA_OK)
                    {
                        const char* e = lua_tostring(L, -1);
                        result = e ? e : "driver error";
                    }
                    else
                    {
                        size_t len = 0;
                        const char* s = lua_tolstring(L, -1, &len);
                        if (s)
                            result.assign(s, len);
                        ok = true;
                    }
                }
            }
            lua_settop(L, top);
            {
                std::lock_guard<std::mutex> lock(call->mutex);
                call->ok = ok;
                call->out = std::move(result);
                call->done = true;
            }
            call->cv.notify_all();
        });

    std::unique_lock<std::mutex> lock(call->mutex);
    if (!call->cv.wait_for(lock, std::chrono::milliseconds(timeoutMs), [&] { return call->done; }))
    {
        out = "The game thread did not respond (is a game loaded and the module injected?)";
        return false;
    }
    out = call->out;
    return call->ok;
}

// clang-format off
const char* const kJobStart = R"LUA(
local id, preamble, body, argsJson = ...
local genv = (getgenv and getgenv()) or _G
genv.__mcp_jobs = genv.__mcp_jobs or {}
local job = { done = false }
genv.__mcp_jobs[id] = job
local HttpService = game:GetService("HttpService")
local fn, err = loadstring(preamble .. "\n" .. body, "=mcp_tool")
if not fn then
    job.done = true
    job.ok = false
    job.err = "compile: " .. tostring(err)
    return "started"
end
task.spawn(function()
    local ok, res = xpcall(function()
        return fn(HttpService:JSONDecode(argsJson), id, job)
    end, function(e) return debug.traceback(tostring(e), 2) end)
    if ok then
        local eok, enc = pcall(HttpService.JSONEncode, HttpService, res)
        job.ok = eok
        if eok then job.result = enc else job.err = "encode: " .. tostring(enc) end
    else
        job.ok = false
        job.err = tostring(res)
    end
    job.done = true
end)
return "started"
)LUA";

const char* const kJobPoll = R"LUA(
local id, final = ...
local genv = (getgenv and getgenv()) or _G
local HttpService = game:GetService("HttpService")
local jobs = genv.__mcp_jobs
local job = jobs and jobs[id]
if not job then return HttpService:JSONEncode({ missing = true }) end
local out = { done = job.done, ok = job.ok, result = job.result, err = job.err }
if (not job.done) and final == 1 and job.partial then out.partial = job.partial end
if job.done or final == 1 then jobs[id] = nil end
local ok, enc = pcall(HttpService.JSONEncode, HttpService, out)
if ok then return enc end
return HttpService:JSONEncode({ done = job.done, ok = false, err = "poll encode: " .. tostring(enc) })
)LUA";

// Shared helpers prepended to every tool body.
const char* const kPreamble = R"LUA(
local genv = (getgenv and getgenv()) or _G
local HttpService = game:GetService("HttpService")

local function ensureConsole()
    if genv.__mcp_console then return genv.__mcp_console end
    local c = { seq = 0, items = {} }
    genv.__mcp_console = c
    local function add(msg, ty)
        c.seq += 1
        local name = string.gsub(tostring(ty), "Enum%.MessageType%.", "")
        c.items[#c.items + 1] = { seq = c.seq, type = name, text = tostring(msg) }
        if #c.items > 1000 then table.remove(c.items, 1) end
    end
    pcall(function()
        local LogService = game:GetService("LogService")
        for _, e in ipairs(LogService:GetLogHistory()) do add(e.message, e.messageType) end
        LogService.MessageOut:Connect(function(msg, ty) add(msg, ty) end)
    end)
    return c
end
ensureConsole()

local function resolve(p)
    if p == nil then return game end
    local parts
    if type(p) == "table" then
        parts = {}
        for i, v in ipairs(p) do parts[i] = tostring(v) end
    else
        parts = {}
        for seg in string.gmatch(tostring(p), "[^%.]+") do parts[#parts + 1] = seg end
    end
    if parts[1] == "game" then table.remove(parts, 1) end
    local cur = game
    for i, name in ipairs(parts) do
        local nxt = cur:FindFirstChild(name)
        if not nxt and cur == game then
            local ok, svc = pcall(game.GetService, game, name)
            if ok then nxt = svc end
        end
        if not nxt then return nil, "not found: " .. table.concat(parts, ".", 1, i) end
        cur = nxt
    end
    return cur
end

local function ser(v)
    local t = typeof(v)
    if t == "string" or t == "boolean" then return v end
    if t == "number" then
        if v ~= v or v == math.huge or v == -math.huge then return tostring(v) end
        return v
    end
    if t == "nil" then return "nil" end
    if t == "Instance" then return { type = "Instance", value = v:GetFullName(), class = v.ClassName } end
    return { type = t, value = tostring(v) }
end

local function pathOf(inst)
    local p, c = {}, inst
    while c and c ~= game do
        table.insert(p, 1, c.Name)
        c = c.Parent
    end
    return p
end
)LUA";

const char* const kBodyExecute = R"LUA(
local args, id, job = ...
if type(args.code) ~= "string" or args.code == "" then return { ok = false, error = "code is required" } end
local buf = {}
job.partial = buf
local function push(kind, ...)
    local n = select("#", ...)
    local t = {}
    for i = 1, n do t[i] = tostring((select(i, ...))) end
    buf[#buf + 1] = { kind = kind, text = table.concat(t, "\t") }
    if #buf > 500 then table.remove(buf, 1) end
end
genv.__mcp_io = genv.__mcp_io or {}
-- Capture the output for the caller AND pass it through to the real print/warn
-- so it still shows up in the game's console and any console UI.
local realPrint, realWarn = print, warn
genv.__mcp_io[id] = {
    print = function(...) push("print", ...) return realPrint(...) end,
    warn = function(...) push("warn", ...) return realWarn(...) end,
}
genv.__mcp_io[id - 20] = nil
local prefix = "local print, warn = __mcp_io[" .. tostring(id) .. "].print, __mcp_io[" .. tostring(id) .. "].warn; "
local fn, err = loadstring(prefix .. args.code, "=mcp")
if not fn then return { ok = false, error = tostring(err), output = buf } end
local res = table.pack(xpcall(fn, function(e) return debug.traceback(tostring(e), 2) end))
local out = { ok = res[1], output = buf }
if res[1] then
    out.returns = {}
    for i = 2, res.n do out.returns[#out.returns + 1] = ser(res[i]) end
else
    out.error = tostring(res[2])
end
return out
)LUA";

const char* const kBodyConsole = R"LUA(
local args = ...
local c = ensureConsole()
local since = tonumber(args.since) or 0
local limit = math.clamp(tonumber(args.limit) or 100, 1, 500)
local needle = args.contains and string.lower(tostring(args.contains)) or nil
local sel = {}
for _, e in ipairs(c.items) do
    if e.seq > since and (not needle or string.find(string.lower(e.text), needle, 1, true)) then
        sel[#sel + 1] = e
    end
end
local start = math.max(1, #sel - limit + 1)
local out = {}
for i = start, #sel do out[#out + 1] = sel[i] end
return { entries = out, latest_seq = c.seq, dropped = start - 1 }
)LUA";

const char* const kBodyChildren = R"LUA(
local args = ...
local root, err = resolve(args.path)
if not root then return { error = err } end
local maxDepth = math.clamp(tonumber(args.depth) or 1, 1, 6)
local perNode = math.clamp(tonumber(args.max_children) or 100, 1, 500)
local budget = 2000
local function walk(inst, depth)
    local kids = inst:GetChildren()
    local node = { name = inst.Name, class = inst.ClassName, child_count = #kids }
    if depth < maxDepth and #kids > 0 then
        node.children = {}
        for i, k in ipairs(kids) do
            if i > perNode or budget <= 0 then
                node.truncated = true
                break
            end
            budget -= 1
            node.children[#node.children + 1] = walk(k, depth + 1)
        end
    end
    return node
end
return { path = pathOf(root), tree = walk(root, 0), budget_exhausted = budget <= 0 }
)LUA";

const char* const kBodyFind = R"LUA(
local args = ...
if args.query == nil and args.class_name == nil then
    return { error = "give query and/or class_name" }
end
local root, err = resolve(args.root)
if not root then return { error = err } end
local q = args.query and string.lower(tostring(args.query)) or nil
local cls = args.class_name and tostring(args.class_name) or nil
local limit = math.clamp(tonumber(args.limit) or 50, 1, 200)
local maxScan = 300000
local out, scanned = {}, 0
for _, d in ipairs(root:GetDescendants()) do
    scanned += 1
    if scanned > maxScan then break end
    if (not q or string.find(string.lower(d.Name), q, 1, true)) and (not cls or d:IsA(cls)) then
        out[#out + 1] = { name = d.Name, class = d.ClassName, full_name = d:GetFullName(), path = pathOf(d) }
        if #out >= limit then break end
    end
end
return { matches = out, scanned = scanned, truncated = (#out >= limit) or (scanned > maxScan) }
)LUA";

const char* const kBodyProps = R"LUA(
local args = ...
local inst, err = resolve(args.path)
if not inst then return { error = err } end
local names = args.properties
if type(names) ~= "table" or #names == 0 then names = { "Name", "ClassName", "Parent" } end
local props, errs = {}, {}
for _, n in ipairs(names) do
    local ok, v = pcall(function() return inst[tostring(n)] end)
    if ok then props[tostring(n)] = ser(v) else errs[tostring(n)] = tostring(v) end
end
local attrs = {}
pcall(function() for k, v in pairs(inst:GetAttributes()) do attrs[k] = ser(v) end end)
local tags = {}
pcall(function() tags = inst:GetTags() end)
return { full_name = inst:GetFullName(), class = inst.ClassName, properties = props,
         property_errors = errs, attributes = attrs, tags = tags }
)LUA";

const char* const kBodyDecompile = R"LUA(
local args = ...
local inst, err = resolve(args.path)
if not inst then return { error = err } end
if not inst:IsA("LuaSourceContainer") then return { error = "not a script: " .. inst.ClassName } end
if type(decompile) ~= "function" then return { error = "decompile is unavailable in this environment" } end
local ok, src = pcall(decompile, inst)
if not ok then return { error = tostring(src) } end
src = tostring(src)
local limit = math.clamp(tonumber(args.max_chars) or 200000, 1000, 1000000)
local truncated = #src > limit
if truncated then src = string.sub(src, 1, limit) end
return { full_name = inst:GetFullName(), class = inst.ClassName, source = src, truncated = truncated }
)LUA";

const char* const kBodyGameInfo = R"LUA(
local lp = game:GetService("Players").LocalPlayer
return {
    place_id = game.PlaceId, game_id = game.GameId, job_id = game.JobId,
    place_version = game.PlaceVersion,
    local_player = lp and { name = lp.Name, user_id = lp.UserId } or nil,
}
)LUA";
// clang-format on

struct ToolDef
{
    const char* name;
    const char* description;
    const char* schema; // JSON schema text
    const char* body;
    bool readOnly;
    int defaultWaitMs;
};

const ToolDef kTools[] = {
    {"execute_luau",
     "Run Luau code in the current Roblox game with the executor environment. print/warn output of this code is "
     "captured and returned together with the returned values. The call returns when the code finishes or "
     "wait_ms elapses; code still running after that continues in the game but its later output is not captured "
     "(use get_console for global output).",
     R"J({"type":"object","properties":{"code":{"type":"string","description":"Luau source to run"},"wait_ms":{"type":"integer","description":"Max time to wait for completion, 100-60000, default 5000"}},"required":["code"]})J",
     kBodyExecute, false, 5000},
    {"get_console",
     "Read the game's console output (LogService: print, warn, error from all scripts). Capture starts at the first "
     "MCP call after joining a game and is backfilled from the log history. Use since=latest_seq from a previous "
     "call to read only new lines.",
     R"J({"type":"object","properties":{"since":{"type":"integer","description":"Only entries with seq greater than this"},"limit":{"type":"integer","description":"Max entries, 1-500, default 100 (newest kept)"},"contains":{"type":"string","description":"Case-insensitive substring filter"}}})J",
     kBodyConsole, true, 15000},
    {"explorer_get_children",
     "List the DataModel tree under an instance. path is a dotted string like \"Workspace.Map\" or an array of "
     "names (use the array when a name contains a dot). Omit path for the DataModel root.",
     R"J({"type":"object","properties":{"path":{"description":"Dotted string or array of names","anyOf":[{"type":"string"},{"type":"array","items":{"type":"string"}}]},"depth":{"type":"integer","description":"1-6, default 1"},"max_children":{"type":"integer","description":"Per node, 1-500, default 100"}}})J",
     kBodyChildren, true, 15000},
    {"explorer_find",
     "Search descendants by name substring and/or class (IsA). Returns full names and path arrays usable as path "
     "in the other explorer tools.",
     R"J({"type":"object","properties":{"query":{"type":"string","description":"Case-insensitive name substring"},"class_name":{"type":"string","description":"Class or base class, e.g. RemoteEvent, BasePart"},"root":{"description":"Search root, same format as path","anyOf":[{"type":"string"},{"type":"array","items":{"type":"string"}}]},"limit":{"type":"integer","description":"1-200, default 50"}}})J",
     kBodyFind, true, 30000},
    {"explorer_get_properties",
     "Read named properties of one instance (plus its attributes and tags). Pass the property names you want; "
     "default is Name, ClassName, Parent.",
     R"J({"type":"object","properties":{"path":{"description":"Dotted string or array of names","anyOf":[{"type":"string"},{"type":"array","items":{"type":"string"}}]},"properties":{"type":"array","items":{"type":"string"}}},"required":["path"]})J",
     kBodyProps, true, 15000},
    {"decompile_script", "Decompile a LocalScript, ModuleScript or Script by path using the module's decompiler.",
     R"J({"type":"object","properties":{"path":{"description":"Dotted string or array of names","anyOf":[{"type":"string"},{"type":"array","items":{"type":"string"}}]},"max_chars":{"type":"integer","description":"Truncate source, default 200000"}},"required":["path"]})J",
     kBodyDecompile, true, 60000},
    {"get_game_info", "PlaceId, GameId, JobId and the local player of the current game.",
     R"J({"type":"object","properties":{}})J", kBodyGameInfo, true, 15000},
};

// Lowercase product name used as the MCP server name ("orion", ...).
std::string ServerName()
{
    std::string name = ModuleInfo::ExecutorName;
    std::transform(name.begin(), name.end(), name.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return name;
}

const ToolDef* FindTool(const std::string& name)
{
    for (const auto& t : kTools)
        if (name == t.name)
            return &t;
    return nullptr;
}

// Returns true and fills `text` on success; false with an error message on failure.
bool RunTool(const ToolDef& tool, const json& arguments, std::string& text)
{
    const long long id = ++g_jobCounter;
    json argsObj = arguments.is_object() ? arguments : json::object();

    int waitMs = tool.defaultWaitMs;
    if (std::string(tool.name) == "execute_luau" && argsObj.contains("wait_ms") &&
        argsObj["wait_ms"].is_number_integer())
        waitMs = std::clamp(argsObj["wait_ms"].get<int>(), 100, 60000);

    std::string out;
    if (!CallLua(kJobStart,
                 {LuaArg::Int(id), LuaArg::Str(kPreamble), LuaArg::Str(tool.body), LuaArg::Str(argsObj.dump())}, out,
                 10000))
    {
        text = out;
        return false;
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(waitMs);
    json state;
    bool finished = false;
    while (true)
    {
        const bool last = std::chrono::steady_clock::now() >= deadline;
        std::string pollOut;
        if (!CallLua(kJobPoll, {LuaArg::Int(id), LuaArg::Int(last ? 1 : 0)}, pollOut, 10000))
        {
            text = pollOut;
            return false;
        }
        state = json::parse(pollOut, nullptr, false);
        if (state.is_discarded() || !state.is_object())
        {
            text = "Malformed poll response";
            return false;
        }
        if (state.value("missing", false))
        {
            text = "Job vanished (the game state was reset, e.g. by a teleport)";
            return false;
        }
        if (state.value("done", false))
        {
            finished = true;
            break;
        }
        if (last)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    json result;
    if (finished)
    {
        if (!state.value("ok", false))
        {
            text = state.value("err", std::string("tool failed"));
            return false;
        }
        result = json::parse(state.value("result", std::string("null")), nullptr, false);
        if (result.is_discarded())
            result = json::object();
        // Tool-level errors come back as {error = "..."}; surface them as errors.
        if (result.is_object() && result.contains("error") && result["error"].is_string() &&
            std::string(tool.name) != "execute_luau")
        {
            text = result["error"].get<std::string>();
            return false;
        }
    }
    else
    {
        result = json::object();
        result["ok"] = false;
        result["timed_out"] = true;
        result["note"] = "Still running after wait_ms; later output is not captured here. Use get_console.";
        if (state.contains("partial"))
            result["output"] = state["partial"];
    }

    text = result.dump(-1, ' ', false, json::error_handler_t::replace);
    if (text.size() > kMaxResultChars)
    {
        size_t cut = kMaxResultChars;
        while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80)
            --cut; // do not split a UTF-8 sequence
        text.resize(cut);
        text += "\n[truncated by MCP server]";
    }
    return true;
}

// ---------------------------------------------------------------------------
// JSON-RPC / MCP
// ---------------------------------------------------------------------------
json RpcError(const json& id, int code, const std::string& message)
{
    return {{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", code}, {"message", message}}}};
}

json RpcResult(const json& id, json result)
{
    return {{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(result)}};
}

json ToolsList()
{
    json tools = json::array();
    for (const auto& t : kTools)
    {
        tools.push_back({{"name", t.name},
                         {"description", t.description},
                         {"inputSchema", json::parse(t.schema)},
                         {"annotations", {{"readOnlyHint", t.readOnly}, {"openWorldHint", false}}}});
    }
    return tools;
}

// Returns a response, or null json for a notification (no reply body).
json HandleMessage(const json& msg)
{
    if (!msg.is_object() || msg.value("jsonrpc", "") != "2.0" || !msg.contains("method") || !msg["method"].is_string())
        return RpcError(msg.is_object() && msg.contains("id") ? msg["id"] : json(nullptr), -32600, "Invalid Request");

    const std::string method = msg["method"].get<std::string>();
    const bool hasId = msg.contains("id");
    if (!hasId)
        return nullptr; // notification, e.g. notifications/initialized
    const json id = msg["id"];
    const json params = msg.contains("params") ? msg["params"] : json::object();

    if (method == "initialize")
    {
        static const char* const supported[] = {"2025-06-18", "2025-03-26", "2024-11-05"};
        std::string version = supported[0];
        if (params.is_object() && params.contains("protocolVersion") && params["protocolVersion"].is_string())
        {
            const std::string requested = params["protocolVersion"].get<std::string>();
            for (const char* s : supported)
                if (requested == s)
                    version = requested;
        }
        return RpcResult(
            id, {{"protocolVersion", version},
                 {"capabilities", {{"tools", {{"listChanged", false}}}}},
                 {"serverInfo", {{"name", ServerName()}, {"version", ModuleInfo::Version}}},
                 {"instructions",
                  "Tools run inside the live Roblox client this module is injected into. A game must be loaded "
                  "for them to respond."}});
    }
    if (method == "ping")
        return RpcResult(id, json::object());
    if (method == "tools/list")
        return RpcResult(id, {{"tools", ToolsList()}});
    if (method == "tools/call")
    {
        if (!params.is_object() || !params.contains("name") || !params["name"].is_string())
            return RpcError(id, -32602, "Missing tool name");
        const ToolDef* tool = FindTool(params["name"].get<std::string>());
        if (!tool)
            return RpcError(id, -32602, "Unknown tool: " + params["name"].get<std::string>());
        std::string text;
        const bool ok = RunTool(*tool, params.contains("arguments") ? params["arguments"] : json::object(), text);
        return RpcResult(id, {{"content", json::array({{{"type", "text"}, {"text", text}}})}, {"isError", !ok}});
    }
    return RpcError(id, -32601, "Method not found: " + method);
}

bool IsLoopbackHost(std::string value)
{
    // Strip scheme (Origin header) and port.
    const auto scheme = value.find("://");
    if (scheme != std::string::npos)
        value = value.substr(scheme + 3);
    if (!value.empty() && value.front() == '[')
    {
        const auto close = value.find(']');
        value = close == std::string::npos ? value : value.substr(0, close + 1);
    }
    else
    {
        const auto colon = value.find(':');
        if (colon != std::string::npos)
            value = value.substr(0, colon);
    }
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value == "127.0.0.1" || value == "localhost" || value == "[::1]";
}

void HandlePost(const httplib::Request& req, httplib::Response& res)
{
    std::string token;
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        token = g_token;
    }

    if (!IsLoopbackHost(req.get_header_value("Host")) ||
        (req.has_header("Origin") && !IsLoopbackHost(req.get_header_value("Origin"))))
    {
        res.status = 403;
        res.set_content("{\"error\":\"forbidden host\"}", "application/json");
        return;
    }

    const std::string auth = req.get_header_value("Authorization");
    static const std::string prefix = "Bearer ";
    if (auth.size() <= prefix.size() || auth.compare(0, prefix.size(), prefix) != 0 ||
        !ConstantTimeEquals(auth.substr(prefix.size()), token))
    {
        res.status = 401;
        res.set_header("WWW-Authenticate", "Bearer");
        res.set_content("{\"error\":\"unauthorized\"}", "application/json");
        return;
    }

    json body = json::parse(req.body, nullptr, false);
    if (body.is_discarded())
    {
        res.status = 400;
        res.set_content(RpcError(nullptr, -32700, "Parse error").dump(), "application/json");
        return;
    }

    if (body.is_array())
    {
        json replies = json::array();
        for (const auto& m : body)
        {
            json r = HandleMessage(m);
            if (!r.is_null())
                replies.push_back(std::move(r));
        }
        if (replies.empty())
        {
            res.status = 202;
            return;
        }
        res.set_content(replies.dump(-1, ' ', false, json::error_handler_t::replace), "application/json");
        return;
    }

    json reply = HandleMessage(body);
    if (reply.is_null())
    {
        res.status = 202;
        return;
    }
    res.set_content(reply.dump(-1, ' ', false, json::error_handler_t::replace), "application/json");
}

void WriteInfoFile(uint16_t port)
{
    const auto folder = DataFolder();
    if (folder.empty())
        return;
    std::ofstream out(folder / L"mcp.json", std::ios::binary | std::ios::trunc);
    json info = {
        {"url", "http://127.0.0.1:" + std::to_string(port) + "/mcp"}, {"port", port}, {"pid", GetCurrentProcessId()}};
    out << info.dump(2);
}

void DeleteInfoFile()
{
    const auto folder = DataFolder();
    if (folder.empty())
        return;
    std::error_code ec;
    std::filesystem::remove(folder / L"mcp.json", ec);
}

void StartServer()
{
    const std::string token = LoadOrCreateToken();
    if (token.empty())
    {
        LOGF("Mcp", "Could not create an auth token; MCP server not started");
        return;
    }

    auto server = std::make_unique<httplib::Server>();
    server->new_task_queue = [] { return new httplib::ThreadPool(4); };
    server->set_payload_max_length(8 * 1024 * 1024);
    server->set_read_timeout(10, 0);
    server->set_write_timeout(10, 0);
    server->Post("/mcp", HandlePost);
    auto notAllowed = [](const httplib::Request&, httplib::Response& res)
    {
        res.status = 405;
        res.set_header("Allow", "POST");
    };
    server->Get("/mcp", notAllowed);
    server->Delete("/mcp", notAllowed);

    uint16_t bound = 0;
    for (uint16_t port = kFirstPort; port <= kLastPort; ++port)
    {
        if (server->bind_to_port("127.0.0.1", port))
        {
            bound = port;
            break;
        }
    }
    if (bound == 0)
    {
        LOGF("Mcp", "No free port in %u-%u; MCP server not started", kFirstPort, kLastPort);
        return;
    }

    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        g_token = token;
        g_server = std::move(server);
    }
    g_port.store(bound);
    g_running.store(true);
    WriteInfoFile(bound);

    httplib::Server* raw = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        raw = g_server.get();
    }
    g_listenThread = std::thread([raw] { raw->listen_after_bind(); });
    LOGF("Mcp", "MCP server listening on 127.0.0.1:%u", bound);
}

void StopServer()
{
    httplib::Server* raw = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        raw = g_server.get();
    }
    if (raw)
        raw->stop();
    if (g_listenThread.joinable())
        g_listenThread.join();
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        g_server.reset();
    }
    g_running.store(false);
    g_port.store(0);
    DeleteInfoFile();
    LOGF("Mcp", "MCP server stopped");
}

void WatcherLoop()
{
    while (true)
    {
        const bool want = FeatureGates::McpEnabled();
        if (want && !g_running.load())
            StartServer();
        else if (!want && g_running.load())
            StopServer();
        Sleep(500);
    }
}
} // namespace

void Initialize()
{
    static std::atomic<bool> started{false};
    if (started.exchange(true))
        return;
    std::thread(WatcherLoop).detach();
}

bool IsRunning()
{
    return g_running.load();
}

uint16_t Port()
{
    return g_port.load();
}

std::string Url()
{
    const uint16_t port = g_port.load();
    return port ? "http://127.0.0.1:" + std::to_string(port) + "/mcp" : std::string();
}

std::string ClientCommand()
{
    const uint16_t port = g_port.load();
    if (!port)
        return {};
    std::string token;
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        token = g_token;
    }
    return "claude mcp add --transport http " + ServerName() + " " + Url() + " --header \"Authorization: Bearer " +
           token + "\"";
}
} // namespace Mcp
