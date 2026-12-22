#include "core/diagnostics/crash_handler.hpp"

#include "core/globals.hpp"
#include "core/module_info.hpp"
#include "core/roblox/offsets/client.hpp"

#include <Windows.h>

#include <TlHelp32.h>
#include <intrin.h>

#include <csignal>
#include <cstdint>
#include <cstdio>
#include <exception>

namespace CrashHandler
{
namespace
{
volatile LONG g_handlingCrash = 0;
volatile LONG g_handlingContinueCrash = 0;
CRITICAL_SECTION g_vehLock;
INIT_ONCE g_vehLockOnce = INIT_ONCE_STATIC_INIT;

BOOL CALLBACK InitVehLock(PINIT_ONCE, PVOID, PVOID*)
{
    InitializeCriticalSection(&g_vehLock);
    return TRUE;
}

bool SafeRead(uintptr_t address, uintptr_t& result)
{
    result = 0;

    __try
    {
        result = *reinterpret_cast<const uintptr_t*>(address);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

uintptr_t ProcessBase()
{
    return reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
}

unsigned long long OffsetFromBase(uintptr_t absolute, uintptr_t base)
{
    if (base != 0 && absolute >= base)
        return static_cast<unsigned long long>(absolute - base);
    return static_cast<unsigned long long>(absolute);
}

void WriteCrashHeader(FILE* file, const char* title)
{
    if (!file)
        return;

    SYSTEMTIME time{};
    GetLocalTime(&time);
    const uintptr_t base = ProcessBase();
    fprintf(file,
            "========================================\n"
            "%s\n"
            "========================================\n\n"
            "time:          %04u-%02u-%02u %02u:%02u:%02u\n"
            "pid:           %lu\n"
            "tid:           %lu\n"
            "orion_version: %s\n"
            "target_client: %s (%s)\n"
            "process_base:  0x%016llX\n"
            "\nactive_offsets_rva:\n"
            "  RawScheduler         = 0x%llX\n"
            "  FakeDataModelPointer = 0x%llX\n"
            "  OpcodeLookupTable    = 0x%llX\n"
            "  LuaVMLoad            = 0x%llX\n"
            "  Luau_Execute         = 0x%llX\n"
            "  TaskDefer            = 0x%llX\n"
            "  ScriptContextResume  = 0x%llX\n"
            "  CastArgs             = 0x%llX\n"
            "  LuauLoadDtcPatch     = 0x%llX\n",
            title ? title : "SherSploitt Crash Log", time.wYear, time.wMonth, time.wDay, time.wHour, time.wMinute,
            time.wSecond, GetCurrentProcessId(), GetCurrentThreadId(), ModuleInfo::Version,
            ModuleInfo::SupportedClientVersion, ModuleInfo::SupportedClientTag, static_cast<unsigned long long>(base),
            OffsetFromBase(ClientOffsets::RawScheduler, base),
            OffsetFromBase(ClientOffsets::DataModel::FakeDataModelPointer, base),
            OffsetFromBase(ClientOffsets::OpcodeLookupTable, base), OffsetFromBase(ClientOffsets::LuaVMLoad, base),
            OffsetFromBase(ClientOffsets::Luau::Luau_Execute, base), OffsetFromBase(ClientOffsets::TaskDefer, base),
            OffsetFromBase(ClientOffsets::ScriptContextResume, base), OffsetFromBase(ClientOffsets::CastArgs, base),
            static_cast<unsigned long long>(ClientOffsets::Security::LuauLoadDtcPatch));
}

void WriteModuleList(FILE* file)
{
    if (!file)
        return;

    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, GetCurrentProcessId());
    if (snapshot == INVALID_HANDLE_VALUE)
    {
        fprintf(file, "\nloaded_modules: unavailable (error=%lu)\n", GetLastError());
        return;
    }

    MODULEENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    fprintf(file, "\nloaded_modules:\n");
    size_t listed = 0;
    if (Module32FirstW(snapshot, &entry))
    {
        do
        {
            if (listed >= 256)
            {
                fprintf(file, "  ... (truncated at 256 modules)\n");
                break;
            }
            fprintf(file, "  0x%016llX  %7llu KB  %ls\n",
                    static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(entry.modBaseAddr)),
                    static_cast<unsigned long long>(entry.modBaseSize / 1024), entry.szModule);
            ++listed;
        } while (Module32NextW(snapshot, &entry));
    }
    fprintf(file, "  listed=%llu\n", static_cast<unsigned long long>(listed));
    CloseHandle(snapshot);
}

void WriteCrashHeaderIfEmpty(FILE* file, const char* title)
{
    if (!file)
        return;
    fseek(file, 0, SEEK_END);
    const long size = ftell(file);
    if (size <= 0)
    {
        WriteCrashHeader(file, title);
        WriteModuleList(file);
        fprintf(file, "\n");
    }
}

void GetModuleName(uintptr_t address, char* out, size_t size)
{
    if (!out || !size)
        return;

    out[0] = '\0';

    HMODULE module = nullptr;

    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCSTR>(address), &module))
    {
        sprintf_s(out, size, "0x%llX", static_cast<unsigned long long>(address));
        return;
    }

    char path[MAX_PATH]{};

    if (!GetModuleFileNameA(module, path, MAX_PATH))
    {
        sprintf_s(out, size, "0x%llX", static_cast<unsigned long long>(address));
        return;
    }

    const char* name = strrchr(path, '\\');
    name = name ? name + 1 : path;

    const uintptr_t base = reinterpret_cast<uintptr_t>(module);

    sprintf_s(out, size, "%s+0x%llX", name, static_cast<unsigned long long>(address - base));
}

void WriteRegisters(FILE* file, const CONTEXT* ctx)
{
    if (!file || !ctx)
        return;

#ifdef _M_X64
    fprintf(file,
            "\nregisters:\n"
            "RAX = %016llX\n"
            "RBX = %016llX\n"
            "RCX = %016llX\n"
            "RDX = %016llX\n"
            "RSI = %016llX\n"
            "RDI = %016llX\n"
            "RBP = %016llX\n"
            "RSP = %016llX\n"
            "RIP = %016llX\n"
            "R8  = %016llX\n"
            "R9  = %016llX\n"
            "R10 = %016llX\n"
            "R11 = %016llX\n"
            "R12 = %016llX\n"
            "R13 = %016llX\n"
            "R14 = %016llX\n"
            "R15 = %016llX\n"
            "EFLAGS = %08lX\n",
            ctx->Rax, ctx->Rbx, ctx->Rcx, ctx->Rdx, ctx->Rsi, ctx->Rdi, ctx->Rbp, ctx->Rsp, ctx->Rip, ctx->R8, ctx->R9,
            ctx->R10, ctx->R11, ctx->R12, ctx->R13, ctx->R14, ctx->R15, ctx->EFlags);
#endif
}

void WriteStack(FILE* file, const CONTEXT* ctx)
{
    if (!file || !ctx)
        return;

#ifdef _M_X64
    fprintf(file, "\nstack:\n");

    uintptr_t stack = ctx->Rsp;

    for (int i = 0; i < 64; ++i)
    {
        uintptr_t value = 0;

        if (!SafeRead(stack + (i * sizeof(uintptr_t)), value))
            break;

        if (!value)
            continue;

        char symbol[512]{};
        GetModuleName(value, symbol, sizeof(symbol));

        fprintf(file, "  [%02d] %016llX  %s\n", i, static_cast<unsigned long long>(value), symbol);
    }
#endif
}

void WriteException(FILE* file, EXCEPTION_POINTERS* ep)
{
    if (!file || !ep || !ep->ExceptionRecord)
        return;

    const EXCEPTION_RECORD* record = ep->ExceptionRecord;
    const CONTEXT* context = ep->ContextRecord;

    char address[512]{};

    GetModuleName(reinterpret_cast<uintptr_t>(record->ExceptionAddress), address, sizeof(address));

    fprintf(file,
            "exception:\n"
            "  code      = 0x%08lX\n"
            "  flags     = 0x%08lX\n"
            "  address   = %s\n"
            "  parameters = %lu\n",
            record->ExceptionCode, record->ExceptionFlags, address, record->NumberParameters);

    for (DWORD i = 0; i < record->NumberParameters && i < EXCEPTION_MAXIMUM_PARAMETERS; ++i)
    {
        fprintf(file, "  param[%lu] = 0x%llX\n", i, static_cast<unsigned long long>(record->ExceptionInformation[i]));
    }

    if (record->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && record->NumberParameters >= 2)
    {
        const char* type = record->ExceptionInformation[0] == 0   ? "read"
                           : record->ExceptionInformation[0] == 1 ? "write"
                                                                  : "execute";

        fprintf(file,
                "  access    = %s\n"
                "  address   = 0x%llX\n",
                type, static_cast<unsigned long long>(record->ExceptionInformation[1]));
    }

    WriteRegisters(file, context);
    WriteStack(file, context);
}

LONG WINAPI Handler(EXCEPTION_POINTERS* ep)
{
    if (InterlockedCompareExchange(&g_handlingCrash, 1, 0) != 0)
        return EXCEPTION_CONTINUE_SEARCH;

    wchar_t folder[MAX_PATH]{};
    wchar_t path[MAX_PATH]{};

    if (!ExpandEnvironmentStringsW(L"%LOCALAPPDATA%\\Orion\\Crashlogs", folder, MAX_PATH))
    {
        InterlockedExchange(&g_handlingCrash, 0);
        return EXCEPTION_CONTINUE_SEARCH;
    }

    wchar_t base[MAX_PATH]{};
    if (ExpandEnvironmentStringsW(L"%LOCALAPPDATA%\\Orion", base, MAX_PATH))
    {
        CreateDirectoryW(base, nullptr);
    }
    CreateDirectoryW(folder, nullptr);

    swprintf_s(path, L"%s\\Crashlog_%lu.txt", folder, GetCurrentProcessId());

    FILE* file = nullptr;

    if (_wfopen_s(&file, path, L"w") != 0 || !file)
    {
        InterlockedExchange(&g_handlingCrash, 0);
        return EXCEPTION_CONTINUE_SEARCH;
    }

    WriteCrashHeader(file, "SherSploitt Crash Log");
    WriteModuleList(file);
    fprintf(file, "\n");

    __try
    {
        WriteException(file, ep);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        fprintf(file, "\n[exception while generating crash information]\n");
    }

    fprintf(file, "\n========================================\n");

    fclose(file);

    __try
    {
        wchar_t message[1024]{};

        swprintf_s(message, L"A crash occurred.\n\nCrash log:\n%s", path);

        MessageBoxW(nullptr, message, ModuleInfo::ExecutorNameW, MB_OK | MB_ICONERROR | MB_TOPMOST);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }

    TerminateProcess(GetCurrentProcess(), 0);
    InterlockedExchange(&g_handlingCrash, 0);

    return EXCEPTION_CONTINUE_SEARCH;
}

LONG WINAPI ContinueHandler(EXCEPTION_POINTERS* ep)
{
    if (!ep || !ep->ExceptionRecord)
        return EXCEPTION_CONTINUE_SEARCH;

    const DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION &&
        code != EXCEPTION_INT_DIVIDE_BY_ZERO && code != EXCEPTION_STACK_OVERFLOW && code != 0xC0000409)
    {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    const uintptr_t excAddr = reinterpret_cast<uintptr_t>(ep->ExceptionRecord->ExceptionAddress);
    if (excAddr >= 0xFFFFFFFFFFFF0000ULL)
        return EXCEPTION_CONTINUE_SEARCH;

    if (InterlockedCompareExchange(&g_handlingContinueCrash, 1, 0) != 0)
        return EXCEPTION_CONTINUE_SEARCH;

    wchar_t folder[MAX_PATH]{};
    wchar_t path[MAX_PATH]{};
    if (ExpandEnvironmentStringsW(L"%LOCALAPPDATA%\\Orion\\Crashlogs", folder, MAX_PATH))
    {
        wchar_t base[MAX_PATH]{};
        if (ExpandEnvironmentStringsW(L"%LOCALAPPDATA%\\Orion", base, MAX_PATH))
            CreateDirectoryW(base, nullptr);
        CreateDirectoryW(folder, nullptr);
        swprintf_s(path, L"%s\\Crashlog_%lu.txt", folder, GetCurrentProcessId());
        FILE* file = nullptr;
        if (_wfopen_s(&file, path, L"w") == 0 && file)
        {
            WriteCrashHeader(file, "SherSploitt Crash Log (VCH)");
            WriteModuleList(file);
            fprintf(file, "\n");
            __try
            {
                WriteException(file, ep);
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                fprintf(file, "\n[exception while generating crash information]\n");
            }
            fprintf(file, "\n========================================\n");
            fclose(file);
        }
    }

    InterlockedExchange(&g_handlingContinueCrash, 0);
    return EXCEPTION_CONTINUE_SEARCH;
}

LONG WINAPI VehLogger(EXCEPTION_POINTERS* ep)
{
    if (!ep || !ep->ExceptionRecord)
        return EXCEPTION_CONTINUE_SEARCH;

    const DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION &&
        code != EXCEPTION_INT_DIVIDE_BY_ZERO && code != EXCEPTION_STACK_OVERFLOW && code != 0xC0000409)
    {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    const uintptr_t excAddr = reinterpret_cast<uintptr_t>(ep->ExceptionRecord->ExceptionAddress);
    if (excAddr >= 0xFFFFFFFFFFFF0000ULL)
        return EXCEPTION_CONTINUE_SEARCH;

    static volatile LONG count = 0;
    if (InterlockedIncrement(&count) > 25)
        return EXCEPTION_CONTINUE_SEARCH;

    InitOnceExecuteOnce(&g_vehLockOnce, InitVehLock, nullptr, nullptr);
    EnterCriticalSection(&g_vehLock);
    static wchar_t folder[MAX_PATH]{};
    static wchar_t path[MAX_PATH]{};
    if (ExpandEnvironmentStringsW(L"%LOCALAPPDATA%\\Orion\\Crashlogs", folder, MAX_PATH))
    {
        static wchar_t base[MAX_PATH]{};
        if (ExpandEnvironmentStringsW(L"%LOCALAPPDATA%\\Orion", base, MAX_PATH))
            CreateDirectoryW(base, nullptr);
        CreateDirectoryW(folder, nullptr);
        swprintf_s(path, L"%s\\Veh_%lu.log", folder, GetCurrentProcessId());
        FILE* file = nullptr;
        if (_wfopen_s(&file, path, L"a") == 0 && file)
        {
            WriteCrashHeaderIfEmpty(file, "SherSploitt VEH Log");
            static char addr[512]{};
            GetModuleName(excAddr, addr, sizeof(addr));
            fprintf(file, "\n==== exception tid=%lu code=0x%08lX flags=0x%08lX addr=%s ====\n", GetCurrentThreadId(),
                    code, ep->ExceptionRecord->ExceptionFlags, addr);
            if (code != EXCEPTION_STACK_OVERFLOW)
                WriteException(file, ep);
            fclose(file);
        }
    }
    LeaveCriticalSection(&g_vehLock);

    return EXCEPTION_CONTINUE_SEARCH;
}

void WriteCrashNote(const char* reason)
{
    wchar_t folder[MAX_PATH]{};
    wchar_t path[MAX_PATH]{};
    if (!ExpandEnvironmentStringsW(L"%LOCALAPPDATA%\\Orion\\Crashlogs", folder, MAX_PATH))
        return;
    wchar_t base[MAX_PATH]{};
    if (ExpandEnvironmentStringsW(L"%LOCALAPPDATA%\\Orion", base, MAX_PATH))
        CreateDirectoryW(base, nullptr);
    CreateDirectoryW(folder, nullptr);
    swprintf_s(path, L"%s\\Veh_%lu.log", folder, GetCurrentProcessId());
    FILE* file = nullptr;
    if (_wfopen_s(&file, path, L"a") == 0 && file)
    {
        WriteCrashHeaderIfEmpty(file, "SherSploitt VEH Log");
        SYSTEMTIME t{};
        GetLocalTime(&t);
        fprintf(file, "\n==== %s at %02u:%02u:%02u.%03u tid=%lu ====\n", reason ? reason : "abort/terminate", t.wHour,
                t.wMinute, t.wSecond, t.wMilliseconds, GetCurrentThreadId());
        fclose(file);
    }
}

void TerminateHandler()
{
    WriteCrashNote("std::terminate");
    std::abort();
}

void AbortHandler(int)
{
    WriteCrashNote("SIGABRT");
}
} // namespace

void Initialize()
{
    std::set_terminate(TerminateHandler);
    std::signal(SIGABRT, AbortHandler);
    AddVectoredExceptionHandler(1, VehLogger);
    AddVectoredContinueHandler(1, ContinueHandler);
    SetUnhandledExceptionFilter(Handler);
}
} // namespace CrashHandler
