#include "core/runtime/orion_fls.hpp"

#include "core/runtime/orion_once.hpp"

namespace OrionFls
{
namespace
{
OrionOnce g_index_once;
DWORD g_index = FLS_OUT_OF_INDEXES;
#ifdef ORION_NATIVE_TEST
int g_failure_mask = 0;
#endif

void ThreadBlockCleanup(PVOID data)
{
    if (!data)
    {
        return;
    }
    ThreadBlock* block = static_cast<ThreadBlock*>(data);
    for (size_t i = 0; i < kSlotCount; ++i)
    {
        if (block->slots[i] && block->destroy[i])
        {
            block->destroy[i](block->slots[i]);
            block->slots[i] = nullptr;
            block->destroy[i] = nullptr;
        }
    }
    HeapFree(GetProcessHeap(), 0, block);
}

void WINAPI FlsCleanup(PVOID data)
{
    ThreadBlockCleanup(data);
}

bool EnsureIndex() noexcept
{
#ifdef ORION_NATIVE_TEST
    if (g_failure_mask & Testing::kFailIndex)
    {
        return false;
    }
#endif
    if (g_index == FLS_OUT_OF_INDEXES)
    {
        g_index_once.CallOnce(
            []
            {
                DWORD index = FlsAlloc(&FlsCleanup);
                if (index != FLS_OUT_OF_INDEXES)
                {
                    g_index = index;
                }
            });
    }
    return g_index != FLS_OUT_OF_INDEXES;
}
} // namespace

namespace Detail
{
ThreadBlock* GetOrCreateBlock() noexcept
{
    if (!EnsureIndex())
    {
        return nullptr;
    }
    ThreadBlock* block = static_cast<ThreadBlock*>(FlsGetValue(g_index));
    if (block)
    {
        return block;
    }
#ifdef ORION_NATIVE_TEST
    if (g_failure_mask & Testing::kFailBlock)
    {
        return nullptr;
    }
#endif
    block = static_cast<ThreadBlock*>(HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(ThreadBlock)));
    if (!block)
    {
        return nullptr;
    }
    if (!FlsSetValue(g_index, block))
    {
        HeapFree(GetProcessHeap(), 0, block);
        return nullptr;
    }
    return block;
}

void* GetSlot(Slot slot) noexcept
{
    if (!EnsureIndex())
    {
        return nullptr;
    }
    ThreadBlock* block = static_cast<ThreadBlock*>(FlsGetValue(g_index));
    if (!block)
    {
        return nullptr;
    }
    return block->slots[static_cast<size_t>(slot)];
}

bool InstallSlot(Slot slot, void* value, void (*destroy)(void*)) noexcept
{
    ThreadBlock* block = GetOrCreateBlock();
    if (!block)
    {
        return false;
    }
    size_t index = static_cast<size_t>(slot);
    if (block->slots[index])
    {
        return false;
    }
    block->slots[index] = value;
    block->destroy[index] = destroy;
    return true;
}

bool SlotFailureInjected() noexcept
{
#ifdef ORION_NATIVE_TEST
    return (g_failure_mask & Testing::kFailSlot) != 0;
#else
    return false;
#endif
}
} // namespace Detail

void* GetRaw(Slot slot) noexcept
{
    return Detail::GetSlot(slot);
}

bool IndexReady() noexcept
{
    return EnsureIndex();
}

#ifdef ORION_NATIVE_TEST
namespace Testing
{
void FailAllocations(int mask)
{
    g_failure_mask = mask;
}
void ClearFailures()
{
    g_failure_mask = 0;
}
} // namespace Testing
#endif
} // namespace OrionFls
