#pragma once
#include <Windows.h>

#include <cstddef>
#include <cstdint>
#include <new>
#include <type_traits>

namespace OrionFls
{
enum class Slot : uint32_t
{
    GraphicsComInitialized,
    GraphicsWicFactory,
    GraphicsPixels,
    HooksCachedRawIdentity,
    HookEngineBuiltinPcallDepth,
    SchedulerLastError,
    SchedulerInitializationPhase,
    SchedulerExecuteFaultSkipArmed,
    SignalsThreadCache,
    VersionGuardDescribe,
    RbxlClassCache,
    MiscSaveOptions,
    LuauiWindow,
    DisasmStringPreviewMax,
    RaknetPacketDispatch,
    HttplibSendMaskRng,
    HttplibFileExtensionRegex,
    HttplibProhibitedTrailers,
    HttplibBoundaryEngine,
    HttplibAuthParamRegex,
    HttplibWebsocketRng,
    HttplibQueryRegex,
    HttplibMethodsSet,
    HttplibHttpVersionRegex,
    HttplibVerifyCallback,
    HttplibMbedtlsVerifyCallback,
    HttplibMbedtlsLastError,
    HttplibMbedtlsPendingSni,
    HttplibMbedtlsErrorBuf,
    HttplibWolfsslLastError,
    HttplibWolfsslPendingSni,
    Count
};
static_assert(static_cast<uint32_t>(Slot::Count) == 31, "slot count");

constexpr size_t kSlotCount = static_cast<size_t>(Slot::Count);

struct ThreadBlock
{
    void* slots[kSlotCount];
    void (*destroy[kSlotCount])(void*);
};

namespace Detail
{
ThreadBlock* GetOrCreateBlock() noexcept;
void* GetSlot(Slot slot) noexcept;
bool InstallSlot(Slot slot, void* value, void (*destroy)(void*)) noexcept;
bool SlotFailureInjected() noexcept;
} // namespace Detail

void* GetRaw(Slot slot) noexcept;
bool IndexReady() noexcept;

template <class T, Slot S> T* Get() noexcept
{
    return static_cast<T*>(Detail::GetSlot(S));
}

template <class T> void DestroyThunk(void* ptr) noexcept
{
    if constexpr (!std::is_trivially_destructible_v<T>)
    {
        static_cast<T*>(ptr)->~T();
    }
    HeapFree(GetProcessHeap(), 0, ptr);
}

template <class T, Slot S, class Init> T* GetOrCreate(Init&& init) noexcept
{
    static_assert(static_cast<uint32_t>(S) < static_cast<uint32_t>(Slot::Count));
    if (void* existing = Detail::GetSlot(S))
    {
        return static_cast<T*>(existing);
    }
    if (!Detail::GetOrCreateBlock())
    {
        return nullptr;
    }
    if (void* existing = Detail::GetSlot(S))
    {
        return static_cast<T*>(existing);
    }
    if (Detail::SlotFailureInjected())
    {
        return nullptr;
    }
    try
    {
        T* value = new (std::nothrow) T(init());
        if (!value)
        {
            return nullptr;
        }
        void (*destroy)(void*) = nullptr;
        if constexpr (!std::is_trivially_destructible_v<T>)
        {
            destroy = &DestroyThunk<T>;
        }
        if (!Detail::InstallSlot(S, value, destroy))
        {
            DestroyThunk<T>(value);
            return nullptr;
        }
        return value;
    }
    catch (...)
    {
        return nullptr;
    }
}

template <class T, Slot S> T* GetOrCreate() noexcept
{
    return GetOrCreate<T, S>([] { return T(); });
}

#ifdef ORION_NATIVE_TEST
namespace Testing
{
constexpr int kFailIndex = 1;
constexpr int kFailBlock = 2;
constexpr int kFailSlot = 4;
void FailAllocations(int mask);
void ClearFailures();
} // namespace Testing
#endif
} // namespace OrionFls
