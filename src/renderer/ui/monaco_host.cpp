#include "renderer/ui/monaco_host.hpp"

#include "core/diagnostics/log.hpp"
#include "renderer/graphics.hpp"

#include <WebView2.h>
#include <WebView2EnvironmentOptions.h>
#include <nlohmann/json.hpp>
#include <objbase.h>

#include <atomic>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace module::core::graphics::ui::monaco
{
namespace
{
constexpr UINT WM_APP_INPUT = WM_APP + 41;
constexpr UINT WM_APP_RECT = WM_APP + 42;
constexpr UINT_PTR kCaptureTimer = 1;
// Nothing is captured: the tick only polls Monaco for text/cursor changes and
// pushes host-originated text. The editor repaints itself through DWM.
constexpr int kCaptureIntervalMs = 16;

struct InputEvent
{
    UINT msg = 0;
    WPARAM wparam = 0;
    LPARAM lparam = 0;
    int x = 0;
    int y = 0;
};

struct State
{
    std::mutex mutex;
    std::atomic<bool> started{false};
    std::atomic<ULONGLONG> last_attempt_ms{0};
    std::atomic<bool> ready{false};
    std::atomic<bool> failed{false};
    std::atomic<bool> active{false};
    std::atomic<bool> focused{false};
    std::atomic<ULONGLONG> last_rect_tick_ms{0};
    std::atomic<HWND> game_hwnd{nullptr};
    std::atomic<ULONGLONG> last_game_move_ms{0};
    std::atomic<int> hover_x{-1};
    std::atomic<int> hover_y{-1};
    std::atomic<bool> hover_pending{false};
    std::atomic<bool> hover_inside{false};
    std::atomic<bool> hover_leave{false};
    ULONGLONG last_poll_ms = 0;   // host thread only
    bool applied_visible = false; // host thread only
    bool owned = false;           // host thread only
    HWND host = nullptr;
    HWND widget = nullptr;
    ICoreWebView2Controller* controller = nullptr;
    ICoreWebView2* webview = nullptr;
    RECT rect{0, 0, 0, 0};
    RECT applied{0, 0, 0, 0};        // size last applied to the controller
    RECT applied_screen{0, 0, 0, 0}; // screen position last applied to the window
    std::string text;
    std::string pushed;
    bool pushed_pending = false;
    std::string last_pushed;
    bool text_dirty = false;
    int cursor_line = 1;
    int cursor_col = 1;
};

State& S()
{
    static State state;
    return state;
}

const wchar_t* kHostClass = L"OrionMonacoHost";
// Parked off the desktop until the panel reports a rectangle.
constexpr int kHostOffscreenX = -32000;
constexpr int kHostOffscreenY = -32000;

const wchar_t* kHtml = LR"HTML(<!DOCTYPE html>
<html><head><meta charset="utf-8">
<style>
html,body{margin:0;height:100%;background:#0c0d10;overflow:hidden}
.monaco-editor,.monaco-editor-background,.monaco-editor .margin{background:#0c0d10!important}
</style>
<script src="https://cdnjs.cloudflare.com/ajax/libs/monaco-editor/0.39.0/min/vs/loader.min.js"></script>
</head><body><div id="c" style="width:100%;height:100%"></div>
<script>
var suppress=false, timer=null;
function post(o){ if(window.chrome&&chrome.webview) chrome.webview.postMessage(JSON.stringify(o)); }
require.config({paths:{vs:'https://cdnjs.cloudflare.com/ajax/libs/monaco-editor/0.39.0/min/vs'}});
require(['vs/editor/editor.main'], function(){
  monaco.editor.defineTheme('orion',{base:'vs-dark',inherit:true,rules:[],colors:{
    'editor.background':'#0c0d10','editorGutter.background':'#0c0d10','editorLineNumber.foreground':'#4b4f5a',
    'editorLineNumber.activeForeground':'#c8ccd6','editor.selectionBackground':'#7C5CFF66','editor.inactiveSelectionBackground':'#7C5CFF33',
    'editor.lineHighlightBackground':'#14161b','editorCursor.foreground':'#f3f4f7'}});
  var ed = monaco.editor.create(document.getElementById('c'), {
    value:'', language:'lua', theme:'orion', automaticLayout:true, minimap:{enabled:false},
    fontFamily:'Cascadia Mono, Consolas, monospace', fontSize:13, scrollBeyondLastLine:false,
    renderLineHighlight:'all', padding:{top:8,bottom:8}, tabSize:4, insertSpaces:true
  });
  window.orionSetCode = function(v){ if(ed.getValue()!==v){ suppress=true; ed.setValue(v); suppress=false; } };
  window.orionGetCode = function(){ return ed.getValue(); };
  window.orionGetCursor = function(){ var p=ed.getPosition(); return {line:p?p.lineNumber:1,col:p?p.column:1}; };
  ed.onDidChangeModelContent(function(){
    if(suppress) return;
    clearTimeout(timer);
    timer=setTimeout(function(){ post({type:'text', value:ed.getValue()}); }, 60);
  });
  ed.onDidChangeCursorPosition(function(e){ post({type:'cursor', line:e.position.lineNumber, col:e.position.column}); });
  post({type:'ready'});
});
</script></body></html>)HTML";

template <typename Interface> class HandlerBase : public Interface
{
  public:
    ULONG STDMETHODCALLTYPE AddRef() override
    {
        return ++refs_;
    }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG r = --refs_;
        if (r == 0)
            delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override
    {
        if (!ppv)
            return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(Interface))
        {
            *ppv = static_cast<Interface*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

  protected:
    std::atomic<ULONG> refs_{1};
};

class EnvCreatedHandler final : public HandlerBase<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>
{
  public:
    explicit EnvCreatedHandler(std::function<void(HRESULT, ICoreWebView2Environment*)> fn) : fn_(std::move(fn)) {}
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT errorCode, ICoreWebView2Environment* env) override
    {
        fn_(errorCode, env);
        return S_OK;
    }

  private:
    std::function<void(HRESULT, ICoreWebView2Environment*)> fn_;
};

class ControllerCreatedHandler final : public HandlerBase<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>
{
  public:
    explicit ControllerCreatedHandler(std::function<void(HRESULT, ICoreWebView2Controller*)> fn) : fn_(std::move(fn)) {}
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT errorCode, ICoreWebView2Controller* controller) override
    {
        fn_(errorCode, controller);
        return S_OK;
    }

  private:
    std::function<void(HRESULT, ICoreWebView2Controller*)> fn_;
};

class ScriptHandler final : public HandlerBase<ICoreWebView2ExecuteScriptCompletedHandler>
{
  public:
    explicit ScriptHandler(std::function<void(HRESULT, LPCWSTR)> fn) : fn_(std::move(fn)) {}
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT errorCode, LPCWSTR result) override
    {
        fn_(errorCode, result);
        return S_OK;
    }

  private:
    std::function<void(HRESULT, LPCWSTR)> fn_;
};

std::string narrow(const wchar_t* wide);

void poll_editor_state(ICoreWebView2* webview)
{
    if (!webview)
        return;
    const wchar_t* js = L"({ready:!!window.orionGetCode,code:window.orionGetCode?window.orionGetCode():null,"
                        L"cursor:window.orionGetCursor?window.orionGetCursor():null})";
    webview->ExecuteScript(js, new ScriptHandler(
                                   [](HRESULT hr, LPCWSTR result)
                                   {
                                       if (FAILED(hr) || !result)
                                           return;
                                       State& s = S();
                                       try
                                       {
                                           const auto msg = nlohmann::json::parse(narrow(result));
                                           if (!msg.value("ready", false))
                                               return;
                                           if (!s.ready.load())
                                           {
                                               s.ready.store(true);
                                               LOGF("Monaco", "editor ready (poll)");
                                           }
                                           if (msg.contains("code") && !msg["code"].is_null())
                                           {
                                               const std::string code = msg.value("code", "");
                                               std::lock_guard<std::mutex> lock(s.mutex);
                                               if (code != s.text)
                                               {
                                                   s.text = code;
                                                   s.text_dirty = true;
                                               }
                                           }
                                           if (msg.contains("cursor") && !msg["cursor"].is_null())
                                           {
                                               const auto cursor = msg["cursor"];
                                               const int line = cursor.value("line", 1);
                                               const int col = cursor.value("col", 1);
                                               std::lock_guard<std::mutex> lock(s.mutex);
                                               if (line != s.cursor_line || col != s.cursor_col)
                                               {
                                                   s.cursor_line = line;
                                                   s.cursor_col = col;
                                               }
                                           }
                                       }
                                       catch (...)
                                       {
                                       }
                                   }));
}

class MessageHandler final : public HandlerBase<ICoreWebView2WebMessageReceivedEventHandler>
{
  public:
    explicit MessageHandler(std::function<void(ICoreWebView2WebMessageReceivedEventArgs*)> fn) : fn_(std::move(fn)) {}
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) override
    {
        fn_(args);
        return S_OK;
    }

  private:
    std::function<void(ICoreWebView2WebMessageReceivedEventArgs*)> fn_;
};

class NavigationHandler final : public HandlerBase<ICoreWebView2NavigationCompletedEventHandler>
{
  public:
    explicit NavigationHandler(std::function<void(HRESULT, BOOL)> fn) : fn_(std::move(fn)) {}
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs* args) override
    {
        BOOL success = FALSE;
        COREWEBVIEW2_WEB_ERROR_STATUS status = COREWEBVIEW2_WEB_ERROR_STATUS_UNKNOWN;
        if (args)
        {
            args->get_IsSuccess(&success);
            args->get_WebErrorStatus(&status);
        }
        fn_(HRESULT_FROM_WIN32(static_cast<DWORD>(status)), success);
        return S_OK;
    }

  private:
    std::function<void(HRESULT, BOOL)> fn_;
};

std::wstring widen(const std::string& utf8)
{
    if (utf8.empty())
        return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), nullptr, 0);
    std::wstring out(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), out.data(), n);
    return out;
}

std::string narrow(const wchar_t* wide)
{
    if (!wide)
        return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1)
        return {};
    std::string out(n - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide, -1, out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring module_directory()
{
    wchar_t path[MAX_PATH] = {};
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&module_directory), &self) ||
        !self || !GetModuleFileNameW(self, path, MAX_PATH))
        return {};
    std::wstring dir(path);
    const size_t slash = dir.find_last_of(L'\\');
    return slash == std::wstring::npos ? std::wstring{} : dir.substr(0, slash + 1);
}

HMODULE module_handle()
{
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&module_handle), &self))
        return nullptr;
    return self;
}

struct EmbeddedMonacoEntry
{
    int id;
    const wchar_t* relative;
};

const EmbeddedMonacoEntry kEmbeddedMonaco[] = {
    {101, L"editor.html"},
    {102, L"vs\\loader.min.js"},
    {103, L"vs\\editor\\editor.main.js"},
    {104, L"vs\\editor\\editor.main.css"},
    {105, L"vs\\editor\\editor.main.nls.js"},
    {106, L"vs\\basic-languages\\lua\\lua.js"},
    {107, L"vs\\base\\browser\\ui\\codicons\\codicon\\codicon.ttf"},
};

const char* const kEmbeddedMonacoStamp = "monaco-0.39.0-orion-1";

bool ensure_directory(const std::wstring& path)
{
    if (path.empty())
        return false;
    if (CreateDirectoryW(path.c_str(), nullptr))
        return true;
    const DWORD err = GetLastError();
    if (err == ERROR_ALREADY_EXISTS)
    {
        const DWORD attrs = GetFileAttributesW(path.c_str());
        return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
    }
    const size_t slash = path.find_last_of(L"\\/");
    if (slash == std::wstring::npos)
        return false;
    if (!ensure_directory(path.substr(0, slash)))
        return false;
    if (CreateDirectoryW(path.c_str(), nullptr))
        return true;
    return GetLastError() == ERROR_ALREADY_EXISTS;
}

bool file_has_size(const std::wstring& path, DWORD size)
{
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data))
        return false;
    if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
        return false;
    return data.nFileSizeHigh == 0 && data.nFileSizeLow == size;
}

bool write_binary_file(const std::wstring& path, const void* data, DWORD size)
{
    const std::wstring tmp = path + L".tmp";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    const BYTE* p = static_cast<const BYTE*>(data);
    DWORD remaining = size;
    bool ok = true;
    while (remaining > 0)
    {
        DWORD written = 0;
        const DWORD chunk = remaining > (1u << 20) ? (1u << 20) : remaining;
        if (!WriteFile(h, p, chunk, &written, nullptr) || written != chunk)
        {
            ok = false;
            break;
        }
        p += chunk;
        remaining -= chunk;
    }
    CloseHandle(h);
    if (!ok)
    {
        DeleteFileW(tmp.c_str());
        return false;
    }
    if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}

std::wstring executable_directory()
{
    wchar_t path[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH)
        return {};
    std::wstring dir(path);
    const size_t slash = dir.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring{} : dir.substr(0, slash + 1);
}

std::wstring orion_folder_monaco()
{
    wchar_t local[MAX_PATH] = {};
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
    if (n == 0 || n >= MAX_PATH)
        return {};
    return std::wstring(local) + L"\\Roblox\\Versions\\Orion\\monaco";
}

std::wstring find_dll_path_for_resources(HMODULE mod)
{
    wchar_t path[MAX_PATH] = {};
    if (mod && GetModuleFileNameW(mod, path, MAX_PATH) > 0)
    {
        const DWORD attrs = GetFileAttributesW(path);
        if (attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY))
            return path;
    }
    std::vector<std::wstring> candidates;
    const std::wstring exeDir = executable_directory();
    if (!exeDir.empty())
        candidates.push_back(exeDir + L"Module.dll");
    const std::wstring modDir = module_directory();
    if (!modDir.empty() && modDir != exeDir)
        candidates.push_back(modDir + L"Module.dll");
    for (const auto& candidate : candidates)
    {
        const DWORD attrs = GetFileAttributesW(candidate.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY))
            return candidate;
    }
    return {};
}

bool extract_embedded_monaco(std::wstring& folder)
{
    HMODULE mod = module_handle();

    // FindResourceW does not see resources of a module that was mapped without
    // a loader entry. LoadLibraryExW(AS_DATAFILE) also returns the existing
    // module when the same base name is already mapped, so copy the DLL to a
    // unique temp name and map that copy as a data file instead.
    HMODULE resMod = mod;
    HMODULE dataMod = nullptr;
    std::wstring tempCopy;
    if (resMod && !FindResourceW(resMod, MAKEINTRESOURCEW(kEmbeddedMonaco[0].id), RT_RCDATA))
    {
        const std::wstring dllPath = find_dll_path_for_resources(mod);
        if (!dllPath.empty())
        {
            wchar_t tempDir[MAX_PATH] = {};
            const DWORD tn = GetTempPathW(MAX_PATH, tempDir);
            if (tn > 0 && tn < MAX_PATH)
            {
                tempCopy =
                    std::wstring(tempDir) + L"orion_monaco_res_" + std::to_wstring(GetCurrentProcessId()) + L".dll";
                if (CopyFileW(dllPath.c_str(), tempCopy.c_str(), FALSE))
                {
                    dataMod = LoadLibraryExW(tempCopy.c_str(), nullptr, LOAD_LIBRARY_AS_DATAFILE);
                    if (dataMod)
                        resMod = dataMod;
                }
            }
        }
    }
    if (!resMod)
        return false;

    const bool ok = [&]() -> bool
    {
        HRSRC probe = FindResourceW(resMod, MAKEINTRESOURCEW(kEmbeddedMonaco[0].id), RT_RCDATA);
        if (!probe)
        {
            LOGF("Monaco", "embedded resources not found (mod=%p resMod=%p err=%lu)", static_cast<void*>(mod),
                 static_cast<void*>(resMod), static_cast<unsigned long>(GetLastError()));
            return false;
        }

        // Extract under Orion's folder first (Versions\Orion\monaco), then the
        // Roblox version folder, then LOCALAPPDATA as a last resort.
        std::vector<std::wstring> destinations;
        const std::wstring orionMonaco = orion_folder_monaco();
        if (!orionMonaco.empty())
            destinations.push_back(orionMonaco);
        const std::wstring exeDir = executable_directory();
        if (!exeDir.empty())
            destinations.push_back(exeDir + L"monaco");
        {
            wchar_t local[MAX_PATH] = {};
            const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
            if (n > 0 && n < MAX_PATH)
                destinations.push_back(std::wstring(local) + L"\\Orion\\monaco");
        }
        for (const auto& candidate : destinations)
        {
            if (ensure_directory(candidate))
            {
                folder = candidate;
                break;
            }
        }
        if (folder.empty())
            return false;

        const std::wstring stampPath = folder + L"\\bundle.version";
        std::string stamp;
        {
            HANDLE h = CreateFileW(stampPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                   OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h != INVALID_HANDLE_VALUE)
            {
                char buf[128]{};
                DWORD got = 0;
                if (ReadFile(h, buf, sizeof(buf) - 1, &got, nullptr))
                    stamp.assign(buf, got);
                CloseHandle(h);
            }
        }
        const bool stampOk = stamp == kEmbeddedMonacoStamp;

        for (const auto& entry : kEmbeddedMonaco)
        {
            const std::wstring path = folder + L"\\" + entry.relative;
            const size_t slash = path.find_last_of(L"\\/");
            if (slash != std::wstring::npos && !ensure_directory(path.substr(0, slash)))
                return false;

            HRSRC res = FindResourceW(resMod, MAKEINTRESOURCEW(entry.id), RT_RCDATA);
            if (!res)
            {
                LOGF("Monaco", "embedded resource %d missing (err=%lu)", entry.id,
                     static_cast<unsigned long>(GetLastError()));
                return false;
            }
            const DWORD size = SizeofResource(resMod, res);
            HGLOBAL loaded = LoadResource(resMod, res);
            const void* data = loaded ? LockResource(loaded) : nullptr;
            if (!data)
            {
                LOGF("Monaco", "embedded resource %d could not be loaded", entry.id);
                return false;
            }
            if (stampOk && file_has_size(path, size))
                continue;
            if (!write_binary_file(path, data, size))
            {
                LOGF("Monaco", "failed to write %ls (err=%lu)", path.c_str(),
                     static_cast<unsigned long>(GetLastError()));
                return false;
            }
        }

        if (!stampOk)
        {
            const DWORD stampLen = static_cast<DWORD>(strlen(kEmbeddedMonacoStamp));
            write_binary_file(stampPath, kEmbeddedMonacoStamp, stampLen);
        }
        return GetFileAttributesW((folder + L"\\editor.html").c_str()) != INVALID_FILE_ATTRIBUTES;
    }();
    if (dataMod)
        FreeLibrary(dataMod);
    if (!tempCopy.empty())
        DeleteFileW(tempCopy.c_str());
    return ok;
}

bool map_local_monaco(ICoreWebView2* webview, std::wstring& folder)
{
    if (!webview)
        return false;
    folder.clear();

    // Keep supporting a manually placed monaco folder next to the DLL/exe or
    // under Orion's folder.
    std::vector<std::wstring> candidates;
    const std::wstring orionMonaco = orion_folder_monaco();
    if (!orionMonaco.empty())
        candidates.push_back(orionMonaco);
    const std::wstring modDir = module_directory();
    const std::wstring exeDir = executable_directory();
    if (!modDir.empty())
        candidates.push_back(modDir + L"monaco");
    if (!exeDir.empty())
        candidates.push_back(exeDir + L"monaco");
    for (const auto& candidate : candidates)
    {
        if (GetFileAttributesW((candidate + L"\\editor.html").c_str()) != INVALID_FILE_ATTRIBUTES)
        {
            folder = candidate;
            break;
        }
    }
    if (folder.empty())
    {
        if (!extract_embedded_monaco(folder))
        {
            folder.clear();
            return false;
        }
        LOGF("Monaco", "using embedded Monaco bundle at %ls", folder.c_str());
    }
    ICoreWebView2_3* webview3 = nullptr;
    if (FAILED(webview->QueryInterface(IID_PPV_ARGS(&webview3))) || !webview3)
        return false;
    const HRESULT hr = webview3->SetVirtualHostNameToFolderMapping(L"orion.local", folder.c_str(),
                                                                   COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW);
    LOGF("Monaco", "virtual host mapping hr=0x%08X folder=%ls", static_cast<unsigned>(hr), folder.c_str());
    webview3->Release();
    return SUCCEEDED(hr);
}

void fail(const char* why)
{
    State& s = S();
    s.failed.store(true);
    s.started.store(false);
    LOGF("Monaco", "host failed: %s", why);
    if (s.host)
        PostMessageW(s.host, WM_CLOSE, 0, 0);
}

void find_widget()
{
    State& s = S();
    HWND best = nullptr;
    // Chrome hosts its input window as a child of the outer widget window; posting
    // to the outer Chrome_WidgetWin_0 is ignored. Prefer the inner Win_1.
    EnumChildWindows(
        s.host,
        [](HWND child, LPARAM param) -> BOOL
        {
            wchar_t cls[64] = {};
            GetClassNameW(child, cls, 63);
            if (wcscmp(cls, L"Chrome_WidgetWin_1") == 0)
            {
                *reinterpret_cast<HWND*>(param) = child;
                return FALSE;
            }
            if (!*reinterpret_cast<HWND*>(param) && wcsstr(cls, L"Chrome_WidgetWin"))
                *reinterpret_cast<HWND*>(param) = child;
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&best));
    s.widget = best;
}

void on_web_message(ICoreWebView2WebMessageReceivedEventArgs* args)
{
    State& s = S();
    LPWSTR raw = nullptr;
    if (FAILED(args->get_WebMessageAsJson(&raw)) || !raw)
        return;
    const std::string json = narrow(raw);
    CoTaskMemFree(raw);
    try
    {
        const auto msg = nlohmann::json::parse(json);
        const std::string type = msg.value("type", "");
        if (type == "ready")
        {
            s.ready.store(true);
            LOGF("Monaco", "editor ready");
            if (s.webview)
            {
                const std::string js =
                    "window.orionToggleVk=" + std::to_string(module::core::graphics::c_graphics::get_toggle_key()) +
                    ";";
                const std::wstring wjs = widen(js);
                s.webview->ExecuteScript(wjs.c_str(), new ScriptHandler([](HRESULT, LPCWSTR) {}));
            }
        }
        else if (type == "toggle")
        {
            module::core::graphics::c_graphics::toggle_ui_from_webview();
        }
        else if (type == "text")
        {
            std::lock_guard<std::mutex> lock(s.mutex);
            s.text = msg.value("value", "");
            s.text_dirty = true;
        }
        else if (type == "cursor")
        {
            std::lock_guard<std::mutex> lock(s.mutex);
            const int line = msg.value("line", 1);
            const int col = msg.value("col", 1);
            if (line != s.cursor_line || col != s.cursor_col)
            {
                s.cursor_line = line;
                s.cursor_col = col;
            }
        }
    }
    catch (...)
    {
    }
}

void apply_rect()
{
    State& s = S();
    RECT r;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        r = s.rect;
    }
    int w = r.right - r.left;
    int h = r.bottom - r.top;
    bool want_visible = s.active.load() && w >= 16 && h >= 16;

    // The host is a real layered window sitting over the game's client area
    // at the editor rectangle: DWM composites the WebView directly, so there
    // is no per-frame capture/upload and the editor repaints at native rate.
    // Track the game window every tick so dragging/resizing moves it along.
    RECT target{0, 0, 0, 0};
    if (want_visible)
    {
        POINT origin{r.left, r.top};
        if (HWND game = s.game_hwnd.load())
        {
            if (!s.owned)
            {
                // Owned by the game window so the editor always stays above
                // it instead of falling behind the game's z-order.
                SetWindowLongPtrW(s.host, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(game));
                s.owned = true;
            }
            ClientToScreen(game, &origin);
            target = RECT{origin.x, origin.y, origin.x + w, origin.y + h};
            // The panel can be dragged past the game window's edge; an owned
            // popup is not clipped to its owner, so intersect with the client
            // area (screen coords) instead of following the panel outside.
            RECT crect{};
            GetClientRect(game, &crect);
            POINT c0{crect.left, crect.top};
            POINT c1{crect.right, crect.bottom};
            ClientToScreen(game, &c0);
            ClientToScreen(game, &c1);
            const RECT cbox{c0.x, c0.y, c1.x, c1.y};
            RECT clipped{};
            if (!IntersectRect(&clipped, &target, &cbox))
                want_visible = false;
            else
                target = clipped;
            if (want_visible)
            {
                w = target.right - target.left;
                h = target.bottom - target.top;
                if (w < 16 || h < 16)
                    want_visible = false;
            }
        }
        else
        {
            target = RECT{origin.x, origin.y, origin.x + w, origin.y + h};
        }
    }
    // Verify against the window's actual rect instead of trusting cached
    // state: during an OS window drag or a fullscreen transition a
    // SetWindowPos can be deferred by the window manager, and an optimistic
    // cache would then never retry and leave the editor stranded.
    const bool animating = GetTickCount64() - s.last_game_move_ms.load() < 120;
    if (want_visible)
    {
        RECT actual{};
        GetWindowRect(s.host, &actual);
        if (!IsWindowVisible(s.host) || actual.left != target.left || actual.top != target.top ||
            actual.right != target.right || actual.bottom != target.bottom)
        {
            SetWindowPos(s.host, nullptr, target.left, target.top, w, h,
                         SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
            RECT after{};
            GetWindowRect(s.host, &after);
            static ULONGLONG last_mismatch_log = 0;
            if (!animating &&
                (after.left != target.left || after.top != target.top || after.right != target.right ||
                 after.bottom != target.bottom) &&
                GetTickCount64() - last_mismatch_log > 1000)
            {
                last_mismatch_log = GetTickCount64();
                LOGF("Monaco", "rect mismatch target=%d,%d %dx%d actual=%d,%d %dx%d game=%p", target.left, target.top,
                     w, h, after.left, after.top, after.right - after.left, after.bottom - after.top,
                     reinterpret_cast<void*>(s.game_hwnd.load()));
            }
        }
        s.applied_screen = target;
    }
    else if (IsWindowVisible(s.host))
    {
        ShowWindow(s.host, SW_HIDE);
        s.applied_screen = RECT{0, 0, 0, 0};
    }
    // Controller calls are synchronous COM into the browser process; making
    // them while the game window is mid-drag/maximize-animation can stall
    // this thread against the browser's own window-pos handling. Debounce
    // until the window settles, and only cache state on success so a failed
    // call is retried next tick instead of being forgotten.
    if (s.controller && !animating)
    {
        const RECT want{0, 0, w, h};
        if ((s.applied.right - s.applied.left != w || s.applied.bottom - s.applied.top != h) &&
            SUCCEEDED(s.controller->put_Bounds(want)))
            s.applied = want;
        if (s.applied_visible != want_visible && SUCCEEDED(s.controller->put_IsVisible(want_visible ? TRUE : FALSE)))
            s.applied_visible = want_visible;
    }
}

void push_text_locked(const std::string& text)
{
    State& s = S();
    if (!s.webview || !s.ready.load())
        return;
    const std::string js = "window.orionSetCode(" + nlohmann::json(text).dump() + ");";
    const std::wstring wjs = widen(js);
    s.webview->ExecuteScript(wjs.c_str(), new ScriptHandler([](HRESULT, LPCWSTR) {}));
}

void forward_input(const InputEvent& ev)
{
    State& s = S();
    if (!s.widget)
        find_widget();
    if (!s.widget)
        return;
    switch (ev.msg)
    {
    case WM_MOUSEMOVE:
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_RBUTTONDOWN:
    case WM_RBUTTONUP:
    case WM_MBUTTONDOWN:
    case WM_MBUTTONUP:
        PostMessageW(s.widget, ev.msg, ev.wparam, MAKELPARAM(ev.x, ev.y));
        break;
    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL:
    {
        POINT origin{0, 0};
        ClientToScreen(s.widget, &origin);
        PostMessageW(s.widget, ev.msg, ev.wparam, MAKELPARAM(origin.x + ev.x, origin.y + ev.y));
        break;
    }
    case WM_KEYDOWN:
    case WM_KEYUP:
    case WM_SYSKEYDOWN:
    case WM_SYSKEYUP:
        PostMessageW(s.widget, ev.msg, ev.wparam, ev.lparam);
        break;
    default:
        break;
    }
}

LRESULT CALLBACK host_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
{
    State& s = S();
    switch (msg)
    {
    case WM_TIMER:
        if (wparam == kCaptureTimer)
        {
            // The panel stops calling SetEditorRect(true) when hidden; release
            // the WebView's work after a short grace period instead of polling
            // a surface nobody can see.
            if (s.active.load() && GetTickCount64() - s.last_rect_tick_ms.load() > 150)
            {
                s.active.store(false);
                s.focused.store(false);
                s.hover_pending.store(false);
                s.hover_inside.store(false);
            }
            if (s.widget)
            {
                if (s.hover_pending.exchange(false))
                    PostMessageW(s.widget, WM_MOUSEMOVE, 0, MAKELPARAM(s.hover_x.load(), s.hover_y.load()));
                if (s.hover_leave.exchange(false))
                    PostMessageW(s.widget, WM_MOUSELEAVE, 0, 0);
            }
            if (s.webview && s.active.load() && GetTickCount64() - s.last_poll_ms > 350)
            {
                s.last_poll_ms = GetTickCount64();
                poll_editor_state(s.webview);
            }
            apply_rect();
            // Keep the push queued until the editor is ready; dropping it
            // here would lose the text for good because PushText dedupes
            // against last_pushed.
            if (s.ready.load())
            {
                std::string push;
                bool has_push = false;
                {
                    std::lock_guard<std::mutex> lock(s.mutex);
                    has_push = s.pushed_pending;
                    if (has_push)
                    {
                        push.swap(s.pushed);
                        s.pushed_pending = false;
                    }
                }
                if (has_push)
                    push_text_locked(push);
            }
        }
        return 0;
    case WM_APP_RECT:
        // Posted by SetEditorRect on every rect change so a fast panel drag
        // repositions the host immediately instead of trailing up to a tick.
        apply_rect();
        return 0;
    case WM_APP_INPUT:
    {
        auto* ev = reinterpret_cast<InputEvent*>(wparam);
        if (ev)
        {
            if (s.controller && !s.widget)
                find_widget();
            // No MoveFocus here: it makes the host window the foreground
            // window, which steals keys from the game wndproc hook and
            // dismisses Monaco's suggest widget mid-click. The forwarded
            // messages reach the Chromium widget regardless of focus.
            forward_input(*ev);
            delete ev;
        }
        return 0;
    }
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wparam, lparam);
    }
}

void host_thread()
{
    State& s = S();
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = host_proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = kHostClass;
    RegisterClassExW(&wc);

    // Layered alpha-255 click-through popup: DWM composites the WebView
    // directly over the game at the editor rectangle. WS_EX_TRANSPARENT keeps
    // the game receiving mouse input, which the wndproc hook forwards here.
    // Parked offscreen until the panel reports a rectangle (apply_rect).
    s.host =
        CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TRANSPARENT, kHostClass, L"",
                        WS_POPUP, kHostOffscreenX, kHostOffscreenY, 800, 600, nullptr, nullptr, wc.hInstance, nullptr);
    if (!s.host)
    {
        fail("CreateWindowExW");
        CoUninitialize();
        return;
    }
    SetLayeredWindowAttributes(s.host, 0, 255, LWA_ALPHA);

    HMODULE loader = LoadLibraryW(L"WebView2Loader.dll");
    if (!loader)
    {
        wchar_t path[MAX_PATH] = {};
        HMODULE self = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&host_thread), &self);
        if (self && GetModuleFileNameW(self, path, MAX_PATH))
        {
            std::wstring dir(path);
            const size_t slash = dir.find_last_of(L'\\');
            if (slash != std::wstring::npos)
                loader = LoadLibraryW((dir.substr(0, slash + 1) + L"WebView2Loader.dll").c_str());
        }
    }
    if (!loader)
    {
        fail("WebView2Loader.dll not found");
        CoUninitialize();
        return;
    }

    using CreateEnvFn = HRESULT(STDMETHODCALLTYPE*)(PCWSTR, PCWSTR, ICoreWebView2EnvironmentOptions*,
                                                    ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler*);
    auto create_env = reinterpret_cast<CreateEnvFn>(GetProcAddress(loader, "CreateCoreWebView2EnvironmentWithOptions"));
    if (!create_env)
    {
        fail("CreateCoreWebView2EnvironmentWithOptions missing");
        CoUninitialize();
        return;
    }

    wchar_t data_dir[MAX_PATH] = {};
    if (!GetEnvironmentVariableW(L"LOCALAPPDATA", data_dir, MAX_PATH))
        wcscpy_s(data_dir, L".");
    const std::wstring user_data = std::wstring(data_dir) + L"\\Orion\\webview2";

    // Minimal browser: no GPU process, no extensions/tracking/background
    // network work. Monaco is local HTML and only needs DOM + canvas.
    Microsoft::WRL::ComPtr<CoreWebView2EnvironmentOptions> options =
        Microsoft::WRL::Make<CoreWebView2EnvironmentOptions>();
    wchar_t exe_path[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
    const bool in_roblox = std::wstring(exe_path).find(L"RobloxPlayerBeta.exe") != std::wstring::npos;
    // The injected client cannot start WebView2's out-of-process browser
    // (0x80080005), so Roblox uses the single-process runtime. Standalone
    // tests keep the normal model for a realistic check.
    const wchar_t* args = in_roblox
                              ? L"--single-process --disable-gpu --no-proxy-server --disable-background-networking "
                                L"--disable-extensions --disable-default-apps --no-first-run"
                              : L"--no-sandbox --no-proxy-server --disable-background-networking --disable-extensions "
                                L"--disable-default-apps --no-first-run";
    options->put_AdditionalBrowserArguments(args);
    options->put_EnableTrackingPrevention(FALSE);
    options->put_AreBrowserExtensionsEnabled(FALSE);
    options->put_ExclusiveUserDataFolderAccess(TRUE);

    const HRESULT hr = create_env(
        nullptr, user_data.c_str(), options.Get(),
        new EnvCreatedHandler(
            [](HRESULT code, ICoreWebView2Environment* env)
            {
                State& st = S();
                LOGF("Monaco", "environment callback hr=0x%08X env=%d", static_cast<unsigned>(code), env != nullptr);
                if (FAILED(code) || !env)
                {
                    fail("environment creation failed");
                    return;
                }
                env->CreateCoreWebView2Controller(
                    st.host, new ControllerCreatedHandler(
                                 [](HRESULT ccode, ICoreWebView2Controller* controller)
                                 {
                                     State& st2 = S();
                                     LOGF("Monaco", "controller callback hr=0x%08X controller=%d",
                                          static_cast<unsigned>(ccode), controller != nullptr);
                                     if (FAILED(ccode) || !controller)
                                     {
                                         fail("controller creation failed");
                                         return;
                                     }
                                     // The handler receives a borrowed pointer; WebView2 drops its
                                     // own reference when Invoke returns. Without AddRef the
                                     // controller dies immediately and navigation never starts.
                                     controller->AddRef();
                                     st2.controller = controller;
                                     RECT initial{0, 0, 800, 600};
                                     controller->put_Bounds(initial);
                                     controller->put_IsVisible(TRUE);
                                     ICoreWebView2* webview = nullptr;
                                     if (FAILED(controller->get_CoreWebView2(&webview)) || !webview)
                                     {
                                         fail("CoreWebView2 missing");
                                         return;
                                     }
                                     st2.webview = webview;
                                     EventRegistrationToken token{};
                                     webview->add_WebMessageReceived(new MessageHandler(on_web_message), &token);
                                     webview->add_NavigationCompleted(
                                         new NavigationHandler(
                                             [](HRESULT hr, BOOL success)
                                             {
                                                 LOGF("Monaco", "navigation completed hr=0x%08X success=%d",
                                                      static_cast<unsigned>(hr), success);
                                             }),
                                         &token);
                                     std::wstring monaco_dir;
                                     if (map_local_monaco(webview, monaco_dir))
                                     {
                                         LOGF("Monaco", "loading local Monaco bundle from %ls", monaco_dir.c_str());
                                         const HRESULT nav = webview->Navigate(L"https://orion.local/editor.html");
                                         LOGF("Monaco", "Navigate hr=0x%08X", static_cast<unsigned>(nav));
                                     }
                                     else
                                     {
                                         LOGF("Monaco", "local bundle missing; using embedded fallback");
                                         const HRESULT nav = webview->NavigateToString(kHtml);
                                         LOGF("Monaco", "NavigateToString hr=0x%08X", static_cast<unsigned>(nav));
                                     }
                                     find_widget();
                                     SetTimer(st2.host, kCaptureTimer, kCaptureIntervalMs, nullptr);
                                 }));
            }));
    if (FAILED(hr))
        fail("CreateCoreWebView2EnvironmentWithOptions failed");

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0)
    {
        // No TranslateMessage: input arrives already translated, as
        // WM_KEYDOWN/WM_KEYUP only. Translating here would synthesize
        // WM_CHAR and double every character.
        DispatchMessageW(&msg);
    }

    if (s.webview)
        s.webview->Release();
    if (s.controller)
        s.controller->Release();
    s.webview = nullptr;
    s.controller = nullptr;
    s.host = nullptr;
    s.widget = nullptr;
    CoUninitialize();
}
} // namespace

void EnsureStarted()
{
    State& s = S();
    if (s.started.exchange(true))
        return;
    const ULONGLONG now = GetTickCount64();
    // WebView2 startup can fail transiently (0x80080005); retry slowly instead
    // of spawning a host thread every frame.
    if (now - s.last_attempt_ms.load() < 2000)
    {
        s.started.store(false);
        return;
    }
    s.last_attempt_ms.store(now);
    std::thread(host_thread).detach();
}

bool Ready()
{
    return S().ready.load();
}

void SetEditorRect(bool active, int x, int y, int w, int h)
{
    State& s = S();
    if (!s.host)
        return;
    const RECT next{x, y, x + w, y + h};
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        changed = s.rect.left != next.left || s.rect.top != next.top || s.rect.right != next.right ||
                  s.rect.bottom != next.bottom;
        s.rect = next;
    }
    const bool active_changed = s.active.exchange(active) != active;
    if (changed || active_changed)
        PostMessageW(s.host, WM_APP_RECT, 0, 0);
    if (active)
        s.last_rect_tick_ms = GetTickCount64();
}

void NotifyGameWindowChanged(HWND game)
{
    State& s = S();
    s.game_hwnd.store(game);
    s.last_game_move_ms.store(GetTickCount64());
    if (s.host)
        PostMessageW(s.host, WM_APP_RECT, 0, 0);
}

bool ContainsScreenPoint(POINT screen)
{
    State& s = S();
    HWND game = s.game_hwnd.load();
    if (!s.host || !s.active.load() || !game)
        return false;
    RECT r;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        r = s.rect;
    }
    const int w = r.right - r.left;
    const int h = r.bottom - r.top;
    if (w < 16 || h < 16)
        return false;
    POINT origin{r.left, r.top};
    ClientToScreen(game, &origin);
    return screen.x >= origin.x && screen.y >= origin.y && screen.x < origin.x + w && screen.y < origin.y + h;
}

void OnWindowMessage(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
{
    State& s = S();
    s.game_hwnd.store(hwnd);
    if (!s.host || !s.active.load())
        return;
    const bool is_mouse = msg == WM_MOUSEMOVE || msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP ||
                          msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP || msg == WM_MBUTTONDOWN ||
                          msg == WM_MBUTTONUP || msg == WM_MOUSEWHEEL || msg == WM_MOUSEHWHEEL;
    const bool is_key = msg == WM_KEYDOWN || msg == WM_KEYUP || msg == WM_SYSKEYDOWN || msg == WM_SYSKEYUP;
    if (!is_mouse && !is_key)
        return;
    int x = 0;
    int y = 0;
    RECT r;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        r = s.rect;
    }
    bool inside = false;
    if (is_mouse)
    {
        POINTS pt = MAKEPOINTS(lparam);
        if (msg == WM_MOUSEWHEEL || msg == WM_MOUSEHWHEEL)
        {
            POINT screen{pt.x, pt.y};
            ScreenToClient(hwnd, &screen);
            pt.x = static_cast<SHORT>(screen.x);
            pt.y = static_cast<SHORT>(screen.y);
        }
        x = pt.x - r.left;
        y = pt.y - r.top;
        inside = x >= 0 && y >= 0 && x < r.right - r.left && y < r.bottom - r.top;
    }
    if (msg == WM_MOUSEMOVE && (wparam & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON)) == 0)
    {
        // Plain hover: coalesce to one WM_MOUSEMOVE per host tick so Monaco
        // gets hover highlights and scrollbar feedback without queue flooding.
        if (inside && s.focused.load())
        {
            s.hover_x.store(x);
            s.hover_y.store(y);
            s.hover_pending.store(true);
            s.hover_inside.store(true);
        }
        else if (s.hover_inside.exchange(false))
        {
            s.hover_pending.store(false);
            s.hover_leave.store(true);
        }
        return;
    }
    if (msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN || msg == WM_MBUTTONDOWN)
    {
        // Clicking inside the editor hands keyboard focus to Monaco; clicking
        // anywhere else in the overlay gives it back to ImGui.
        s.focused.store(inside);
        if (!inside)
        {
            s.hover_pending.store(false);
            if (s.hover_inside.exchange(false))
                s.hover_leave.store(true);
            return;
        }
    }
    else if (is_mouse)
    {
        if (!s.focused.load())
            return;
        if (msg == WM_MOUSEMOVE && (x < -32 || y < -32 || x > r.right - r.left + 32 || y > r.bottom - r.top + 32))
            return;
    }
    else if (!s.focused.load())
    {
        return;
    }
    auto* ev = new InputEvent{msg, wparam, lparam, x, y};
    if (!PostMessageW(s.host, WM_APP_INPUT, reinterpret_cast<WPARAM>(ev), 0))
        delete ev;
}

bool PollText(std::string& out)
{
    State& s = S();
    std::lock_guard<std::mutex> lock(s.mutex);
    if (!s.text_dirty)
        return false;
    s.text_dirty = false;
    out = s.text;
    return true;
}

void PushText(const std::string& text)
{
    State& s = S();
    if (!s.host)
        return;
    std::lock_guard<std::mutex> lock(s.mutex);
    if (s.last_pushed == text)
        return;
    // Echo of Monaco-origin text (it reached the buffer via PollText):
    // pushing it back would setValue() in the page, resetting the caret
    // and reverting keystrokes typed after that snapshot.
    if (text == s.text)
    {
        s.last_pushed = text;
        return;
    }
    s.last_pushed = text;
    // A pending flag, not a "\n" sentinel for empty text: pushing "" must
    // clear the editor, not add a line to it.
    s.pushed = text;
    s.pushed_pending = true;
}

void GetCursor(int& line, int& col)
{
    State& s = S();
    std::lock_guard<std::mutex> lock(s.mutex);
    line = s.cursor_line;
    col = s.cursor_col;
}

void Shutdown()
{
    State& s = S();
    if (s.host)
        PostMessageW(s.host, WM_CLOSE, 0, 0);
}
} // namespace module::core::graphics::ui::monaco
