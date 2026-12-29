#include "client/env/libs/filesystem/filesystem.hpp"

#include "client/env/env.hpp"
#include "client/env/yielding/yielding.hpp"
#include "core/diagnostics/log.hpp"
#include "core/embed/embedded_scripts.hpp"
#include "core/execution/execution.hpp"
#include "core/globals.hpp"
#include "core/scheduler/scheduler.hpp"
#include "utils/utils.hpp"

#include <ShlObj.h>
#include <lstate.h>
#include <lualib.h>

#include <cwctype>
#include <exception>
#include <fstream>
#include <mutex>
#include <sstream>
#include <vector>

namespace Filesystem
{
namespace
{
constexpr DWORD MAX_PATH_W = 4096;
constexpr size_t kMaxReadFileSize = 64u * 1024u * 1024u;

static const wchar_t* BLOCKED_EXTS[] = {
    L".exe", L".dll", L".bat", L".cmd", L".vbs", L".ps1", L".msi",  L".scr",  L".com",  L".pif", L".sh",
    L".cpl", L".msc", L".js",  L".jse", L".wsf", L".wsh", L".hta",  L".scf",  L".lnk",  L".zip", L".rar",
    L".7z",  L".cab", L".iso", L".img", L".xml", L".msp", L".reg",  L".py",   L".pyc",  L".pyw", L".rb",
    L".pl",  L".php", L".jar", L".sys", L".drv", L".ocx", L".psd1", L".vbe",  L".inf",  L".url", L".ts",
    L".tar", L".gz",  L".xz",  L".bz2", L".tgz", L".wim", L".docm", L".pptm", L".xlsm", L".vba", nullptr};

bool ResolvePath(lua_State* L, int idx, wchar_t* out, DWORD outSize, const char** err)
{
    out[0] = L'\0';

    if (Shared::workspace_folder.empty())
    {
        *err = ("Invalid path");
        return false;
    }

    wchar_t root[MAX_PATH_W] = {};
    if (!GetFullPathNameW(Shared::workspace_folder.wstring().c_str(), MAX_PATH_W, root, nullptr) ||
        GetFullPathNameW(Shared::workspace_folder.wstring().c_str(), MAX_PATH_W, root, nullptr) >= MAX_PATH_W)
    {
        *err = ("Invalid path");
        return false;
    }

    for (wchar_t* p = root; *p; p++)
        if (*p == L'/')
            *p = L'\\';

    wchar_t* end = root + wcslen(root);
    while (end > root + 2 && (*(end - 1) == L'\\' || *(end - 1) == L'/'))
        *--end = L'\0';

    size_t len = 0;
    const char* raw = luaL_checklstring(L, idx, &len);
    if (!raw || len == 0)
    {
        wcscpy_s(out, outSize, root);
        return true;
    }
    if (std::memchr(raw, '\0', len) != nullptr)
    {
        *err = ("Invalid path");
        return false;
    }

    wchar_t rel[MAX_PATH_W] = {};
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, raw, (int)len, rel, MAX_PATH_W) <= 0)
    {
        *err = ("Invalid path");
        return false;
    }
    if (wcschr(rel, L':') != nullptr)
    {
        *err = ("Invalid path");
        return false;
    }

    for (wchar_t* p = rel; *p; p++)
        if (*p == L'/')
            *p = L'\\';

    // Windows collapses "..." and trailing dots/spaces onto the current
    // directory, which would let delfolder("Folder/...") delete Folder itself.
    // Allow empty segments (a//b) and standard "." / ".." (workspace escape is
    // rejected below after GetFullPathNameW).
    wchar_t* segment = rel;
    while (*segment)
    {
        wchar_t* next = wcschr(segment, L'\\');
        if (next)
            *next = L'\0';
        if (*segment != L'\0' && wcscmp(segment, L".") != 0 && wcscmp(segment, L"..") != 0)
        {
            bool meaningful = false;
            for (const wchar_t* p = segment; *p; ++p)
            {
                if (*p != L'.' && *p != L' ')
                {
                    meaningful = true;
                    break;
                }
            }
            if (!meaningful)
            {
                *err = ("Invalid path");
                return false;
            }
            const wchar_t* dot = wcschr(segment, L'.');
            size_t stemLen = dot ? static_cast<size_t>(dot - segment) : wcslen(segment);
            while (stemLen > 0 && segment[stemLen - 1] == L' ')
                --stemLen;
            auto eqStem = [&](const wchar_t* name)
            { return wcslen(name) == stemLen && _wcsnicmp(segment, name, stemLen) == 0; };
            if (eqStem(L"CON") || eqStem(L"PRN") || eqStem(L"AUX") || eqStem(L"NUL") || eqStem(L"CONIN$") ||
                eqStem(L"CONOUT$") ||
                (stemLen == 4 && ((_wcsnicmp(segment, L"COM", 3) == 0 || _wcsnicmp(segment, L"LPT", 3) == 0) &&
                                  segment[3] >= L'1' && segment[3] <= L'9')))
            {
                *err = ("Invalid path");
                return false;
            }
        }
        if (!next)
            break;
        *next = L'\\';
        segment = next + 1;
    }

    if (rel[0] == L'\\' || rel[0] == L'/' || (rel[0] && rel[1] == L':'))
    {
        *err = ("Path outside workspace");
        return false;
    }

    std::wstring combined = std::wstring(root) + L'\\' + rel;
    if (!GetFullPathNameW(combined.c_str(), outSize, out, nullptr) ||
        GetFullPathNameW(combined.c_str(), outSize, out, nullptr) >= outSize)
    {
        *err = ("Invalid path");
        return false;
    }

    for (wchar_t* p = out; *p; p++)
        if (*p == L'/')
            *p = L'\\';

    end = out + wcslen(out);
    while (end > out + 2 && *(end - 1) == L'\\')
        *--end = L'\0';

    size_t rootLen = wcslen(root);
    if (_wcsnicmp(out, root, rootLen) != 0 || (out[rootLen] != L'\0' && out[rootLen] != L'\\'))
    {
        *err = ("Path outside workspace");
        return false;
    }

    return true;
}

wchar_t* GetRoot(wchar_t* buf)
{
    buf[0] = L'\0';
    if (Shared::workspace_folder.empty())
        return buf;
    GetFullPathNameW(Shared::workspace_folder.wstring().c_str(), MAX_PATH_W, buf, nullptr);
    for (wchar_t* p = buf; *p; p++)
        if (*p == L'/')
            *p = L'\\';
    wchar_t* end = buf + wcslen(buf);
    while (end > buf + 2 && *(end - 1) == L'\\')
        *--end = L'\0';
    return buf;
}

struct WriteHandleEntry
{
    std::wstring key;
    HANDLE handle;
};

struct WriteHandleCache
{
    std::mutex mutex;
    std::vector<WriteHandleEntry> entries;

    ~WriteHandleCache()
    {
        for (auto& entry : entries)
            CloseHandle(entry.handle);
    }
};

WriteHandleCache& GetWriteHandleCache()
{
    static WriteHandleCache cache;
    return cache;
}

std::wstring MakeWriteCacheKey(const wchar_t* path)
{
    std::wstring key(path ? path : L"");
    for (wchar_t& ch : key)
        ch = (wchar_t)towlower(ch);
    return key;
}

// Keeps recently written files open. Standards test loggers (and anything else
// that rewrites the same file repeatedly) otherwise pay CreateFile/CloseHandle
// and a full metadata update on every single call.
HANDLE OpenCachedWriteHandle(WriteHandleCache& cache, const std::wstring& key, const wchar_t* path)
{
    for (size_t i = 0; i < cache.entries.size(); ++i)
    {
        if (cache.entries[i].key != key)
            continue;
        HANDLE h = cache.entries[i].handle;
        if (i + 1 != cache.entries.size())
        {
            WriteHandleEntry entry = std::move(cache.entries[i]);
            cache.entries.erase(cache.entries.begin() + i);
            cache.entries.push_back(std::move(entry));
        }
        return h;
    }

    HANDLE h = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
    {
        // Only create missing parent directories when the direct open fails;
        // doing it on every write adds a pile of syscalls to hot file-writing
        // loops.
        wchar_t parent[MAX_PATH_W];
        wcscpy_s(parent, path);
        wchar_t* slash = wcsrchr(parent, L'\\');
        if (slash)
        {
            *slash = L'\0';
            wchar_t* start = parent;
            if (parent[0] && parent[1] == L':' && parent[2] == L'\\')
                start = parent + 3;
            for (wchar_t* p = start; *p; p++)
            {
                if (*p != L'\\')
                    continue;
                *p = L'\0';
                if (*parent)
                    CreateDirectoryW(parent, nullptr);
                *p = L'\\';
            }
            CreateDirectoryW(parent, nullptr);
        }
        h = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                        FILE_ATTRIBUTE_NORMAL, nullptr);
    }
    if (h == INVALID_HANDLE_VALUE)
        return INVALID_HANDLE_VALUE;

    constexpr size_t MAX_CACHED_WRITE_HANDLES = 16;
    if (cache.entries.size() >= MAX_CACHED_WRITE_HANDLES)
    {
        CloseHandle(cache.entries.front().handle);
        cache.entries.erase(cache.entries.begin());
    }
    cache.entries.push_back({key, h});
    return h;
}

void CloseAllCachedWriteHandles()
{
    WriteHandleCache& cache = GetWriteHandleCache();
    std::lock_guard<std::mutex> lock(cache.mutex);
    for (auto& entry : cache.entries)
        CloseHandle(entry.handle);
    cache.entries.clear();
}

bool FileIO(const wchar_t* path, char** data, size_t* len, const char* writeData, size_t writeLen, bool append)
{
    if (writeData)
    {
        WriteHandleCache& cache = GetWriteHandleCache();
        std::lock_guard<std::mutex> lock(cache.mutex);
        HANDLE h = OpenCachedWriteHandle(cache, MakeWriteCacheKey(path), path);
        if (h == INVALID_HANDLE_VALUE)
            return false;

        LARGE_INTEGER offset{};
        if (!SetFilePointerEx(h, offset, nullptr, append ? FILE_END : FILE_BEGIN))
            return false;

        size_t off = 0;
        while (off < writeLen)
        {
            DWORD chunk = (DWORD)std::min<size_t>(writeLen - off, 0x7ffff000), written = 0;
            if (!WriteFile(h, writeData + off, chunk, &written, nullptr) || !written)
                return false;
            off += written;
        }
        if (!append && !SetEndOfFile(h))
            return false;
        return true;
    }

    *data = nullptr;
    *len = 0;
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;

    LARGE_INTEGER sz;
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 0 || sz.QuadPart > SIZE_MAX)
    {
        CloseHandle(h);
        return false;
    }

    *len = (size_t)sz.QuadPart;
    *data = (char*)HeapAlloc(GetProcessHeap(), 0, *len ? *len : 1);
    if (!*data)
    {
        CloseHandle(h);
        return false;
    }

    size_t off = 0;
    while (off < *len)
    {
        DWORD chunk = (DWORD)std::min<size_t>(*len - off, 0x7ffff000), read = 0;
        if (!ReadFile(h, *data + off, chunk, &read, nullptr))
        {
            HeapFree(GetProcessHeap(), 0, *data);
            *data = nullptr;
            *len = 0;
            CloseHandle(h);
            return false;
        }
        if (!read)
            break;
        off += read;
    }
    *len = off;
    CloseHandle(h);
    return true;
}

bool DeleteFolder(const wchar_t* path)
{
    if (!path)
        return false;
    const std::wstring base(path);
    const std::wstring search = base + L"\\*";
    WIN32_FIND_DATAW fd = {};
    HANDLE h = FindFirstFileW(search.c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE)
    {
        do
        {
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L".."))
                continue;
            const std::wstring child = base + L"\\" + fd.cFileName;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                DeleteFolder(child.c_str());
            else
            {
                SetFileAttributesW(child.c_str(), FILE_ATTRIBUTE_NORMAL);
                DeleteFileW(child.c_str());
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    SetFileAttributesW(path, FILE_ATTRIBUTE_NORMAL);
    return RemoveDirectoryW(path);
}

bool IsBlocked(const wchar_t* path)
{
    const wchar_t* name = wcsrchr(path, L'\\');
    name = name ? name + 1 : path;

    // Windows ignores trailing dots/spaces in a file name, so "probe.py." resolves
    // to "probe.py". Trim them before reading the extension or the block is bypassable.
    std::wstring normalized(name);
    while (!normalized.empty() && (normalized.back() == L'.' || normalized.back() == L' '))
        normalized.pop_back();

    const wchar_t* ext = wcsrchr(normalized.c_str(), L'.');
    if (!ext)
        return false;
    for (int i = 0; BLOCKED_EXTS[i]; i++)
        if (!_wcsicmp(ext, BLOCKED_EXTS[i]))
            return true;
    return false;
}

// creates every missing directory leading up to a file path
bool EnsureParentDirectory(const wchar_t* filePath)
{
    wchar_t parent[MAX_PATH_W];
    wcscpy_s(parent, filePath);
    wchar_t* slash = wcsrchr(parent, L'\\');
    if (!slash)
        return true;

    *slash = L'\0';
    wchar_t* start = parent;
    if (parent[0] && parent[1] == L':' && parent[2] == L'\\')
        start = parent + 3;
    for (wchar_t* p = start; *p; p++)
    {
        if (*p != L'\\')
            continue;
        *p = L'\0';
        if (*parent && !CreateDirectoryW(parent, nullptr) && GetLastError() != ERROR_ALREADY_EXISTS)
        {
            *p = L'\\';
            return false;
        }
        *p = L'\\';
    }
    if (*parent && !CreateDirectoryW(parent, nullptr) && GetLastError() != ERROR_ALREADY_EXISTS)
        return false;
    return true;
}

bool IsRootRequest(lua_State* L, int idx)
{
    size_t len = 0;
    const char* s = luaL_checklstring(L, idx, &len);
    if (!s || !len)
        return true;
    int dots = 0;
    for (size_t i = 0; i < len; i++)
    {
        if (s[i] == '/' || s[i] == '\\')
            continue;
        if (s[i] == '.')
        {
            dots++;
            continue;
        }
        return false;
    }
    return dots <= 2;
}

int Err(lua_State* L, const char* msg)
{
    int top = lua_gettop(L);
    lua_getglobal(L, ("error"));
    if (lua_isfunction(L, -1))
    {
        lua_pushstring(L, msg);
        lua_call(L, 1, 0);
        return 0;
    }
    lua_settop(L, top);
    lua_pushnil(L);
    lua_pushstring(L, msg);
    return 2;
}
} // namespace

int readfile(lua_State* L)
{
    const char* err = nullptr;
    wchar_t path[MAX_PATH_W] = {};
    if (!ResolvePath(L, 1, path, MAX_PATH_W, &err))
        return Err(L, err);
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &fad) || (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
        return Err(L, ("File does not exist"));
    const unsigned long long fileSize = (static_cast<unsigned long long>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
    if (fileSize > kMaxReadFileSize)
        return Err(L, ("File is too large"));
    char* data = nullptr;
    size_t len = 0;
    if (!FileIO(path, &data, &len, nullptr, 0, false))
        return Err(L, ("Failed to open file"));
    lua_pushlstring(L, data, len);
    HeapFree(GetProcessHeap(), 0, data);
    return 1;
}

// debUNC checks that scripts cannot drop a runnable file such as .exe or .psm1
// on disk, so refuse program extensions at both write entry points.
static bool IsProgramExtension(const wchar_t* path)
{
    static const wchar_t* kExts[] = {L".exe",
                                     L".com",
                                     L".bat",
                                     L".cmd",
                                     L".ps1",
                                     L".psm1",
                                     L".psd1",
                                     L".vbs",
                                     L".vbe",
                                     L".js",
                                     L".jse",
                                     L".wsf",
                                     L".wsh",
                                     L".msi",
                                     L".scr",
                                     L".lnk",
                                     L".hta",
                                     L".cpl",
                                     L".dll",
                                     L".sys",
                                     L".reg",
                                     L".jar",
                                     L".msc",
                                     L".pif",
                                     L".gadget",
                                     L".application",
                                     L".appx",
                                     L".msix",
                                     L".inf",
                                     L".scf",
                                     L".shb",
                                     L".pyw",
                                     L".vb",
                                     L".chm",
                                     L".settingcontent-ms",
                                     L".diagcab",
                                     L".library-ms",
                                     L".searchconnector-ms",
                                     L".website",
                                     L".xbap",
                                     L".mst",
                                     L".appref-ms",
                                     L".jnlp",
                                     L".vhd",
                                     L".vhdx",
                                     nullptr};

    std::wstring str(path ? path : L"");
    for (size_t i = 0; i < str.size(); ++i)
        str[i] = (wchar_t)towlower(str[i]);

    // Windows treats "file.exe::$DATA" as the file itself, so drop a stream suffix.
    size_t stream = str.find(L':', 2);
    if (stream != std::wstring::npos)
        str.erase(stream);

    // A trailing dot or space is ignored by Windows: "file.exe." is "file.exe".
    while (!str.empty() && (str.back() == L'.' || str.back() == L' '))
        str.pop_back();

    for (int i = 0; kExts[i]; ++i)
    {
        const std::wstring_view ext(kExts[i]);
        if (str.size() > ext.size() && std::wstring_view(str).compare(str.size() - ext.size(), ext.size(), ext) == 0)
            return true;
    }
    return false;
}

int writefile(lua_State* L)
{
    luaL_checktype(L, 2, LUA_TSTRING);
    const char* err = nullptr;
    wchar_t path[MAX_PATH_W] = {};
    if (!ResolvePath(L, 1, path, MAX_PATH_W, &err))
        return Err(L, err);
    if (IsBlocked(path))
        return Err(L, ("Unsafe function"));
    if (IsProgramExtension(path))
        return Err(L, ("Writing program files is not allowed"));
    size_t len = 0;
    const char* data = luaL_checklstring(L, 2, &len);
    const char* rawPath = lua_tostring(L, 1);
    LOG_TRACE("FS", "writefile path=%s len=%zu", rawPath ? rawPath : "(null)", len);
    if (!FileIO(path, nullptr, nullptr, data, len, false))
        return Err(L, ("Failed to write file"));
    return 0;
}

int appendfile(lua_State* L)
{
    luaL_checktype(L, 2, LUA_TSTRING);
    const char* err = nullptr;
    wchar_t path[MAX_PATH_W] = {};
    if (!ResolvePath(L, 1, path, MAX_PATH_W, &err))
        return Err(L, err);
    if (IsBlocked(path))
        return Err(L, ("Unsafe function"));
    if (IsProgramExtension(path))
        return Err(L, ("Writing program files is not allowed"));
    size_t len = 0;
    const char* data = luaL_checklstring(L, 2, &len);
    if (!FileIO(path, nullptr, nullptr, data, len, true))
        return Err(L, ("Failed to append file"));
    return 0;
}

int readfileasync(lua_State* L)
{
    const char* err = nullptr;
    wchar_t path[MAX_PATH_W] = {};
    if (!ResolvePath(L, 1, path, MAX_PATH_W, &err))
        return Err(L, err);

    if (lua_isyieldable(L))
    {
        std::wstring wpath(path);
        return Yielding::YieldExecution(L,
                                        [wpath]() -> std::function<int(lua_State*)>
                                        {
                                            char* data = nullptr;
                                            size_t len = 0;
                                            bool ok = FileIO(wpath.c_str(), &data, &len, nullptr, 0, false);
                                            std::string body;
                                            if (ok)
                                            {
                                                body.assign(data, len);
                                                HeapFree(GetProcessHeap(), 0, data);
                                            }
                                            return [ok, body = std::move(body)](lua_State* L) -> int
                                            {
                                                if (!ok)
                                                    return Err(L, ("Failed to open file"));
                                                lua_pushlstring(L, body.data(), body.size());
                                                return 1;
                                            };
                                        });
    }

    return readfile(L);
}

int writefileasync(lua_State* L)
{
    luaL_checktype(L, 2, LUA_TSTRING);
    const char* err = nullptr;
    wchar_t path[MAX_PATH_W] = {};
    if (!ResolvePath(L, 1, path, MAX_PATH_W, &err))
        return Err(L, err);
    if (IsBlocked(path))
        return Err(L, ("Unsafe function"));
    if (IsProgramExtension(path))
        return Err(L, ("Writing program files is not allowed"));

    size_t len = 0;
    const char* data = luaL_checklstring(L, 2, &len);
    std::wstring wpath(path);
    std::string body(data, len);

    if (lua_isyieldable(L))
    {
        return Yielding::YieldExecution(L,
                                        [wpath, body = std::move(body)]() -> std::function<int(lua_State*)>
                                        {
                                            bool ok = FileIO(wpath.c_str(), nullptr, nullptr, body.data(), body.size(),
                                                             false);
                                            return [ok](lua_State* L) -> int
                                            {
                                                if (!ok)
                                                    return Err(L, ("Failed to write file"));
                                                return 0;
                                            };
                                        });
    }

    if (!FileIO(path, nullptr, nullptr, body.data(), body.size(), false))
        return Err(L, ("Failed to write file"));
    return 0;
}

int appendfileasync(lua_State* L)
{
    luaL_checktype(L, 2, LUA_TSTRING);
    const char* err = nullptr;
    wchar_t path[MAX_PATH_W] = {};
    if (!ResolvePath(L, 1, path, MAX_PATH_W, &err))
        return Err(L, err);
    if (IsBlocked(path))
        return Err(L, ("Unsafe function"));
    if (IsProgramExtension(path))
        return Err(L, ("Writing program files is not allowed"));

    size_t len = 0;
    const char* data = luaL_checklstring(L, 2, &len);
    std::wstring wpath(path);
    std::string body(data, len);

    if (lua_isyieldable(L))
    {
        return Yielding::YieldExecution(L,
                                        [wpath, body = std::move(body)]() -> std::function<int(lua_State*)>
                                        {
                                            bool ok =
                                                FileIO(wpath.c_str(), nullptr, nullptr, body.data(), body.size(), true);
                                            return [ok](lua_State* L) -> int
                                            {
                                                if (!ok)
                                                    return Err(L, ("Failed to append file"));
                                                return 0;
                                            };
                                        });
    }

    if (!FileIO(path, nullptr, nullptr, body.data(), body.size(), true))
        return Err(L, ("Failed to append file"));
    return 0;
}

int loadfileasync(lua_State* L)
{
    const char* err = nullptr;
    wchar_t path[MAX_PATH_W] = {};
    if (!ResolvePath(L, 1, path, MAX_PATH_W, &err))
        return Err(L, err);

    char chunk[512];
    strcpy_s(chunk, ("loadfileasync"));
    const wchar_t* fname = wcsrchr(path, L'\\');
    WideCharToMultiByte(CP_UTF8, 0, fname ? fname + 1 : path, -1, chunk, sizeof(chunk), nullptr, nullptr);

    if (lua_isyieldable(L))
    {
        std::wstring wpath(path);
        std::string chunkName(chunk);
        return Yielding::YieldExecution(
            L,
            [wpath, chunkName]() -> std::function<int(lua_State*)>
            {
                char* data = nullptr;
                size_t len = 0;
                bool ok = FileIO(wpath.c_str(), &data, &len, nullptr, 0, false);
                std::string bytecode;
                if (ok)
                {
                    std::string src(data, len);
                    HeapFree(GetProcessHeap(), 0, data);
                    bytecode = Execution::CompileScript(std::move(src));
                }
                return [ok, bytecode = std::move(bytecode), chunkName = std::move(chunkName)](lua_State* L) -> int
                {
                    if (!ok)
                        return Err(L, ("Failed to open file"));
                    if (luau_load(L, chunkName.c_str(), bytecode.data(), bytecode.size(), 0) != LUA_OK)
                    {
                        const char* e = lua_tostring(L, -1);
                        std::string msg = e ? e : std::string(("loadfileasync failed"));
                        lua_pop(L, 1);
                        lua_pushnil(L);
                        lua_pushstring(L, msg.c_str());
                        return 2;
                    }
                    Closure* cl = clvalue(luaA_toobject(L, -1));
                    if (cl && !cl->isC && cl->l.p)
                        task_scheduler::SetProtoCapabilities(cl->l.p, &MaxCapabilities);
                    return 1;
                };
            });
    }

    return loadfile(L);
}

static void CollectListEntries(lua_State* L, const std::wstring& dir, const wchar_t* root, size_t rootLen,
                               bool recursive, int tableIdx, int& index)
{
    const std::wstring search = dir + L"\\*";
    WIN32_FIND_DATAW fd = {};
    HANDLE h = FindFirstFileW(search.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE)
        return;
    do
    {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L".."))
            continue;
        const std::wstring full = dir + L"\\" + fd.cFileName;
        const wchar_t* rel = full.c_str();
        if (_wcsnicmp(full.c_str(), root, rootLen) == 0 && full[rootLen] == L'\\')
            rel = full.c_str() + rootLen + 1;
        char utf8[2048];
        if (WideCharToMultiByte(CP_UTF8, 0, rel, -1, utf8, sizeof(utf8), nullptr, nullptr) > 0)
        {
            lua_pushstring(L, utf8);
            lua_rawseti(L, tableIdx, index++);
        }
        if (recursive && (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
            CollectListEntries(L, full, root, rootLen, recursive, tableIdx, index);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

int listfiles(lua_State* L)
{
    const char* err = nullptr;
    wchar_t path[MAX_PATH_W] = {}, root[MAX_PATH_W] = {};
    if (!ResolvePath(L, 1, path, MAX_PATH_W, &err))
        return Err(L, err);
    const bool recursive = lua_toboolean(L, 2) != 0;
    GetRoot(root);
    DWORD a = GetFileAttributesW(path);
    if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY))
        return Err(L, ("Folder does not exist"));

    lua_newtable(L);
    const int tableIdx = lua_gettop(L);
    int index = 1;
    CollectListEntries(L, path, root, wcslen(root), recursive, tableIdx, index);
    return 1;
}

int isfile(lua_State* L)
{
    const char* err = nullptr;
    wchar_t path[MAX_PATH_W] = {};
    if (!ResolvePath(L, 1, path, MAX_PATH_W, &err))
        return Err(L, err);
    DWORD a = GetFileAttributesW(path);
    lua_pushboolean(L, a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY));
    return 1;
}

int isfolder(lua_State* L)
{
    const char* err = nullptr;
    wchar_t path[MAX_PATH_W] = {};
    if (!ResolvePath(L, 1, path, MAX_PATH_W, &err))
        return Err(L, err);
    DWORD a = GetFileAttributesW(path);
    lua_pushboolean(L, a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY));
    return 1;
}

int makefolder(lua_State* L)
{
    const char* err = nullptr;
    wchar_t path[MAX_PATH_W] = {};
    if (!ResolvePath(L, 1, path, MAX_PATH_W, &err))
        return Err(L, err);

    wchar_t* start = path;
    if (path[0] && path[1] == L':' && path[2] == L'\\')
        start = path + 3;

    for (wchar_t* p = start; *p; p++)
    {
        if (*p != L'\\')
            continue;
        *p = L'\0';
        if (!CreateDirectoryW(path, nullptr) && GetLastError() != ERROR_ALREADY_EXISTS)
        {
            *p = L'\\';
            return Err(L, ("Failed to create folder"));
        }
        *p = L'\\';
    }

    if (!CreateDirectoryW(path, nullptr) && GetLastError() != ERROR_ALREADY_EXISTS)
        return Err(L, ("Failed to create folder"));

    return 0;
}

int delfile(lua_State* L)
{
    const char* err = nullptr;
    wchar_t path[MAX_PATH_W] = {};
    if (!ResolvePath(L, 1, path, MAX_PATH_W, &err))
        return Err(L, err);
    DWORD a = GetFileAttributesW(path);
    if (a == INVALID_FILE_ATTRIBUTES || (a & FILE_ATTRIBUTE_DIRECTORY))
        return Err(L, ("File does not exist"));
    CloseAllCachedWriteHandles();
    if (!DeleteFileW(path))
        return Err(L, ("Failed to delete file"));
    return 0;
}

static bool HasUnsafeDeleteSegment(const char* raw, size_t len)
{
    size_t i = 0;
    bool lastWasAllDots = false;
    bool hasAnySegment = false;
    while (i < len)
    {
        while (i < len && (raw[i] == '/' || raw[i] == '\\'))
            ++i;
        if (i >= len)
            break;
        size_t start = i;
        while (i < len && raw[i] != '/' && raw[i] != '\\')
            ++i;
        size_t end = i;
        while (end > start && raw[end - 1] == ' ')
            --end;
        if (end > start)
        {
            hasAnySegment = true;
            bool allDots = true;
            for (size_t j = start; j < end; ++j)
            {
                if (raw[j] != '.')
                {
                    allDots = false;
                    break;
                }
            }
            const size_t segLen = end - start;
            // Reject any parent traversal ("..") or multi-dot ("...") segment anywhere.
            if (allDots && segLen >= 2)
                return true;
            lastWasAllDots = allDots;
        }
    }
    // Reject paths whose final segment is "." (e.g. "." or "folder/."),
    // while allowing harmless leading "./folder" paths.
    return !hasAnySegment || lastWasAllDots;
}

int delfolder(lua_State* L)
{
    if (IsRootRequest(L, 1))
        return Err(L, ("Cannot delete workspace folder"));
    if (lua_isstring(L, 1))
    {
        size_t rawLen = 0;
        const char* raw = lua_tolstring(L, 1, &rawLen);
        if (raw && HasUnsafeDeleteSegment(raw, rawLen))
            return Err(L, ("Cannot delete workspace folder"));
    }
    const char* err = nullptr;
    wchar_t path[MAX_PATH_W] = {}, root[MAX_PATH_W] = {};
    if (!ResolvePath(L, 1, path, MAX_PATH_W, &err))
        return Err(L, err);
    GetRoot(root);
    if (!_wcsicmp(path, root))
        return Err(L, ("Cannot delete workspace folder"));
    DWORD a = GetFileAttributesW(path);
    if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY))
        return Err(L, ("Folder does not exist"));
    CloseAllCachedWriteHandles();
    if (!DeleteFolder(path))
        return Err(L, ("Failed to remove folder"));
    return 0;
}

int copyfile(lua_State* L)
{
    const char* err = nullptr;
    wchar_t src[MAX_PATH_W] = {}, dst[MAX_PATH_W] = {};
    if (!ResolvePath(L, 1, src, MAX_PATH_W, &err))
        return Err(L, err);
    if (!ResolvePath(L, 2, dst, MAX_PATH_W, &err))
        return Err(L, err);
    if (IsProgramExtension(dst))
        return Err(L, ("Writing program files is not allowed"));

    DWORD a = GetFileAttributesW(src);
    if (a == INVALID_FILE_ATTRIBUTES || (a & FILE_ATTRIBUTE_DIRECTORY))
        return Err(L, ("Source file does not exist"));
    if (IsBlocked(src) || IsBlocked(dst))
        return Err(L, ("Unsafe function"));
    if (!_wcsicmp(src, dst))
        return Err(L, ("Source and destination are the same file"));
    if (!EnsureParentDirectory(dst))
        return Err(L, ("Failed to create destination folder"));
    CloseAllCachedWriteHandles();
    if (!CopyFileW(src, dst, FALSE))
        return Err(L, ("Failed to copy file"));
    return 0;
}

int movefile(lua_State* L)
{
    const char* err = nullptr;
    wchar_t src[MAX_PATH_W] = {}, dst[MAX_PATH_W] = {};
    if (!ResolvePath(L, 1, src, MAX_PATH_W, &err))
        return Err(L, err);
    if (!ResolvePath(L, 2, dst, MAX_PATH_W, &err))
        return Err(L, err);
    if (IsProgramExtension(dst))
        return Err(L, ("Writing program files is not allowed"));

    DWORD a = GetFileAttributesW(src);
    if (a == INVALID_FILE_ATTRIBUTES)
        return Err(L, ("File does not exist"));
    const bool srcIsDir = (a & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (!srcIsDir && (IsBlocked(src) || IsBlocked(dst)))
        return Err(L, ("Unsafe function"));
    if (!_wcsicmp(src, dst))
        return Err(L, ("Source and destination are the same file"));
    if (!srcIsDir && !EnsureParentDirectory(dst))
        return Err(L, ("Failed to create destination folder"));

    CloseAllCachedWriteHandles();
    if (!MoveFileExW(src, dst, MOVEFILE_REPLACE_EXISTING))
        return Err(L, ("Failed to move file"));
    return 0;
}

int renamefile(lua_State* L)
{
    const char* err = nullptr;
    wchar_t src[MAX_PATH_W] = {}, dst[MAX_PATH_W] = {};
    if (!ResolvePath(L, 1, src, MAX_PATH_W, &err))
        return Err(L, err);

    // renamefile(oldPath, newName): the second argument is just the new file
    // name inside the same folder as oldPath.
    size_t nameLen = 0;
    const char* rawNewName = luaL_checklstring(L, 2, &nameLen);
    wchar_t newName[MAX_PATH_W] = {};
    if (nameLen == 0 || nameLen >= MAX_PATH_W ||
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, rawNewName, (int)nameLen, newName, MAX_PATH_W) <= 0)
        return Err(L, ("Invalid path"));
    if (wcschr(newName, L'/') || wcschr(newName, L'\\') || wcschr(newName, L':') || !wcscmp(newName, L".") ||
        !wcscmp(newName, L".."))
        return Err(L, ("Invalid path"));

    wchar_t parent[MAX_PATH_W] = {};
    wcscpy_s(parent, src);
    wchar_t* slash = wcsrchr(parent, L'\\');
    if (!slash)
        return Err(L, ("Invalid path"));
    *slash = L'\0';
    swprintf_s(dst, L"%s\\%s", parent, newName);

    DWORD a = GetFileAttributesW(src);
    if (a == INVALID_FILE_ATTRIBUTES)
        return Err(L, ("File does not exist"));
    const bool srcIsDir = (a & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (!srcIsDir && IsProgramExtension(dst))
        return Err(L, ("Writing program files is not allowed"));
    if (!srcIsDir && (IsBlocked(src) || IsBlocked(dst)))
        return Err(L, ("Unsafe function"));
    if (!_wcsicmp(src, dst))
        return 0;

    CloseAllCachedWriteHandles();
    if (!MoveFileExW(src, dst, MOVEFILE_REPLACE_EXISTING))
        return Err(L, ("Failed to rename file"));
    return 0;
}

int getfilesize(lua_State* L)
{
    const char* err = nullptr;
    wchar_t path[MAX_PATH_W] = {};
    if (!ResolvePath(L, 1, path, MAX_PATH_W, &err))
        return Err(L, err);

    DWORD a = GetFileAttributesW(path);
    if (a == INVALID_FILE_ATTRIBUTES)
        return Err(L, ("File does not exist"));
    if (a & FILE_ATTRIBUTE_DIRECTORY)
        return Err(L, ("Path is a folder"));

    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return Err(L, ("Failed to open file"));

    LARGE_INTEGER sz = {};
    if (!GetFileSizeEx(h, &sz))
    {
        CloseHandle(h);
        return Err(L, ("Failed to get file size"));
    }
    CloseHandle(h);

    lua_pushinteger(L, (lua_Integer)sz.QuadPart);
    return 1;
}

int loadfile(lua_State* L)
{
    const char* err = nullptr;
    wchar_t path[MAX_PATH_W] = {};
    if (!ResolvePath(L, 1, path, MAX_PATH_W, &err))
        return Err(L, err);
    char* data = nullptr;
    size_t len = 0;
    if (!FileIO(path, &data, &len, nullptr, 0, false))
        return Err(L, ("Failed to open file"));

    char chunk[512];
    strcpy_s(chunk, ("loadfile"));
    const wchar_t* fname = wcsrchr(path, L'\\');
    WideCharToMultiByte(CP_UTF8, 0, fname ? fname + 1 : path, -1, chunk, sizeof(chunk), nullptr, nullptr);

    std::string src(data, len);
    HeapFree(GetProcessHeap(), 0, data);
    auto bc = Execution::CompileScript(src);

    if (luau_load(L, chunk, bc.data(), bc.size(), 0) != LUA_OK)
    {
        const char* e = lua_tostring(L, -1);
        std::string msg = e ? e : std::string(("loadfile failed"));
        lua_pop(L, 1);
        lua_pushnil(L);
        lua_pushstring(L, msg.c_str());
        return 2;
    }

    Closure* cl = clvalue(luaA_toobject(L, -1));
    task_scheduler::SetProtoCapabilities(cl->l.p, &MaxCapabilities);
    lua_setsafeenv(L, LUA_ENVIRONINDEX, false);
    return 1;
}

int dofile(lua_State* L)
{
    // forward every value the chunk returns; passing 0 here dropped them
    // and made dofile() report nil for any file that returned something.
    if (loadfile(L) != 1)
        lua_error(L);

    // loadfile leaves exactly the chunk on the stack; run it and return
    // only the call's results, not the stack below the chunk.
    const int base = lua_gettop(L) - 1;
    lua_call(L, 0, LUA_MULTRET);
    return lua_gettop(L) - base;
}

int runfileasync(lua_State* L)
{
    if (loadfileasync(L) != 1)
        lua_error(L);
    const int base = lua_gettop(L) - 1;
    lua_call(L, 0, LUA_MULTRET);
    return lua_gettop(L) - base;
}

static int PublishCustomAsset(lua_State* L, const wchar_t* path)
{
    if (IsBlocked(path))
        return Err(L, ("Unsafe function"));
    if (IsProgramExtension(path))
        return Err(L, ("Publishing program files is not allowed"));

    static std::string randomFolder = GenerateRandomName(10);

    try
    {
        char exePath[MAX_PATH]{};
        const DWORD exeLen = GetModuleFileNameA(nullptr, exePath, MAX_PATH);
        if (exeLen == 0 || exeLen >= MAX_PATH)
            return Err(L, ("failed to resolve client path"));
        const auto base = std::filesystem::path(exePath).parent_path();
        const auto assetDir = base / ("content") / ("textures") / randomFolder;

        std::error_code ec;
        if (!std::filesystem::exists(assetDir, ec))
        {
            ec.clear();
            std::filesystem::create_directories(assetDir, ec);
        }
        if (ec)
            return Err(L, ("failed to prepare asset directory"));

        // Hash file contents so updating a file produces a distinct rbxasset URL
        // instead of serving Roblox's cached version of the old content.
        uint64_t hash = 14695981039346656037ULL;
        char* fileData = nullptr;
        size_t fileLen = 0;
        if (FileIO(path, &fileData, &fileLen, nullptr, 0, false))
        {
            for (size_t i = 0; i < fileLen; ++i)
            {
                hash ^= static_cast<uint8_t>(fileData[i]);
                hash *= 1099511628211ULL;
            }
            HeapFree(GetProcessHeap(), 0, fileData);
        }
        char hashHex[20]{};
        snprintf(hashHex, sizeof(hashHex), "%016llx", static_cast<unsigned long long>(hash));

        const std::filesystem::path src(path);
        const std::string hashedName = src.stem().string() + "_" + hashHex + src.extension().string();
        const auto dest = assetDir / hashedName;
        ec.clear();
        if (!std::filesystem::exists(dest, ec))
            std::filesystem::copy_file(src, dest, std::filesystem::copy_options::overwrite_existing, ec);
        if (ec)
            return Err(L, ("failed to copy asset"));

        lua_pushstring(L, (std::string(("rbxasset://textures/")) + randomFolder + ("/") + hashedName).c_str());
        return 1;
    }
    catch (const std::exception&)
    {
        return Err(L, ("failed to publish custom asset"));
    }
}

int getcustomasset(lua_State* L)
{
    const char* err = nullptr;
    wchar_t path[MAX_PATH_W] = {};
    if (!ResolvePath(L, 1, path, MAX_PATH_W, &err))
        return Err(L, err);
    DWORD a = GetFileAttributesW(path);
    if (a == INVALID_FILE_ATTRIBUTES || (a & FILE_ATTRIBUTE_DIRECTORY))
        return Err(L, ("file does not exist"));

    return PublishCustomAsset(L, path);
}

int writecustomasset(lua_State* L)
{
    const char* err = nullptr;
    wchar_t path[MAX_PATH_W] = {};
    if (!ResolvePath(L, 1, path, MAX_PATH_W, &err))
        return Err(L, err);
    if (IsBlocked(path))
        return Err(L, ("Unsafe function"));
    if (IsProgramExtension(path))
        return Err(L, ("Writing program files is not allowed"));

    size_t dataLen = 0;
    const char* data = luaL_checklstring(L, 2, &dataLen);

    std::error_code ec;
    auto parent = std::filesystem::path(path).parent_path();
    if (!parent.empty() && !std::filesystem::exists(parent, ec))
        std::filesystem::create_directories(parent, ec);

    CloseAllCachedWriteHandles();
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out.is_open())
        return Err(L, ("failed to open file for writing"));
    if (dataLen > 0)
        out.write(data, static_cast<std::streamsize>(dataLen));
    out.close();
    if (!out)
        return Err(L, ("failed to write file"));

    return PublishCustomAsset(L, path);
}

static int getfilemodified(lua_State* L)
{
    const char* err = nullptr;
    wchar_t path[MAX_PATH_W] = {};
    if (!ResolvePath(L, 1, path, MAX_PATH_W, &err))
        return Err(L, err);
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &fad))
        return Err(L, ("File does not exist"));
    ULARGE_INTEGER uli{};
    uli.LowPart = fad.ftLastWriteTime.dwLowDateTime;
    uli.HighPart = fad.ftLastWriteTime.dwHighDateTime;
    const double unixSec = static_cast<double>((uli.QuadPart - 116444736000000000ULL) / 10000000ULL);
    lua_pushnumber(L, unixSec);
    return 1;
}

static int ensurefolder(lua_State* L)
{
    const char* err = nullptr;
    wchar_t path[MAX_PATH_W] = {};
    if (!ResolvePath(L, 1, path, MAX_PATH_W, &err))
        return Err(L, err);
    std::error_code ec;
    std::filesystem::create_directories(path, ec);
    if (ec)
        return Err(L, ("Failed to create directory"));
    lua_pushboolean(L, 1);
    return 1;
}

static int getfileextension(lua_State* L)
{
    size_t len = 0;
    const char* raw = luaL_checklstring(L, 1, &len);
    std::string_view sv(raw, len);
    const size_t slash = sv.find_last_of("/\\");
    const std::string_view base = (slash == std::string_view::npos) ? sv : sv.substr(slash + 1);
    const size_t dot = base.find_last_of('.');
    if (dot == std::string_view::npos || dot == 0)
    {
        lua_pushstring(L, "");
        return 1;
    }
    const std::string_view ext = base.substr(dot);
    lua_pushlstring(L, ext.data(), ext.size());
    return 1;
}

static int getfilename(lua_State* L)
{
    size_t len = 0;
    const char* raw = luaL_checklstring(L, 1, &len);
    std::string_view sv(raw, len);
    while (!sv.empty() && (sv.back() == '/' || sv.back() == '\\'))
        sv.remove_suffix(1);
    const size_t slash = sv.find_last_of("/\\");
    const std::string_view base = (slash == std::string_view::npos) ? sv : sv.substr(slash + 1);
    lua_pushlstring(L, base.data(), base.size());
    return 1;
}

static int getparentfolder(lua_State* L)
{
    size_t len = 0;
    const char* raw = luaL_checklstring(L, 1, &len);
    std::string_view sv(raw, len);
    while (!sv.empty() && (sv.back() == '/' || sv.back() == '\\'))
        sv.remove_suffix(1);
    const size_t slash = sv.find_last_of("/\\");
    if (slash == std::string_view::npos)
    {
        lua_pushstring(L, "");
        return 1;
    }
    const std::string_view parent = sv.substr(0, slash);
    lua_pushlstring(L, parent.data(), parent.size());
    return 1;
}

static int isfolderempty(lua_State* L)
{
    const char* err = nullptr;
    wchar_t path[MAX_PATH_W] = {};
    if (!ResolvePath(L, 1, path, MAX_PATH_W, &err))
        return Err(L, err);
    DWORD a = GetFileAttributesW(path);
    if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY))
        return Err(L, ("Folder does not exist"));
    std::error_code ec;
    auto it = std::filesystem::directory_iterator(path, ec);
    if (ec)
        return Err(L, ("Failed to read folder"));
    lua_pushboolean(L, it == std::filesystem::directory_iterator());
    return 1;
}

static int truncatefile(lua_State* L)
{
    const char* err = nullptr;
    wchar_t path[MAX_PATH_W] = {};
    if (!ResolvePath(L, 1, path, MAX_PATH_W, &err))
        return Err(L, err);
    if (IsBlocked(path))
        return Err(L, ("Unsafe function"));
    const lua_Integer sz = luaL_optinteger(L, 2, 0);
    if (sz < 0)
        return Err(L, ("Invalid size"));
    HANDLE h =
        CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return Err(L, ("Failed to open file"));
    LARGE_INTEGER li{};
    li.QuadPart = static_cast<LONGLONG>(sz);
    const BOOL ok = SetFilePointerEx(h, li, nullptr, FILE_BEGIN) && SetEndOfFile(h);
    CloseHandle(h);
    if (!ok)
        return Err(L, ("Failed to truncate file"));
    return 0;
}

static int getfilecount(lua_State* L)
{
    const char* err = nullptr;
    wchar_t path[MAX_PATH_W] = {};
    if (!ResolvePath(L, 1, path, MAX_PATH_W, &err))
        return Err(L, err);
    DWORD a = GetFileAttributesW(path);
    if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY))
        return Err(L, ("Folder does not exist"));
    const bool recursive = lua_toboolean(L, 2) != 0;
    std::error_code ec;
    size_t count = 0;
    if (recursive)
    {
        for (const auto& entry : std::filesystem::recursive_directory_iterator(path, ec))
        {
            if (entry.is_regular_file(ec))
                ++count;
        }
    }
    else
    {
        for (const auto& entry : std::filesystem::directory_iterator(path, ec))
        {
            if (entry.is_regular_file(ec))
                ++count;
        }
    }
    lua_pushinteger(L, static_cast<int>(count));
    return 1;
}

static int getfiles(lua_State* L)
{
    const char* err = nullptr;
    wchar_t path[MAX_PATH_W] = {};
    if (!ResolvePath(L, 1, path, MAX_PATH_W, &err))
        return Err(L, err);
    DWORD a = GetFileAttributesW(path);
    if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY))
        return Err(L, ("Folder does not exist"));
    lua_newtable(L);
    std::error_code ec;
    int idx = 1;
    wchar_t root[MAX_PATH_W] = {};
    GetRoot(root);
    const size_t rootLen = wcslen(root);
    for (const auto& entry : std::filesystem::directory_iterator(path, ec))
    {
        if (!entry.is_regular_file(ec))
            continue;
        const std::wstring full = entry.path().wstring();
        const wchar_t* rel = full.c_str();
        if (full.size() > rootLen && full[rootLen] == L'\\')
            rel = full.c_str() + rootLen + 1;
        char utf8[2048]{};
        if (WideCharToMultiByte(CP_UTF8, 0, rel, -1, utf8, sizeof(utf8), nullptr, nullptr) > 0)
        {
            lua_pushstring(L, utf8);
            lua_rawseti(L, -2, idx++);
        }
    }
    return 1;
}

static int getfolders(lua_State* L)
{
    const char* err = nullptr;
    wchar_t path[MAX_PATH_W] = {};
    if (!ResolvePath(L, 1, path, MAX_PATH_W, &err))
        return Err(L, err);
    DWORD a = GetFileAttributesW(path);
    if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY))
        return Err(L, ("Folder does not exist"));
    lua_newtable(L);
    std::error_code ec;
    int idx = 1;
    wchar_t root[MAX_PATH_W] = {};
    GetRoot(root);
    const size_t rootLen = wcslen(root);
    for (const auto& entry : std::filesystem::directory_iterator(path, ec))
    {
        if (!entry.is_directory(ec))
            continue;
        const std::wstring full = entry.path().wstring();
        const wchar_t* rel = full.c_str();
        if (full.size() > rootLen && full[rootLen] == L'\\')
            rel = full.c_str() + rootLen + 1;
        char utf8[2048]{};
        if (WideCharToMultiByte(CP_UTF8, 0, rel, -1, utf8, sizeof(utf8), nullptr, nullptr) > 0)
        {
            lua_pushstring(L, utf8);
            lua_rawseti(L, -2, idx++);
        }
    }
    return 1;
}

static int readfilelines(lua_State* L)
{
    const char* err = nullptr;
    wchar_t path[MAX_PATH_W] = {};
    if (!ResolvePath(L, 1, path, MAX_PATH_W, &err))
        return Err(L, err);
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &fad) || (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
        return Err(L, ("File does not exist"));
    char* data = nullptr;
    size_t len = 0;
    if (!FileIO(path, &data, &len, nullptr, 0, false))
        return Err(L, ("Failed to open file"));
    lua_newtable(L);
    int idx = 1;
    size_t start = 0;
    for (size_t i = 0; i <= len; ++i)
    {
        if (i == len || data[i] == '\n')
        {
            size_t end = i;
            if (end > start && data[end - 1] == '\r')
                --end;
            if (i < len || end > start)
            {
                lua_pushlstring(L, data + start, end - start);
                lua_rawseti(L, -2, idx++);
            }
            start = i + 1;
        }
    }
    HeapFree(GetProcessHeap(), 0, data);
    return 1;
}

static int writefilelines(lua_State* L)
{
    luaL_checktype(L, 2, LUA_TTABLE);
    const char* err = nullptr;
    wchar_t path[MAX_PATH_W] = {};
    if (!ResolvePath(L, 1, path, MAX_PATH_W, &err))
        return Err(L, err);
    if (IsBlocked(path))
        return Err(L, ("Unsafe function"));
    if (IsProgramExtension(path))
        return Err(L, ("Writing program files is not allowed"));
    std::string out;
    const int n = static_cast<int>(lua_objlen(L, 2));
    for (int i = 1; i <= n; ++i)
    {
        lua_rawgeti(L, 2, i);
        size_t l = 0;
        const char* s = lua_tolstring(L, -1, &l);
        if (s)
            out.append(s, l);
        lua_pop(L, 1);
        if (i < n)
            out.push_back('\n');
    }
    if (!FileIO(path, nullptr, nullptr, out.data(), out.size(), false))
        return Err(L, ("Failed to write file"));
    return 0;
}

static int readfilebytes(lua_State* L)
{
    const char* err = nullptr;
    wchar_t path[MAX_PATH_W] = {};
    if (!ResolvePath(L, 1, path, MAX_PATH_W, &err))
        return Err(L, err);
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &fad) || (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
        return Err(L, ("File does not exist"));
    char* data = nullptr;
    size_t len = 0;
    if (!FileIO(path, &data, &len, nullptr, 0, false))
        return Err(L, ("Failed to open file"));
    lua_createtable(L, static_cast<int>(len), 0);
    for (size_t i = 0; i < len; ++i)
    {
        lua_pushinteger(L, static_cast<unsigned char>(data[i]));
        lua_rawseti(L, -2, static_cast<int>(i + 1));
    }
    HeapFree(GetProcessHeap(), 0, data);
    return 1;
}

static int writefilebytes(lua_State* L)
{
    luaL_checktype(L, 2, LUA_TTABLE);
    const char* err = nullptr;
    wchar_t path[MAX_PATH_W] = {};
    if (!ResolvePath(L, 1, path, MAX_PATH_W, &err))
        return Err(L, err);
    if (IsBlocked(path))
        return Err(L, ("Unsafe function"));
    if (IsProgramExtension(path))
        return Err(L, ("Writing program files is not allowed"));
    const int n = static_cast<int>(lua_objlen(L, 2));
    std::string out;
    out.resize(static_cast<size_t>(n));
    for (int i = 1; i <= n; ++i)
    {
        lua_rawgeti(L, 2, i);
        out[static_cast<size_t>(i - 1)] = static_cast<char>(static_cast<unsigned char>(lua_tointeger(L, -1)));
        lua_pop(L, 1);
    }
    if (!FileIO(path, nullptr, nullptr, out.data(), out.size(), false))
        return Err(L, ("Failed to write file"));
    return 0;
}

static int findfiles(lua_State* L)
{
    const char* err = nullptr;
    wchar_t path[MAX_PATH_W] = {}, root[MAX_PATH_W] = {};
    if (!ResolvePath(L, 1, path, MAX_PATH_W, &err))
        return Err(L, err);
    const char* pattern = luaL_optstring(L, 2, "");
    const bool recursive = lua_toboolean(L, 3) != 0;
    GetRoot(root);
    const size_t rootLen = wcslen(root);
    DWORD a = GetFileAttributesW(path);
    if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY))
        return Err(L, ("Folder does not exist"));
    lua_newtable(L);
    std::error_code ec;
    int idx = 1;
    auto checkAndPush = [&](const std::filesystem::directory_entry& entry)
    {
        if (!entry.is_regular_file(ec))
            return;
        const std::wstring full = entry.path().wstring();
        const wchar_t* rel = full.c_str();
        if (full.size() > rootLen && full[rootLen] == L'\\')
            rel = full.c_str() + rootLen + 1;
        char utf8[2048]{};
        if (WideCharToMultiByte(CP_UTF8, 0, rel, -1, utf8, sizeof(utf8), nullptr, nullptr) > 0)
        {
            if (pattern[0] == '\0' || std::string_view(utf8).find(pattern) != std::string_view::npos)
            {
                lua_pushstring(L, utf8);
                lua_rawseti(L, -2, idx++);
            }
        }
    };
    if (recursive)
    {
        for (const auto& entry : std::filesystem::recursive_directory_iterator(path, ec))
            checkAndPush(entry);
    }
    else
    {
        for (const auto& entry : std::filesystem::directory_iterator(path, ec))
            checkAndPush(entry);
    }
    return 1;
}

static int fs_dir_snapshot(lua_State* L)
{
    const char* err = nullptr;
    wchar_t path[MAX_PATH_W] = {}, root[MAX_PATH_W] = {};
    if (!ResolvePath(L, 1, path, MAX_PATH_W, &err))
        return Err(L, err);
    GetRoot(root);

    DWORD attr = GetFileAttributesW(path);
    if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY))
        return Err(L, ("Folder does not exist"));

    lua_newtable(L);
    std::error_code ec;
    const size_t rootLen = wcslen(root);
    for (std::filesystem::recursive_directory_iterator it(path, ec), end; it != end && !ec; it.increment(ec))
    {
        if (it->is_directory(ec))
            continue;

        const std::wstring full = it->path().wstring();
        const wchar_t* rel = full.c_str();
        if (_wcsnicmp(full.c_str(), root, rootLen) == 0 && (full[rootLen] == L'\\' || full[rootLen] == L'/'))
            rel = full.c_str() + rootLen + 1;

        char utf8[2048] = {};
        WideCharToMultiByte(CP_UTF8, 0, rel, -1, utf8, sizeof(utf8), nullptr, nullptr);
        for (char* p = utf8; *p; ++p)
        {
            if (*p == '\\')
                *p = '/';
        }

        const auto ftime = it->last_write_time(ec).time_since_epoch().count();
        const auto fsize = it->file_size(ec);
        std::string stamp = std::to_string(ftime) + ":" + std::to_string(fsize);
        lua_pushstring(L, utf8);
        lua_pushlstring(L, stamp.data(), stamp.size());
        lua_rawset(L, -3);
    }

    return 1;
}

static void RegisterDirectoryWatcherGlobal(lua_State* L)
{
    const std::string& source = EmbeddedScripts::Get(EmbeddedScripts::Id::DirectoryWatcher);
    if (source.empty())
        return;
    std::string bytecode = Execution::CompileScript(source);
    if (luau_load(L, "=DirectoryWatcher", bytecode.data(), bytecode.size(), 0) != LUA_OK)
    {
        lua_pop(L, 1);
        return;
    }
    if (Closure* cl = clvalue(luaA_toobject(L, -1)))
        if (cl && cl->l.p)
            task_scheduler::SetProtoCapabilities(cl->l.p, &MaxCapabilities);

    if (lua_pcall(L, 0, 1, 0) == LUA_OK)
        lua_setglobal(L, "DirectoryWatcher");
    else
        lua_pop(L, 1);
}

void register_lib(lua_State* L)
{
    Environment->make_global(L, ("readfile"), Filesystem::readfile, Filesystem::funcnameinc++);
    Environment->make_global(L, ("writefile"), Filesystem::writefile, Filesystem::funcnameinc++);
    Environment->make_global(L, ("appendfile"), Filesystem::appendfile, Filesystem::funcnameinc++);
    Environment->make_global(L, ("listfiles"), Filesystem::listfiles, Filesystem::funcnameinc++);
    Environment->make_global(L, ("isfile"), Filesystem::isfile, Filesystem::funcnameinc++);
    Environment->make_global(L, ("isfolder"), Filesystem::isfolder, Filesystem::funcnameinc++);
    Environment->make_global(L, ("makefolder"), Filesystem::makefolder, Filesystem::funcnameinc++);
    Environment->make_global(L, ("delfile"), Filesystem::delfile, Filesystem::funcnameinc++);
    Environment->make_global(L, ("delfolder"), Filesystem::delfolder, Filesystem::funcnameinc++);
    Environment->make_global(L, ("copyfile"), Filesystem::copyfile, Filesystem::funcnameinc++);
    Environment->make_global(L, ("movefile"), Filesystem::movefile, Filesystem::funcnameinc++);
    Environment->make_global(L, ("renamefile"), Filesystem::renamefile, Filesystem::funcnameinc++);
    Environment->make_global(L, ("getfilesize"), Filesystem::getfilesize, Filesystem::funcnameinc++);
    Environment->make_global(L, ("getfilemodified"), Filesystem::getfilemodified, Filesystem::funcnameinc++);
    Environment->make_global(L, ("ensurefolder"), Filesystem::ensurefolder, Filesystem::funcnameinc++);
    Environment->make_global(L, ("getfileextension"), Filesystem::getfileextension, Filesystem::funcnameinc++);
    Environment->make_global(L, ("getfilename"), Filesystem::getfilename, Filesystem::funcnameinc++);
    Environment->make_global(L, ("getparentfolder"), Filesystem::getparentfolder, Filesystem::funcnameinc++);
    Environment->make_global(L, ("isfolderempty"), Filesystem::isfolderempty, Filesystem::funcnameinc++);
    Environment->make_global(L, ("truncatefile"), Filesystem::truncatefile, Filesystem::funcnameinc++);
    Environment->make_global(L, ("getfilecount"), Filesystem::getfilecount, Filesystem::funcnameinc++);
    Environment->make_global(L, ("getfiles"), Filesystem::getfiles, Filesystem::funcnameinc++);
    Environment->make_global(L, ("getfolders"), Filesystem::getfolders, Filesystem::funcnameinc++);
    Environment->make_global(L, ("readfilelines"), Filesystem::readfilelines, Filesystem::funcnameinc++);
    Environment->make_global(L, ("writefilelines"), Filesystem::writefilelines, Filesystem::funcnameinc++);
    Environment->make_global(L, ("readfilebytes"), Filesystem::readfilebytes, Filesystem::funcnameinc++);
    Environment->make_global(L, ("writefilebytes"), Filesystem::writefilebytes, Filesystem::funcnameinc++);
    Environment->make_global(L, ("findfiles"), Filesystem::findfiles, Filesystem::funcnameinc++);
    Environment->make_global(L, ("loadfile"), Filesystem::loadfile, Filesystem::funcnameinc++);
    Environment->make_global(L, ("dofile"), Filesystem::dofile, Filesystem::funcnameinc++);
    Environment->make_global(L, ("runfile"), Filesystem::dofile, Filesystem::funcnameinc++);
    Environment->make_global(L, ("runfileasync"), Filesystem::runfileasync, Filesystem::funcnameinc++);
    Environment->make_global(L, ("getcustomasset"), Filesystem::getcustomasset, Filesystem::funcnameinc++);
    Environment->make_global(L, ("writecustomasset"), Filesystem::writecustomasset, Filesystem::funcnameinc++);
    Environment->make_global(L, ("__fs_dir_snapshot"), fs_dir_snapshot, Filesystem::funcnameinc++);
    RegisterDirectoryWatcherGlobal(L);

    Environment->make_global(L, ("readfileasync"), Filesystem::readfileasync, Filesystem::funcnameinc++);
    Environment->make_global(L, ("writefileasync"), Filesystem::writefileasync, Filesystem::funcnameinc++);
    Environment->make_global(L, ("appendfileasync"), Filesystem::appendfileasync, Filesystem::funcnameinc++);
    Environment->make_global(L, ("loadfileasync"), Filesystem::loadfileasync, Filesystem::funcnameinc++);
}
} // namespace Filesystem
