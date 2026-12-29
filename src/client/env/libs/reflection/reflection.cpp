#include "client/env/libs/reflection/reflection.hpp"

#include "client/env/env.hpp"
#include "client/env/hooks/hooks.hpp"
#include "core/diagnostics/log.hpp"
#include "core/globals.hpp"
#include "core/roblox/offsets/update.hpp"
#include "utils/utils.hpp"

#include <lgc.h>
#include <lmem.h>
#include <lobject.h>

#include <atomic>
#include <cmath>
#include <memory>
#include <mutex>
#include <string>

namespace Reflection
{
std::unordered_map<uintptr_t, std::unordered_map<uintptr_t, bool>> scriptable_overrides;
std::unordered_map<uintptr_t, std::unordered_map<std::string, CallbackRecord>> callback_values;
static lua_State* g_callbackLua = nullptr;

struct ClassPropertyCache
{
    std::unordered_map<std::string, uintptr_t> byName;
};

static std::mutex g_classPropertyCacheMutex;
static std::unordered_map<uintptr_t, std::shared_ptr<const ClassPropertyCache>> g_classPropertyCache;

static void clear_class_property_cache()
{
    std::lock_guard<std::mutex> lk(g_classPropertyCacheMutex);
    g_classPropertyCache.clear();
}

bool can_read(uintptr_t address, size_t size) noexcept
{
    if (address < 0x10000)
        return false;

    MEMORY_BASIC_INFORMATION mbi = {};
    if (VirtualQuery(reinterpret_cast<void*>(address), &mbi, sizeof(mbi)) == 0)
        return false;

    if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
        return false;

    uintptr_t regionEnd = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    return address + size >= address && address + size <= regionEnd;
}

uintptr_t seh_read_ptr(uintptr_t addr) noexcept
{
    __try
    {
        return *reinterpret_cast<uintptr_t*>(addr);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return 0;
    }
}
bool seh_write_u32(uintptr_t addr, uint32_t val) noexcept
{
    __try
    {
        *reinterpret_cast<uint32_t*>(addr) = val;
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}
uint32_t seh_read_u32(uintptr_t addr) noexcept
{
    __try
    {
        return *reinterpret_cast<uint32_t*>(addr);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return 0;
    }
}

template <typename T> static bool read_value(std::uintptr_t address, T& result)
{
    static_assert(std::is_trivially_copyable_v<T>);

    if (address < 0x10000)
        return false;

    // SEH-guarded direct read: x64 SEH has no cost on the non-faulting path,
    // unlike VirtualQuery which dominated property descriptor scans.
    __try
    {
        std::memcpy(&result, reinterpret_cast<const void*>(address), sizeof(T));
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

namespace Checker
{
static bool CheckPointer(uintptr_t Address)
{
    __try
    {
        if (Address < 0x10000)
        {
            return false;
        }

        MEMORY_BASIC_INFORMATION MemoryInfo = {};
        if (VirtualQuery(reinterpret_cast<LPCVOID>(Address), &MemoryInfo, sizeof(MemoryInfo)) == 0)
        {
            return false;
        }

        if (MemoryInfo.State != MEM_COMMIT)
        {
            return false;
        }

        if (MemoryInfo.Protect & (PAGE_GUARD | PAGE_NOACCESS))
        {
            return false;
        }

        return (MemoryInfo.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                                      PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}
} // namespace Checker

static const char* decode_interned_name(uintptr_t namePtr)
{
    if (namePtr < 0x10000)
        return nullptr;

    // 0.751 NameManager stores interned names in an MSVC std::string-like
    // object: 16-byte inline buffer (or heap pointer) at +0x0, size at +0x10
    // and capacity at +0x18. Short names keep their characters inline at
    // namePtr; longer names (e.g. AttributesSerialize) use the heap pointer.
    size_t size = 0;
    size_t capacity = 0;
    if (read_value(namePtr + 0x10, size) && read_value(namePtr + 0x18, capacity) && size > 0 && size < 4096 &&
        capacity >= size && capacity < 0x100000)
    {
        uintptr_t dataAddress = namePtr;
        if (capacity >= 16)
        {
            if (!read_value(namePtr, dataAddress) || dataAddress < 0x10000)
                dataAddress = 0;
        }

        if (dataAddress)
        {
            uint8_t first = 0;
            uint8_t terminator = 0;
            if (read_value(dataAddress, first) && read_value(dataAddress + size, terminator) && first >= 0x20 &&
                first <= 0x7E && terminator == '\0')
                return reinterpret_cast<const char*>(dataAddress);
        }
    }

    uint8_t direct = 0;
    if (read_value(namePtr, direct) && direct >= 0x20 && direct <= 0x7E)
        return reinterpret_cast<const char*>(namePtr);
    return nullptr;
}

const char* get_property_name(uintptr_t prop)
{
    if (prop < 0x10000)
        return nullptr;

    uintptr_t namePtr = 0;
    if (read_value(prop + 0x8, namePtr) && namePtr)
    {
        if (const char* name = decode_interned_name(namePtr))
            return name;
    }

    // Some descriptor layouts keep the name only at +0x68 (verified:
    // removing this source breaks real properties like Transparency in
    // debUNC, so it stays despite sharing the Instance::Name offset).
    if (read_value(prop + Offsets::Instance::Name, namePtr) && namePtr)
    {
        if (const char* name = decode_interned_name(namePtr))
            return name;
    }

    return nullptr;
}

static void collect_class_properties(std::uintptr_t classDescriptor, std::vector<uintptr_t>& props);

static void add_class_property_descriptor(ClassPropertyCache& cache, std::unordered_set<uintptr_t>& seen,
                                          uintptr_t descriptor)
{
    if (!descriptor || !seen.insert(descriptor).second)
        return;

    uint32_t flags = 0;
    if (!read_value(descriptor + Offsets::Instance::PropertyDescriptorBitFlags, flags))
        return;

    const char* name = get_property_name(descriptor);
    if (!name || !name[0])
        return;

    cache.byName.try_emplace(name, descriptor);
}

static void collect_class_descriptor_entries(std::uintptr_t classDescriptor, ClassPropertyCache& cache,
                                             std::unordered_set<uintptr_t>& seen)
{
    constexpr std::uintptr_t PropertyTableOffset = ClientOffsets::RobloxProperty::PropertyMapOffset + 0x20;
    constexpr std::uintptr_t BucketMaskOffset = ClientOffsets::MemberMap::Mask;
    constexpr std::uintptr_t PropertyEntrySize = 0x10;

    std::uintptr_t propertyTable = 0;
    std::uint32_t bucketMask = 0;
    if (read_value(classDescriptor + PropertyTableOffset, propertyTable) && propertyTable &&
        read_value(classDescriptor + BucketMaskOffset, bucketMask) && bucketMask != 0xFFFFFFFFu)
    {
        const std::uint32_t slots = bucketMask + 1;
        if (slots <= 8192)
        {
            for (std::uint32_t i = 0; i < slots; ++i)
            {
                std::uintptr_t descriptor = 0;
                if (read_value(propertyTable + static_cast<std::uintptr_t>(i) * PropertyEntrySize, descriptor))
                    add_class_property_descriptor(cache, seen, descriptor);
            }
        }
    }

    uintptr_t start = 0;
    uintptr_t end = 0;
    if (read_value(classDescriptor + 0x28, start) && read_value(classDescriptor + 0x30, end))
    {
        if (start && end && end >= start && (end - start) <= 4096 * sizeof(uintptr_t))
        {
            for (uintptr_t cur = start; cur < end; cur += sizeof(uintptr_t))
            {
                uintptr_t descriptor = 0;
                if (read_value(cur, descriptor))
                    add_class_property_descriptor(cache, seen, descriptor);
            }
        }
        else if (start)
        {
            for (uint32_t i = 0; i < 512; ++i)
            {
                uintptr_t descriptor = 0;
                if (!read_value(start + (i * 0x10), descriptor))
                    break;
                add_class_property_descriptor(cache, seen, descriptor);
            }
        }
    }

    if (read_value(classDescriptor + Offsets::Instance::Properties, start) &&
        read_value(classDescriptor + Offsets::Instance::Properties + 0x8, end))
    {
        if (start && end && end >= start && (end - start) <= 4096 * sizeof(uintptr_t))
        {
            for (uintptr_t cur = start; cur < end; cur += sizeof(uintptr_t))
            {
                uintptr_t descriptor = 0;
                if (read_value(cur, descriptor))
                    add_class_property_descriptor(cache, seen, descriptor);
            }
        }
    }
}

static std::shared_ptr<const ClassPropertyCache> build_class_property_cache(uintptr_t classDescriptor)
{
    auto cache = std::make_shared<ClassPropertyCache>();
    cache->byName.reserve(256);

    std::unordered_set<uintptr_t> visitedClasses;
    std::unordered_set<uintptr_t> seenDescriptors;
    uintptr_t super = classDescriptor;
    while (super && visitedClasses.insert(super).second)
    {
        collect_class_descriptor_entries(super, *cache, seenDescriptors);

        uintptr_t parent = 0;
        if (!read_value(super + 0x8, parent) || !parent || parent == super)
            break;
        super = parent;
    }

    return cache;
}

uintptr_t get_instance_prop_by_name(lua_State* L, uintptr_t instance, const char* propName)
{
    if (!instance || !propName || !propName[0])
        return 0;

    uintptr_t classDescriptor = 0;
    if (!read_value(instance + Offsets::Instance::ClassDescriptor, classDescriptor) || !classDescriptor)
        return 0;

    std::shared_ptr<const ClassPropertyCache> cache;
    {
        std::lock_guard<std::mutex> lk(g_classPropertyCacheMutex);
        auto it = g_classPropertyCache.find(classDescriptor);
        if (it != g_classPropertyCache.end())
        {
            cache = it->second;
        }
        else
        {
            cache = build_class_property_cache(classDescriptor);
            g_classPropertyCache.emplace(classDescriptor, cache);
        }
    }

    const auto found = cache->byName.find(std::string(propName));
    return found != cache->byName.end() ? found->second : 0;
}

static void collect_class_properties(std::uintptr_t classDescriptor, std::vector<uintptr_t>& props)
{
    constexpr std::uintptr_t PropertyTableOffset = ClientOffsets::RobloxProperty::PropertyMapOffset + 0x20;
    constexpr std::uintptr_t BucketMaskOffset = ClientOffsets::MemberMap::Mask;
    constexpr std::uintptr_t PropertyEntrySize = 0x10;

    std::uintptr_t propertyTable = 0;
    std::uint32_t bucketMask = 0;
    if (!read_value(classDescriptor + PropertyTableOffset, propertyTable) || !propertyTable)
        return;
    if (!read_value(classDescriptor + BucketMaskOffset, bucketMask) || bucketMask == 0xFFFFFFFFu)
        return;

    const std::uint32_t slots = bucketMask + 1;
    if (slots > 8192)
        return;

    for (std::uint32_t i = 0; i < slots; ++i)
    {
        std::uintptr_t descriptor = 0;
        if (!read_value(propertyTable + static_cast<std::uintptr_t>(i) * PropertyEntrySize, descriptor) || !descriptor)
            continue;
        if (can_read(descriptor + Offsets::Instance::PropertyDescriptorBitFlags, sizeof(uint32_t)) &&
            get_property_name(descriptor))
        {
            props.push_back(descriptor);
        }
    }
}

std::vector<uintptr_t> get_all_properties_for_instance(uintptr_t instance)
{
    std::vector<uintptr_t> props;

    if (!instance || !can_read(instance + Offsets::Instance::ClassDescriptor, sizeof(uintptr_t)))
        return props;

    uintptr_t classDescriptor = seh_read_ptr(instance + Offsets::Instance::ClassDescriptor);
    if (!classDescriptor)
        return props;

    collect_class_properties(classDescriptor, props);
    if (!props.empty())
        return props;

    uintptr_t super = classDescriptor;
    std::unordered_set<uintptr_t> visited;

    while (super && visited.find(super) == visited.end())
    {
        visited.insert(super);

        if (can_read(super + 0x28, sizeof(uintptr_t) * 2))
        {
            uintptr_t start = seh_read_ptr(super + 0x28);
            uintptr_t end = seh_read_ptr(super + 0x30);

            if (start && end && end >= start && (end - start) <= 4096 * sizeof(uintptr_t))
            {
                for (uintptr_t cur = start; cur < end; cur += sizeof(uintptr_t))
                {
                    uintptr_t prop = seh_read_ptr(cur);
                    if (prop && can_read(prop + Offsets::Instance::PropertyDescriptorBitFlags, sizeof(uint32_t)))
                    {
                        props.push_back(prop);
                    }
                }
            }
            else if (start)
            {
                for (uint32_t i = 0; i < 512; ++i)
                {
                    uintptr_t entry = start + (i * 0x10);
                    if (!can_read(entry, sizeof(uintptr_t)))
                        break;

                    uintptr_t prop = seh_read_ptr(entry);
                    if (prop && can_read(prop + Offsets::Instance::PropertyDescriptorBitFlags, sizeof(uint32_t)))
                    {
                        props.push_back(prop);
                    }
                }
            }
        }

        if (can_read(super + Offsets::Instance::Properties, sizeof(uintptr_t) * 2))
        {
            uintptr_t start = seh_read_ptr(super + Offsets::Instance::Properties);
            uintptr_t end = seh_read_ptr(super + Offsets::Instance::Properties + 0x8);

            if (start && end && end >= start && (end - start) <= 4096 * sizeof(uintptr_t))
            {
                for (uintptr_t cur = start; cur < end; cur += sizeof(uintptr_t))
                {
                    uintptr_t prop = seh_read_ptr(cur);
                    if (prop && can_read(prop + Offsets::Instance::PropertyDescriptorBitFlags, sizeof(uint32_t)))
                    {
                        props.push_back(prop);
                    }
                }
            }
        }

        if (!can_read(super + 0x8, sizeof(uintptr_t)))
            break;
        uintptr_t parent = seh_read_ptr(super + 0x8);
        if (!parent || parent == super)
            break;
        super = parent;
    }

    return props;
}

void ResetLibraryState()
{
    scriptable_overrides.clear();
    clear_class_property_cache();
    // Only release refs while the owning Lua state is still the live one. On
    // a DataModel reset the old state may already be freed; touching it here
    // would be a use-after-free.
    const bool callbackStateAlive =
        g_callbackLua && (g_callbackLua == Shared::ExploitThread || g_callbackLua == Shared::RobloxState);
    if (callbackStateAlive)
    {
        for (auto& instanceEntry : callback_values)
        {
            for (auto& propertyEntry : instanceEntry.second)
            {
                CallbackRecord& record = propertyEntry.second;
                if (record.FunctionRef > LUA_REFNIL)
                    lua_unref(g_callbackLua, record.FunctionRef);
                if (record.ThreadRef > LUA_REFNIL)
                    lua_unref(g_callbackLua, record.ThreadRef);
            }
        }
    }
    callback_values.clear();
    g_callbackLua = nullptr;
}

void TrackCallbackValue(lua_State* L, int instanceIndex, int propertyIndex, int valueIndex)
{
    if (!L || !lua_isuserdata(L, instanceIndex) || !lua_isstring(L, propertyIndex) || !lua_isfunction(L, valueIndex))
        return;

    uintptr_t instance = 0;
    void* userdata = lua_touserdata(L, instanceIndex);
    if (!userdata || !can_read(reinterpret_cast<uintptr_t>(userdata)) ||
        !(instance = *reinterpret_cast<uintptr_t*>(userdata)))
        return;

    const char* property = lua_tostring(L, propertyIndex);
    if (!property || !property[0])
        return;

    lua_pushvalue(L, valueIndex);
    const int functionRef = lua_ref(L, -1);
    lua_pop(L, 1);
    lua_pushthread(L);
    const int threadRef = lua_ref(L, -1);
    lua_pop(L, 1);
    g_callbackLua = L;
    auto& instanceMap = callback_values[instance];
    auto existing = instanceMap.find(property);
    if (existing != instanceMap.end())
    {
        if (existing->second.FunctionRef > LUA_REFNIL)
            lua_unref(L, existing->second.FunctionRef);
        if (existing->second.ThreadRef > LUA_REFNIL)
            lua_unref(L, existing->second.ThreadRef);
    }
    instanceMap[property] = {functionRef, Shared::StateGeneration.load(), threadRef};
}

void ClearTrackedCallback(lua_State* L, int instanceIndex, int propertyIndex)
{
    if (!L || !lua_isuserdata(L, instanceIndex) || !lua_isstring(L, propertyIndex))
        return;

    uintptr_t instance = 0;
    void* userdata = lua_touserdata(L, instanceIndex);
    if (!userdata || !can_read(reinterpret_cast<uintptr_t>(userdata)) ||
        !(instance = *reinterpret_cast<uintptr_t*>(userdata)))
        return;

    const char* property = lua_tostring(L, propertyIndex);
    if (!property || !property[0])
        return;

    auto instanceIt = callback_values.find(instance);
    if (instanceIt == callback_values.end())
        return;
    auto propIt = instanceIt->second.find(property);
    if (propIt == instanceIt->second.end())
        return;
    if (propIt->second.FunctionRef > LUA_REFNIL)
        lua_unref(L, propIt->second.FunctionRef);
    if (propIt->second.ThreadRef > LUA_REFNIL)
        lua_unref(L, propIt->second.ThreadRef);
    instanceIt->second.erase(propIt);
    if (instanceIt->second.empty())
        callback_values.erase(instanceIt);
}

bool resolve_property(lua_State* L, std::uintptr_t& out_instance, std::uintptr_t& out_prop)
{
    constexpr std::uintptr_t ClassDescriptorOffset = 0x18;
    constexpr std::uintptr_t PropertyMapOffset = ClientOffsets::RobloxProperty::PropertyMapOffset;
    // 0.750 property map layout (verified in GetProperty at 0x1D8CEB0):
    //   +0x08 mask, +0x0C bucket shift, +0x18 bucket indices, +0x20 property table
    constexpr std::uintptr_t BucketIndicesOffset = PropertyMapOffset + 0x18;
    constexpr std::uintptr_t PropertyTableOffset = PropertyMapOffset + 0x20;
    constexpr std::uintptr_t BucketMaskOffset = ClientOffsets::MemberMap::Mask;
    constexpr std::uintptr_t PropertyEntrySize = 0x10;

    out_instance = 0;
    out_prop = 0;

    if (!lua_isuserdata(L, 1))
        return false;

    void* userdata = lua_touserdata(L, 1);
    if (!userdata || !can_read(reinterpret_cast<std::uintptr_t>(userdata), sizeof(std::uintptr_t)))
        return false;

    if (!read_value(reinterpret_cast<std::uintptr_t>(userdata), out_instance) || !out_instance)
        return false;

    const char* propertyName = lua_tostring(L, 2);
    if (!propertyName || propertyName[0] == '\0')
        return false;

    std::uintptr_t classDescriptor = 0;
    if (read_value(out_instance + ClassDescriptorOffset, classDescriptor) && classDescriptor)
    {
        __try
        {
            std::uintptr_t nameKey = Roblox::InternName(propertyName);
            if (nameKey)
            {
                // Guard the client's hash probe: on a garbage/corrupt property
                // map the open-addressing probe can spin forever (observed as a
                // hard freeze). Only call it when the map looks sane.
                uint32_t mapMask = 0, mapShift = 0;
                uintptr_t mapIndices = 0, mapTable = 0;
                const bool mapSane = read_value(classDescriptor + BucketMaskOffset, mapMask) &&
                                     mapMask != 0xFFFFFFFFu && mapMask < 0x4000 &&
                                     read_value(classDescriptor + PropertyMapOffset + 0xC, mapShift) &&
                                     mapShift <= 16 && read_value(classDescriptor + BucketIndicesOffset, mapIndices) &&
                                     mapIndices && can_read(mapIndices, sizeof(uint32_t)) &&
                                     read_value(classDescriptor + PropertyTableOffset, mapTable) && mapTable &&
                                     can_read(mapTable, PropertyEntrySize);

                if (mapSane)
                {
                    LookupResult lookup{};
                    Roblox::FindBucket(classDescriptor + PropertyMapOffset, &lookup, &nameKey, 0);
                    if (!lookup.missing)
                    {
                        std::uintptr_t bucketIndices = 0;
                        std::uintptr_t propertyTable = 0;
                        std::uint32_t bucketMask = 0;

                        if (read_value(classDescriptor + BucketIndicesOffset, bucketIndices) && bucketIndices &&
                            read_value(classDescriptor + PropertyTableOffset, propertyTable) && propertyTable &&
                            read_value(classDescriptor + BucketMaskOffset, bucketMask))
                        {
                            // FindBucket's index is not bounded by mapMask
                            // (the engine wraps it), so bounding it here
                            // rejects real properties such as Part.size_xml.
                            std::uint32_t mappedIndex = 0;
                            if (read_value(bucketIndices +
                                               static_cast<std::uintptr_t>(lookup.index) * sizeof(std::uint32_t),
                                           mappedIndex))
                            {
                                const std::uint32_t propertyIndex = bucketMask & mappedIndex;
                                const std::uintptr_t entry =
                                    propertyTable + static_cast<std::uintptr_t>(propertyIndex) * PropertyEntrySize;

                                std::uintptr_t propertyDescriptor = 0;
                                if (read_value(entry, propertyDescriptor) && propertyDescriptor &&
                                    can_read(propertyDescriptor + Offsets::Instance::PropertyDescriptorBitFlags,
                                             sizeof(uint32_t)))
                                {
                                    const char* resolvedName = get_property_name(propertyDescriptor);
                                    if (resolvedName && std::strcmp(resolvedName, propertyName) == 0)
                                    {
                                        out_prop = propertyDescriptor;
                                        return true;
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
        }
    }

    out_prop = get_instance_prop_by_name(L, out_instance, propertyName);
    return (out_prop != 0);
}

bool read_scriptable_flag(uintptr_t prop) noexcept
{
    if (!can_read(prop + Offsets::Instance::PropertyDescriptorBitFlags, sizeof(uint32_t)))
        return false;

    return (seh_read_u32(prop + Offsets::Instance::PropertyDescriptorBitFlags) & 0x10) != 0;
}

void write_scriptable_flag(uintptr_t prop, bool state) noexcept
{
    if (!can_read(prop + Offsets::Instance::PropertyDescriptorBitFlags, sizeof(uint32_t)))
        return;

    uint32_t flags = seh_read_u32(prop + Offsets::Instance::PropertyDescriptorBitFlags);
    seh_write_u32(prop + Offsets::Instance::PropertyDescriptorBitFlags, (flags & ~0x10u) | (state ? 0x10u : 0));
}

static int scriptable_overrides_table(lua_State* L)
{
    lua_pushlightuserdata(L, reinterpret_cast<void*>(&scriptable_overrides_table));
    lua_rawget(L, LUA_REGISTRYINDEX);
    if (lua_istable(L, -1))
        return 1;
    lua_pop(L, 1);

    lua_newtable(L);
    lua_newtable(L);
    lua_pushstring(L, "k");
    lua_setfield(L, -2, "__mode");
    lua_setmetatable(L, -2);

    lua_pushlightuserdata(L, reinterpret_cast<void*>(&scriptable_overrides_table));
    lua_pushvalue(L, -2);
    lua_rawset(L, LUA_REGISTRYINDEX);
    return 1;
}

static bool fetch_scriptable_override(lua_State* L, int idx, const char* name, bool& out)
{
    if (!L || !lua_isuserdata(L, idx) || !name || !name[0])
        return false;
    const int top = lua_gettop(L);
    scriptable_overrides_table(L);
    const int tbl = lua_gettop(L);
    lua_pushvalue(L, idx);
    lua_rawget(L, tbl);

    bool found = false;
    if (lua_istable(L, -1))
    {
        lua_pushstring(L, name);
        lua_rawget(L, -2);
        if (lua_type(L, -1) == LUA_TBOOLEAN)
        {
            out = lua_toboolean(L, -1) != 0;
            found = true;
        }
        lua_pop(L, 1);
    }

    lua_settop(L, top);
    return found;
}

static void store_scriptable_override(lua_State* L, int idx, const char* name, bool value)
{
    if (!L || !lua_isuserdata(L, idx) || !name || !name[0])
        return;
    const int top = lua_gettop(L);
    scriptable_overrides_table(L);
    const int tbl = lua_gettop(L);
    lua_pushvalue(L, idx);
    lua_rawget(L, tbl);
    if (!lua_istable(L, -1))
    {
        lua_pop(L, 1);
        lua_newtable(L);
        lua_pushvalue(L, idx);
        lua_pushvalue(L, -2);
        lua_rawset(L, tbl);
    }
    lua_pushboolean(L, value ? 1 : 0);
    lua_setfield(L, -2, name);
    lua_settop(L, top);
}

static bool is_string_like_property_type(uintptr_t prop, int propType);

ScopedScriptable::ScopedScriptable(lua_State* L, int udIndex, const char* propName) noexcept
{
    if (!L || !lua_isuserdata(L, udIndex) || !propName || !propName[0])
        return;

    bool enabled = false;
    if (!fetch_scriptable_override(L, udIndex, propName, enabled))
        return;

    if (lua_objlen(L, udIndex) < sizeof(uintptr_t))
        return;
    const uintptr_t fastInst = seh_read_ptr(reinterpret_cast<uintptr_t>(lua_touserdata(L, udIndex)));
    if (!fastInst)
        return;

    const uintptr_t prop = get_instance_prop_by_name(L, fastInst, propName);
    if (!prop)
        return;

    const uintptr_t flagsAddr = prop + Offsets::Instance::PropertyDescriptorBitFlags;
    if (!can_read(flagsAddr, sizeof(uint32_t)))
        return;

    const uint32_t flags = seh_read_u32(flagsAddr);
    const uint32_t wanted = enabled ? (flags | 0x10u) : (flags & ~0x10u);
    if (wanted == flags)
        return;

    if (!seh_write_u32(flagsAddr, wanted))
        return;

    Descriptor = prop;
    OriginalFlags = flags;
    Applied = true;

    if (enabled)
    {
        constexpr int BinaryStringType = 30;
        constexpr int SharedStringType = 63;
        constexpr int StringType = 6;
        const uintptr_t typeDescriptor = seh_read_ptr(prop + ClientOffsets::Property::TypeInfo);
        if (typeDescriptor && Checker::CheckPointer(typeDescriptor))
        {
            const uintptr_t typeAddr = typeDescriptor + ClientOffsets::TypeInfo::TypeNum;
            int origType = -1;
            if (read_value(typeAddr, origType) && (origType == BinaryStringType || origType == SharedStringType ||
                                                   is_string_like_property_type(prop, origType)))
            {
                __try
                {
                    *reinterpret_cast<int*>(typeAddr) = StringType;
                    TypeAddress = typeAddr;
                    OriginalType = origType;
                    TypeChanged = true;
                }
                __except (EXCEPTION_EXECUTE_HANDLER)
                {
                }
            }
        }
    }
}

ScopedScriptable::~ScopedScriptable() noexcept
{
    if (TypeChanged && TypeAddress)
    {
        __try
        {
            *reinterpret_cast<int*>(TypeAddress) = OriginalType;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
        }
    }
    if (Applied)
        seh_write_u32(Descriptor + Offsets::Instance::PropertyDescriptorBitFlags, OriginalFlags);
}

bool try_push_overridden_property(lua_State* L, int udIndex, const char* propName)
{
    if (!L || !lua_isuserdata(L, udIndex) || !propName || !propName[0])
        return false;

    bool enabled = false;
    if (!fetch_scriptable_override(L, udIndex, propName, enabled) || !enabled)
        return false;

    if (lua_objlen(L, udIndex) < sizeof(uintptr_t))
        return false;
    const uintptr_t inst = seh_read_ptr(reinterpret_cast<uintptr_t>(lua_touserdata(L, udIndex)));
    if (!inst)
        return false;

    const uintptr_t prop = get_instance_prop_by_name(L, inst, propName);
    if (!prop)
        return false;

    const int propType = get_property_type(prop);
    if (propType == 30 || propType == 63)
        return push_property_value_direct(L, inst, prop);

    return false;
}

int get_property_type(uintptr_t prop)
{
    uintptr_t ttype = seh_read_ptr(prop + ClientOffsets::Property::TypeInfo);
    if (!ttype || !Checker::CheckPointer(ttype))
        return -1;
    int type = -1;
    read_value(ttype + ClientOffsets::TypeInfo::TypeNum, type);
    return type;
}

namespace
{
struct MainImageRange
{
    uintptr_t base = 0;
    uintptr_t end = 0;
};

// Main executable range from its own PE header (SizeOfImage), cached once.
// Avoids a Psapi dependency: GetModuleHandleW is in kernel32, already linked.
const MainImageRange& main_image_range()
{
    static const MainImageRange range = []() -> MainImageRange
    {
        HMODULE module = GetModuleHandleW(nullptr);
        if (!module)
            return {};
        const uintptr_t base = reinterpret_cast<uintptr_t>(module);
        IMAGE_DOS_HEADER dos{};
        if (!read_value(base, dos) || dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew <= 0 ||
            dos.e_lfanew > 0x100000)
            return {};
        IMAGE_NT_HEADERS64 nt{};
        if (!read_value(base + static_cast<uintptr_t>(dos.e_lfanew), nt) || nt.Signature != IMAGE_NT_SIGNATURE ||
            nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC || nt.OptionalHeader.SizeOfImage == 0)
            return {};
        return {base, base + nt.OptionalHeader.SizeOfImage};
    }();
    return range;
}

bool address_in_main_image(uintptr_t addr) noexcept
{
    const MainImageRange& range = main_image_range();
    return range.base != 0 && addr >= range.base && addr < range.end;
}
} // namespace

uintptr_t get_property_getter(uintptr_t prop)
{
    uintptr_t get_set_impl = seh_read_ptr(prop + ClientOffsets::Property::GetSet);
    if (!get_set_impl || !Checker::CheckPointer(get_set_impl))
        return 0;

    uintptr_t get_set_vft = seh_read_ptr(get_set_impl);
    if (!get_set_vft || !Checker::CheckPointer(get_set_vft))
        return 0;

    const uintptr_t getter_addr = seh_read_ptr(get_set_vft + ClientOffsets::Property::GetSetVftGetter);
    if (!getter_addr)
        return 0;
    return getter_addr;
}

uintptr_t get_property_setter(uintptr_t prop)
{
    uintptr_t get_set_impl = seh_read_ptr(prop + ClientOffsets::Property::GetSet);
    if (!get_set_impl || !Checker::CheckPointer(get_set_impl))
        return 0;

    uintptr_t get_set_vft = seh_read_ptr(get_set_impl);
    if (!get_set_vft || !Checker::CheckPointer(get_set_vft))
        return 0;

    return seh_read_ptr(get_set_vft + ClientOffsets::Property::GetSetVftSetter);
}

int protected_getfield(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TUSERDATA);
    const char* property = luaL_checkstring(L, 2);
    lua_getfield(L, 1, property);
    return 1;
}

int protected_setfield(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TUSERDATA);
    const char* property = luaL_checkstring(L, 2);
    lua_pushvalue(L, 3);
    lua_setfield(L, 1, property);
    return 0;
}

bool set_property_value(lua_State* L, int instanceIndex, int propertyIndex, int valueIndex)
{
    instanceIndex = lua_absindex(L, instanceIndex);
    propertyIndex = lua_absindex(L, propertyIndex);
    valueIndex = lua_absindex(L, valueIndex);
    const int top = lua_gettop(L);

    lua_pushcfunction(L, protected_setfield, ("sethiddenproperty_set"));
    lua_pushvalue(L, instanceIndex);
    lua_pushvalue(L, propertyIndex);
    lua_pushvalue(L, valueIndex);

    if (lua_pcall(L, 3, 0, 0) != LUA_OK)
    {
        lua_settop(L, top);
        return false;
    }

    lua_settop(L, top);
    return true;
}

struct RawRbxString
{
    union
    {
        char buf[16];
        char* ptr;
    };
    size_t size;
    size_t cap;
};

static void free_rbx_string(RawRbxString& raw) noexcept
{
    if (raw.cap < 16 || !raw.ptr)
        return;

    void* allocPtr = raw.ptr;
    const size_t bytes = raw.cap + 1;
    if (bytes >= 0x1000)
    {
        uintptr_t basePtr = 0;
        if (!read_value(reinterpret_cast<uintptr_t>(raw.ptr) - sizeof(uintptr_t), basePtr) || !basePtr)
            return;
        allocPtr = reinterpret_cast<void*>(basePtr);
    }

    using DeleteFn = void(__fastcall*)(void*);
    __try
    {
        reinterpret_cast<DeleteFn>(ClientOffsets::RobloxProperty::OperatorDelete)(allocPtr);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
}

bool call_string_getter_seh(uintptr_t getter_addr, void* getset, void* inst, std::string* output)
{
    using Fn = void(__fastcall*)(void*, void*, void*);
    if (!output)
        return false;

    output->clear();
    RawRbxString raw{};
    raw.cap = 15;

    __try
    {
        reinterpret_cast<Fn>(getter_addr)(getset, &raw, inst);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }

    constexpr size_t MaximumLength = 64ull * 1024ull * 1024ull;
    bool ok = false;
    if (raw.size <= MaximumLength && raw.cap >= raw.size)
    {
        if (raw.size == 0)
        {
            ok = true;
        }
        else
        {
            const char* data = (raw.cap >= 16) ? raw.ptr : raw.buf;
            if (data && can_read(reinterpret_cast<uintptr_t>(data), raw.size))
            {
                output->assign(data, raw.size);
                ok = true;
            }
        }
    }

    free_rbx_string(raw);
    return ok;
}

bool call_content_getter_seh(uintptr_t getterAddress, void* getset, void* instance, std::string& out)
{
    using GetterFn = void(__fastcall*)(void*, uintptr_t*, void*);

    out.clear();
    uintptr_t sharedStringBuf[4] = {};

    __try
    {
        reinterpret_cast<GetterFn>(getterAddress)(getset, sharedStringBuf, instance);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }

    uintptr_t sharedString = sharedStringBuf[0];

    if (!sharedString || !Checker::CheckPointer(sharedString))
        return false;

    constexpr size_t MaximumLength = 64ull * 1024ull * 1024ull;
    size_t length = 0;
    size_t capacity = 0;

    if (!read_value(sharedString + 0x28, length) || !read_value(sharedString + 0x30, capacity))
        return false;

    if (length > MaximumLength)
        return false;

    if (length == 0)
        return true;

    uintptr_t dataAddress = sharedString + 0x18;
    if (capacity > 0xF)
    {
        if (!read_value(sharedString + 0x18, dataAddress) || !dataAddress)
            return false;
    }

    if (dataAddress > UINTPTR_MAX - (length - 1) || !can_read(dataAddress, length))
        return false;

    out.assign(reinterpret_cast<const char*>(dataAddress), length);
    return true;
}

bool push_property_value_direct_impl(lua_State* L, void* getset, void* inst, uintptr_t getter_addr, int prop_type)
{
    __try
    {
        switch (prop_type)
        {
        case 1:
        {
            using Fn = bool(__fastcall*)(void*, void*);
            lua_pushboolean(L, reinterpret_cast<Fn>(getter_addr)(getset, inst) ? 1 : 0);
            return true;
        }
        case 2:
        {
            using Fn = int(__fastcall*)(void*, void*);
            lua_pushinteger(L, reinterpret_cast<Fn>(getter_addr)(getset, inst));
            return true;
        }
        case 4:
        {
            using Fn = float(__fastcall*)(void*, void*);
            lua_pushnumber(L, reinterpret_cast<Fn>(getter_addr)(getset, inst));
            return true;
        }
        case 5:
        {
            using Fn = double(__fastcall*)(void*, void*);
            lua_pushnumber(L, reinterpret_cast<Fn>(getter_addr)(getset, inst));
            return true;
        }
        case 29:
        {
            using Fn = void(__fastcall*)(void*, void*, void*);
            uint64_t tmp[4] = {};
            reinterpret_cast<Fn>(getter_addr)(getset, tmp, inst);
            lua_pushinteger(L, static_cast<int>(static_cast<uint32_t>(tmp[0])));
            return true;
        }
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
    return false;
}

static bool call_color3uint8_getter_seh(uintptr_t getter_addr, void* getset, void* inst, uint8_t rgb[4]) noexcept
{
    using Fn = void(__fastcall*)(void*, void*, void*);
    __try
    {
        reinterpret_cast<Fn>(getter_addr)(getset, rgb, inst);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

static bool call_system_address_getter_seh(uintptr_t getter_addr, void* getset, void* inst, uint64_t out[8]) noexcept
{
    __try
    {
        using Fn = void(__fastcall*)(void*, void*, void*);
        reinterpret_cast<Fn>(getter_addr)(getset, out, inst);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

static bool call_vector3_getter_seh(uintptr_t getter_addr, void* getset, void* inst, float out[4]) noexcept
{
    __try
    {
        using Fn = void(__fastcall*)(void*, void*, void*);
        reinterpret_cast<Fn>(getter_addr)(getset, out, inst);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

static std::string get_property_type_name_lower(uintptr_t prop)
{
    const uintptr_t typeInfo = seh_read_ptr(prop + ClientOffsets::Property::TypeInfo);
    if (!typeInfo || !Checker::CheckPointer(typeInfo))
        return {};
    const uintptr_t namePtr = seh_read_ptr(typeInfo + ClientOffsets::TypeInfo::Name);
    const char* src = nullptr;
    if (namePtr && can_read(namePtr, 1))
        src = reinterpret_cast<const char*>(namePtr);
    else if (can_read(typeInfo + ClientOffsets::TypeInfo::Name, 1))
        src = reinterpret_cast<const char*>(typeInfo + ClientOffsets::TypeInfo::Name);
    if (!src)
        return {};
    char buf[64] = {};
    size_t len = 0;
    for (; len + 1 < sizeof(buf); ++len)
    {
        const char c = src[len];
        if (c == 0)
            break;
        if (c < 0x20 || c > 0x7E)
            return {};
        buf[len] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    }
    if (len == 0)
        return {};
    return std::string(buf, len);
}

static bool is_string_like_property_type(uintptr_t prop, int propType)
{
    if (propType == 6 || propType == 30 || propType == 63)
        return true;
    const std::string typeName = get_property_type_name_lower(prop);
    return typeName == "string" || typeName == "binarystring" || typeName == "sharedstring" || typeName == "content" ||
           typeName == "contentid" || typeName == "protectedstring";
}

static bool push_vector3_lua(lua_State* L, float x, float y, float z)
{
    lua_getglobal(L, ("Vector3"));
    if (!lua_istable(L, -1) && !lua_isuserdata(L, -1))
    {
        lua_pop(L, 1);
        lua_newtable(L);
        lua_pushnumber(L, x);
        lua_setfield(L, -2, ("X"));
        lua_pushnumber(L, y);
        lua_setfield(L, -2, ("Y"));
        lua_pushnumber(L, z);
        lua_setfield(L, -2, ("Z"));
        return true;
    }
    lua_getfield(L, -1, ("new"));
    lua_remove(L, -2);
    lua_pushnumber(L, x);
    lua_pushnumber(L, y);
    lua_pushnumber(L, z);
    if (lua_pcall(L, 3, 1, 0) != LUA_OK)
    {
        lua_pop(L, 1);
        return false;
    }
    return true;
}

bool push_property_value_direct(lua_State* L, uintptr_t instance, uintptr_t prop_desc)
{
    uintptr_t getter_addr = get_property_getter(prop_desc);
    if (!getter_addr)
        return false;

    int prop_type = get_property_type(prop_desc);
    if (prop_type < 0)
        return false;

    uintptr_t get_set_impl = seh_read_ptr(prop_desc + ClientOffsets::Property::GetSet);
    if (!get_set_impl || !Checker::CheckPointer(get_set_impl))
        return false;

    void* getset = reinterpret_cast<void*>(get_set_impl);
    void* inst = reinterpret_cast<void*>(instance);

    const std::string typeName = get_property_type_name_lower(prop_desc);

    // String, BinaryString, SharedString and Content/ContentId all carry the
    // same native string storage; preserve embedded NUL bytes instead of
    // relying on the scriptable flag or on the numeric type id alone.
    if (typeName == "content" || typeName == "contentid" || typeName == "sharedstring" || prop_type == 63)
    {
        std::string strResult;
        if (!call_content_getter_seh(getter_addr, getset, inst, strResult))
            return false;
        lua_pushlstring(L, strResult.data(), strResult.size());
        return true;
    }
    if (typeName == "binarystring" && prop_type == 30)
    {
        // Some binarystring descriptors (e.g. Fire.ValuesAndTimes) are
        // serialization-only and are not valid members of the instance. The
        // raw getter throws for them, and that throw commits tens of GB of
        // process memory in Roblox before unwinding. Let the normal protected
        // getter reject them instead.
        return false;
    }
    if (typeName == "string" || typeName == "binarystring" || typeName == "protectedstring" || prop_type == 6 ||
        prop_type == 30)
    {
        std::string str_result;
        if (!call_string_getter_seh(getter_addr, getset, inst, &str_result))
            return false;
        lua_pushlstring(L, str_result.c_str(), str_result.size());
        return true;
    }

    if (typeName == "systemaddress")
    {
        uint64_t tmp[8] = {};
        if (!call_system_address_getter_seh(getter_addr, getset, inst, tmp))
            return false;
        lua_pushinteger(L, static_cast<lua_Integer>(tmp[0]));
        return true;
    }

    if (typeName == "vector3")
    {
        float tmp[4] = {};
        if (!call_vector3_getter_seh(getter_addr, getset, inst, tmp))
            return false;
        if (!std::isfinite(tmp[0]) || !std::isfinite(tmp[1]) || !std::isfinite(tmp[2]))
            return false;
        return push_vector3_lua(L, tmp[0], tmp[1], tmp[2]);
    }

    if (prop_type == 18)
    {
        uint8_t rgb[4] = {};
        if (!call_color3uint8_getter_seh(getter_addr, getset, inst, rgb))
            return false;

        lua_getglobal(L, ("Color3"));
        lua_getfield(L, -1, ("fromRGB"));
        lua_pushinteger(L, rgb[0]);
        lua_pushinteger(L, rgb[1]);
        lua_pushinteger(L, rgb[2]);
        if (lua_pcall(L, 3, 1, 0) != LUA_OK)
        {
            lua_pop(L, 2);
            return false;
        }
        lua_remove(L, -2);
        return true;
    }

    return push_property_value_direct_impl(L, getset, inst, getter_addr, prop_type);
}

static bool is_property_readable(lua_State* L, int idx, const char* name)
{
    const int top = lua_gettop(L);
    lua_pushcfunction(L, protected_getfield, ("isscriptable_check"));
    lua_pushvalue(L, idx);
    lua_pushstring(L, name);
    const int status = lua_pcall(L, 2, 1, 0);
    const bool readable = status == LUA_OK && !lua_isnil(L, -1);
    lua_settop(L, top);
    return readable;
}

// Reads the ClassDescriptor name of a Roblox Object (Instance or non-Instance
// Object such as EditableImage). Used to tell real Objects apart from other
// userdata (signals, connections, EnumItems, executor objects, ...).
static bool read_object_class_name(uintptr_t instance, char* out, size_t outSize) noexcept
{
    if (!instance || !out || outSize < 2 || !can_read(instance + Offsets::Instance::ClassDescriptor, sizeof(uintptr_t)))
        return false;

    const uintptr_t classDescriptor = seh_read_ptr(instance + Offsets::Instance::ClassDescriptor);
    if (!classDescriptor || !can_read(classDescriptor + Offsets::Instance::ClassName, sizeof(uintptr_t)))
        return false;

    auto tryReadStdString = [&](uintptr_t strAddr) -> bool
    {
        if (!strAddr || !can_read(strAddr + 0x10, sizeof(size_t) * 2))
            return false;
        __try
        {
            const size_t length = *reinterpret_cast<const size_t*>(strAddr + 0x10);
            const size_t capacity = *reinterpret_cast<const size_t*>(strAddr + 0x18);
            if (length == 0 || length >= outSize || capacity < length || capacity > 0x100000)
                return false;
            const uintptr_t dataAddr = (capacity >= 16) ? *reinterpret_cast<const uintptr_t*>(strAddr) : strAddr;
            if (!can_read(dataAddr, length))
                return false;
            memcpy(out, reinterpret_cast<const void*>(dataAddr), length);
            out[length] = '\0';
            return out[0] != '\0';
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
        }
        return false;
    };

    const uintptr_t namePtr = seh_read_ptr(classDescriptor + Offsets::Instance::ClassName);
    if (tryReadStdString(namePtr) || tryReadStdString(classDescriptor + Offsets::Instance::ClassName))
        return true;

    // Fallback to the interned-name reader used for property descriptors.
    if (const char* name = decode_interned_name(namePtr))
    {
        const size_t len = std::strlen(name);
        if (len > 0 && len < outSize)
        {
            std::memcpy(out, name, len + 1);
            return true;
        }
    }
    return false;
}

bool get_object_class_name(lua_State* L, int idx, std::string& out)
{
    out.clear();
    if (!L || !lua_isuserdata(L, idx) || lua_objlen(L, idx) < sizeof(uintptr_t))
        return false;
    void* userdata = lua_touserdata(L, idx);
    if (!userdata || !can_read(reinterpret_cast<uintptr_t>(userdata), sizeof(uintptr_t)))
        return false;
    uintptr_t instance = 0;
    if (!read_value(reinterpret_cast<uintptr_t>(userdata), instance) || !instance)
        return false;
    char className[128]{};
    if (!read_object_class_name(instance, className, sizeof(className)))
        return false;
    out = className;
    return true;
}

static bool is_roblox_object(lua_State* L, int idx, uintptr_t& outInstance)
{
    outInstance = 0;
    if (!lua_isuserdata(L, idx) || lua_objlen(L, idx) < sizeof(uintptr_t))
        return false;

    void* userdata = lua_touserdata(L, idx);
    if (!userdata || !can_read(reinterpret_cast<uintptr_t>(userdata), sizeof(uintptr_t)))
        return false;

    uintptr_t instance = 0;
    if (!read_value(reinterpret_cast<uintptr_t>(userdata), instance) || !instance)
        return false;

    char className[128]{};
    if (!read_object_class_name(instance, className, sizeof(className)))
        return false;

    if (className[0] < 'A' || className[0] > 'Z')
        return false;
    for (size_t i = 1; className[i]; ++i)
    {
        const char c = className[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'))
            return false;
    }

    // Instances report the generic "Instance" metatable type; non-Instance
    // Roblox Objects (e.g. EditableImage) report "Object".
    const char* typeName = luaL_typename(L, idx);
    if (typeName && std::strcmp(typeName, ("Instance")) != 0 && std::strcmp(typeName, ("Object")) != 0 &&
        std::strcmp(typeName, className) != 0)
        return false;

    outInstance = instance;
    return true;
}

int isscriptable(lua_State* L)
{
    const char* prop_name = luaL_checkstring(L, 2);

    uintptr_t inst = 0;
    if (!is_roblox_object(L, 1, inst))
    {
        // Never report a non-Object as readable.
        lua_pushboolean(L, false);
        return 1;
    }

    // Reading through the normal path also respects setscriptable overrides
    // installed on the extra-index hook.
    if (is_property_readable(L, 1, prop_name))
    {
        lua_pushboolean(L, true);
        return 1;
    }
    uintptr_t resolvedInstance = 0, prop = 0;
    if (!resolve_property(L, resolvedInstance, prop) || !prop)
    {
        // Unknown property: report false instead of raising. A C++ exception
        // thrown from our VM is not caught by the client's pcall and crashes.
        lua_pushboolean(L, false);
        return 1;
    }

    lua_pushboolean(L, read_scriptable_flag(prop) ? 1 : 0);
    return 1;
}

int setscriptable(lua_State* L)
{
    uintptr_t inst = 0;
    if (!is_roblox_object(L, 1, inst))
        luaL_argerror(L, 1, ("Expected an Object"));

    const char* prop_name = luaL_checkstring(L, 2);
    luaL_checktype(L, 3, LUA_TBOOLEAN);

    uintptr_t resolvedInstance = 0, prop = 0;
    if (!resolve_property(L, resolvedInstance, prop) || !resolvedInstance || !prop)
    {
        // Nonexistent or another class's property: leave it hidden and stay a
        // no-op instead of erroring (sUNC treats invalid names as no-ops).
        lua_pushboolean(L, false);
        return 1;
    }

    const bool state = lua_toboolean(L, 3) != 0;

    bool wasScriptable = false;
    const bool hasOverride = fetch_scriptable_override(L, 1, prop_name, wasScriptable);
    const bool readable = is_property_readable(L, 1, prop_name);
    if (!hasOverride)
        wasScriptable = readable || read_scriptable_flag(prop);

    // Properties that are already readable normally stay readable; only
    // hidden properties (or ones with an existing override) are tracked.
    if (!readable || hasOverride)
        store_scriptable_override(L, 1, prop_name, state);

    const char* tn = luaL_typename(L, 1);
    if (tn && std::strcmp(tn, ("Instance")) != 0)
        EnsureExtraIndexHook(L, 1);

    lua_pushboolean(L, wasScriptable ? 1 : 0);
    return 1;
}

static const char* validate_instance_and_property_args(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TUSERDATA);
    if (lua_objlen(L, 1) < sizeof(uintptr_t))
        luaL_argerror(L, 1, ("Expected an Instance"));

    if (lua_type(L, 2) != LUA_TSTRING)
        luaL_typeerrorL(L, 2, ("string"));

    return lua_tostring(L, 2);
}

// gethiddenproperty(object, property) -> value?, hidden?
//   * property does not exist ......... errors
//   * write-only / unreadable ......... nil, hidden-flag
//   * ordinary readable property ...... value, false
int gethiddenproperty(lua_State* L)
{
    constexpr int BinaryStringType = 30;
    constexpr int SharedStringType = 63;
    constexpr int StringType = 6;

    const char* propertyName = validate_instance_and_property_args(L);

    uintptr_t instance = 0;
    uintptr_t propertyDescriptor = 0;

    if (!resolve_property(L, instance, propertyDescriptor) || !instance || !propertyDescriptor)
    {
        LOGF("Reflection", "gethiddenproperty: missing descriptor for '%s'", propertyName);
        luaL_error(L, ("Property '%s' does not exist"), propertyName);
    }

    const bool hidden = !read_scriptable_flag(propertyDescriptor);

    // readable without touching scriptability: direct reflection getter
    if (push_property_value_direct(L, instance, propertyDescriptor))
    {
        lua_pushboolean(L, hidden);
        return 2;
    }

    uint32_t originalFlags = 0;
    if (!read_value(propertyDescriptor + Offsets::Instance::PropertyDescriptorBitFlags, originalFlags))
    {
        lua_pushnil(L);
        lua_pushboolean(L, hidden);
        return 2;
    }

    const uintptr_t flagsAddress = propertyDescriptor + Offsets::Instance::PropertyDescriptorBitFlags;
    const uintptr_t typeDescriptor = seh_read_ptr(propertyDescriptor + ClientOffsets::Property::TypeInfo);
    int originalType = -1;
    uintptr_t typeAddress = 0;
    if (typeDescriptor && Checker::CheckPointer(typeDescriptor))
    {
        typeAddress = typeDescriptor + ClientOffsets::TypeInfo::TypeNum;
        read_value(typeAddress, originalType);
    }

    bool flagsChanged = false;
    bool typeChanged = false;

    __try
    {
        *reinterpret_cast<uint32_t*>(flagsAddress) = originalFlags | 0x10;
        flagsChanged = true;

        if ((originalType == BinaryStringType || originalType == SharedStringType ||
             is_string_like_property_type(propertyDescriptor, originalType)) &&
            typeAddress)
        {
            *reinterpret_cast<int*>(typeAddress) = StringType;
            typeChanged = true;
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }

    int top = lua_gettop(L);
    lua_pushcfunction(L, protected_getfield, ("gethiddenproperty"));
    lua_pushvalue(L, 1);
    lua_pushstring(L, propertyName);

    int status = lua_pcall(L, 2, 1, 0);

    __try
    {
        if (typeChanged && typeAddress)
            *reinterpret_cast<int*>(typeAddress) = originalType;

        if (flagsChanged)
            *reinterpret_cast<uint32_t*>(flagsAddress) = originalFlags;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }

    if (status != LUA_OK)
    {
        LOGF("Reflection", "gethiddenproperty: '%s' type=%d getter failed: %s", propertyName, originalType,
             lua_tostring(L, -1) ? lua_tostring(L, -1) : "non-string error");
        // no getter: write-only, or the value cannot be read
        lua_settop(L, top);
        lua_pushnil(L);
        lua_pushboolean(L, hidden);
        return 2;
    }

    lua_pushboolean(L, hidden);
    return 2;
}

// sethiddenproperty(object, property, value) -> hidden?
//   * property does not exist ......... nil          (no value)
//   * normally scriptable property .... false
//   * normally non-scriptable ......... true
int sethiddenproperty(lua_State* L)
{
    constexpr int BinaryStringType = 30;
    constexpr int SharedStringType = 63;
    constexpr int StringType = 6;

    const char* propertyName = validate_instance_and_property_args(L);
    luaL_checkany(L, 3);

    uintptr_t instance = 0;
    uintptr_t propertyDescriptor = 0;

    if (!resolve_property(L, instance, propertyDescriptor) || !instance || !propertyDescriptor)
    {
        luaL_error(L, ("Property '%s' does not exist"), propertyName);
    }

    const bool hidden = !read_scriptable_flag(propertyDescriptor);

    uint32_t originalFlags = 0;
    if (!read_value(propertyDescriptor + Offsets::Instance::PropertyDescriptorBitFlags, originalFlags))
    {
        lua_pushnil(L);
        return 1;
    }

    const uintptr_t flagsAddress = propertyDescriptor + Offsets::Instance::PropertyDescriptorBitFlags;

    const uintptr_t typeDescriptor = seh_read_ptr(propertyDescriptor + ClientOffsets::Property::TypeInfo);
    int originalType = -1;
    uintptr_t typeAddress = 0;
    if (typeDescriptor && Checker::CheckPointer(typeDescriptor))
    {
        typeAddress = typeDescriptor + ClientOffsets::TypeInfo::TypeNum;
        read_value(typeAddress, originalType);
    }

    bool flagsChanged = false;
    bool typeChanged = false;

    __try
    {
        if (hidden)
        {
            *reinterpret_cast<uint32_t*>(flagsAddress) = originalFlags | 0x10;
            flagsChanged = true;
        }

        if ((originalType == BinaryStringType || originalType == SharedStringType ||
             is_string_like_property_type(propertyDescriptor, originalType)) &&
            typeAddress)
        {
            *reinterpret_cast<int*>(typeAddress) = StringType;
            typeChanged = true;
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }

    bool didSet = set_property_value(L, 1, 2, 3);

    __try
    {
        if (typeChanged && typeAddress)
            *reinterpret_cast<int*>(typeAddress) = originalType;

        if (flagsChanged)
            *reinterpret_cast<uint32_t*>(flagsAddress) = originalFlags;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }

    if (!didSet)
    {
        lua_pushnil(L);
        return 1;
    }

    lua_pushboolean(L, hidden);
    return 1;
}

int gethiddenproperties(lua_State* L)
{

    luaL_checktype(L, 1, LUA_TUSERDATA);

    void* userdata = lua_touserdata(L, 1);
    if (!userdata || !can_read(reinterpret_cast<uintptr_t>(userdata)))
    {
        lua_newtable(L);
        return 1;
    }

    uintptr_t inst = *reinterpret_cast<uintptr_t*>(userdata);
    if (!inst)
    {
        lua_newtable(L);
        return 1;
    }

    std::vector<uintptr_t> all_props = get_all_properties_for_instance(inst);

    lua_newtable(L);
    int result_table = lua_gettop(L);
    std::unordered_set<std::string> added;

    for (uintptr_t prop_desc : all_props)
    {
        const char* prop_name = get_property_name(prop_desc);
        if (!prop_name || !prop_name[0])
            continue;

        if (added.find(prop_name) != added.end())
            continue;

        bool is_scriptable = read_scriptable_flag(prop_desc);
        if (is_scriptable)
            continue;

        added.insert(prop_name);

        lua_pushcfunction(L, gethiddenproperty, ("gethiddenproperty"));
        lua_pushvalue(L, 1);
        lua_pushstring(L, prop_name);

        if (lua_pcall(L, 2, 2, 0) == LUA_OK)
        {
            bool is_hidden = lua_toboolean(L, -1);
            lua_pop(L, 1);

            if (!lua_isnil(L, -1))
            {
                lua_setfield(L, result_table, prop_name);
            }
            else
            {
                lua_pop(L, 1);
            }
        }
        else
        {
            lua_pop(L, 1);
        }
    }

    return 1;
}

int getproperties(lua_State* L)
{

    luaL_checktype(L, 1, LUA_TUSERDATA);

    void* userdata = lua_touserdata(L, 1);
    if (!userdata || !can_read(reinterpret_cast<uintptr_t>(userdata)))
    {
        lua_newtable(L);
        return 1;
    }

    uintptr_t inst = *reinterpret_cast<uintptr_t*>(userdata);
    if (!inst)
    {
        lua_newtable(L);
        return 1;
    }

    std::vector<uintptr_t> all_props = get_all_properties_for_instance(inst);

    // Optional skip table: getproperties(inst, {PrivateServerId = true, ...})
    // Some properties log warnings (or are server-only) when read on the client,
    // so callers can exclude them before they are touched.
    std::unordered_set<std::string> skip;
    if (lua_istable(L, 2))
    {
        lua_pushnil(L);
        while (lua_next(L, 2) != 0)
        {
            if (lua_isstring(L, -2))
                skip.emplace(lua_tostring(L, -2));
            lua_pop(L, 1);
        }
    }

    lua_newtable(L);
    int result_table = lua_gettop(L);
    std::unordered_set<std::string> added;

    for (uintptr_t prop_desc : all_props)
    {
        const char* prop_name = get_property_name(prop_desc);
        if (!prop_name || !prop_name[0])
            continue;

        if (added.find(prop_name) != added.end())
            continue;
        added.insert(prop_name);

        if (!skip.empty() && skip.find(prop_name) != skip.end())
            continue;

        int top = lua_gettop(L);
        lua_pushcfunction(L, protected_getfield, ("getproperties_field"));
        lua_pushvalue(L, 1);
        lua_pushstring(L, prop_name);
        if (lua_pcall(L, 2, 1, 0) == LUA_OK)
        {
            if (!lua_isnil(L, -1))
            {
                lua_setfield(L, result_table, prop_name);
            }
            else
            {
                lua_pop(L, 1);
            }
        }
        else
        {
            lua_settop(L, top);
        }
    }

    return 1;
}

int getcallbackvalue(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TUSERDATA);
    luaL_checktype(L, 2, LUA_TSTRING);
    // return_raw: hand back the stored callback value without callable
    // filtering (a non-function stored value is returned as-is).
    const bool returnRaw = lua_toboolean(L, 3) != 0;

    uintptr_t TrackedInstance = 0;
    void* Userdata = lua_touserdata(L, 1);

    if (Userdata)
        read_value(reinterpret_cast<uintptr_t>(Userdata), TrackedInstance);

    const char* PropertyName = lua_tostring(L, 2);

    if (TrackedInstance && PropertyName)
    {
        const auto InstanceIt = callback_values.find(TrackedInstance);

        if (InstanceIt != callback_values.end())
        {
            const auto CallbackIt = InstanceIt->second.find(PropertyName);

            if (CallbackIt != InstanceIt->second.end() &&
                CallbackIt->second.Generation == Shared::StateGeneration.load())
            {
                lua_rawgeti(L, LUA_REGISTRYINDEX, CallbackIt->second.FunctionRef);

                if (returnRaw || lua_isfunction(L, -1))
                    return 1;

                lua_pop(L, 1);
            }
        }
    }

    uintptr_t Instance = 0;
    uintptr_t Descriptor = 0;

    if (!resolve_property(L, Instance, Descriptor))
        luaL_argerror(L, 2, ("callback property does not exist"));

    int32_t RelativeOffset = 0;

    if (!read_value(Descriptor + Offsets::Properties::CallbackOffsetInDescriptor, RelativeOffset) ||
        RelativeOffset == 0)
    {
        // A real callback property has a non-zero descriptor offset. If it
        // is zero the property simply is not a callback (e.g. "Name"), so
        // error as debUNC expects.
        luaL_argerror(L, 2, ("property is not a callback"));
        return 0;
    }

    uintptr_t Holder =
        static_cast<std::uintptr_t>(static_cast<std::intptr_t>(Instance) + static_cast<std::intptr_t>(RelativeOffset));

    uintptr_t Owner = 0;
    uintptr_t Callback = 0;
    uintptr_t CallbackContext = 0;
    uintptr_t LiveThreadRef = 0;
    uint32_t FunctionRef = 0;

    // Read the function ref directly. The owning thread may already have
    // finished (a callback set by a short-lived game script), but the registry
    // reference stays valid for the VM, so requiring a live thread/global
    // match would wrongly return nil for those callbacks.
    if (!read_value(Holder + Offsets::Properties::CallbackOwnerOffset, Owner) || !Owner ||
        !read_value(Owner + ClientOffsets::CallbackChain::CaptureObject, Callback) || !Callback ||
        !read_value(Callback + ClientOffsets::CallbackChain::CaptureContext, CallbackContext) || !CallbackContext ||
        !read_value(CallbackContext + ClientOffsets::CallbackChain::ContextLiveRef, LiveThreadRef) || !LiveThreadRef ||
        !read_value(LiveThreadRef + Offsets::Properties::FunctionRefIdOffset, FunctionRef) || FunctionRef == 0 ||
        FunctionRef > 0x1000000)
    {
        lua_pushnil(L);
        return 1;
    }

    lua_rawgeti(L, LUA_REGISTRYINDEX, static_cast<int>(FunctionRef));

    if (!returnRaw && !lua_isfunction(L, -1))
    {
        lua_pop(L, 1);
        lua_pushnil(L);
    }

    return 1;
}

int getcallbackthread(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TUSERDATA);
    luaL_checktype(L, 2, LUA_TSTRING);

    uintptr_t TrackedInstance = 0;
    void* Userdata = lua_touserdata(L, 1);
    if (Userdata)
        read_value(reinterpret_cast<uintptr_t>(Userdata), TrackedInstance);

    const char* PropertyName = lua_tostring(L, 2);

    if (TrackedInstance && PropertyName)
    {
        const auto InstanceIt = callback_values.find(TrackedInstance);
        if (InstanceIt != callback_values.end())
        {
            const auto CallbackIt = InstanceIt->second.find(PropertyName);
            if (CallbackIt != InstanceIt->second.end() &&
                CallbackIt->second.Generation == Shared::StateGeneration.load() &&
                CallbackIt->second.ThreadRef != LUA_NOREF)
            {
                lua_rawgeti(L, LUA_REGISTRYINDEX, CallbackIt->second.ThreadRef);
                if (lua_isthread(L, -1))
                    return 1;
                lua_pop(L, 1);
            }
        }
    }

    uintptr_t Instance = 0;
    uintptr_t Descriptor = 0;
    if (!resolve_property(L, Instance, Descriptor))
        luaL_argerror(L, 2, ("callback property does not exist"));

    int32_t RelativeOffset = 0;
    if (!read_value(Descriptor + Offsets::Properties::CallbackOffsetInDescriptor, RelativeOffset) ||
        RelativeOffset == 0)
    {
        luaL_argerror(L, 2, ("property is not a callback"));
        return 0;
    }

    uintptr_t Holder =
        static_cast<std::uintptr_t>(static_cast<std::intptr_t>(Instance) + static_cast<std::intptr_t>(RelativeOffset));

    uintptr_t Owner = 0;
    uintptr_t Callback = 0;
    uintptr_t CallbackContext = 0;
    uintptr_t LiveThreadRef = 0;
    uintptr_t CallbackThread = 0;

    if (!read_value(Holder + Offsets::Properties::CallbackOwnerOffset, Owner) || !Owner ||
        !read_value(Owner + ClientOffsets::CallbackChain::CaptureObject, Callback) || !Callback ||
        !read_value(Callback + ClientOffsets::CallbackChain::CaptureContext, CallbackContext) || !CallbackContext ||
        !read_value(CallbackContext + ClientOffsets::CallbackChain::ContextLiveRef, LiveThreadRef) || !LiveThreadRef ||
        !read_value(LiveThreadRef + ClientOffsets::CallbackChain::LiveRefThread, CallbackThread) || !CallbackThread ||
        !can_read(CallbackThread, 0x40) || reinterpret_cast<lua_State*>(CallbackThread)->tt != LUA_TTHREAD)
    {
        lua_pushnil(L);
        return 1;
    }

    lua_rawcheckstack(L, 1);
    luaC_threadbarrier(L);
    setthvalue(L, L->top, reinterpret_cast<lua_State*>(CallbackThread));
    incr_top(L);
    return 1;
}

int geteventmember(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TUSERDATA);
    luaL_checktype(L, 2, LUA_TSTRING);
    if (strcmp(luaL_typename(L, 1), ("Instance")) != 0)
        luaL_typeerror(L, 1, ("Instance"));

    const char* eventName = lua_tostring(L, 2);
    lua_getfield(L, 1, eventName);
    if (lua_isnil(L, -1) || strcmp(luaL_typename(L, -1), ("RBXScriptSignal")) != 0)
        luaL_argerror(L, 2, ("member is not an event"));
    return 1;
}

int setcallbackvalue(lua_State* L)
{

    luaL_checktype(L, 1, LUA_TUSERDATA);
    const char* prop = luaL_checkstring(L, 2);
    luaL_checktype(L, 3, LUA_TFUNCTION);

    int top = lua_gettop(L);
    lua_pushstring(L, ("__callbacks"));
    lua_rawget(L, LUA_REGISTRYINDEX);
    if (lua_isnil(L, -1))
    {
        lua_pop(L, 1);
        lua_newtable(L);

        lua_newtable(L);
        lua_pushstring(L, ("k"));
        lua_setfield(L, -2, ("__mode"));
        lua_setmetatable(L, -2);

        lua_pushstring(L, ("__callbacks"));
        lua_pushvalue(L, -2);
        lua_rawset(L, LUA_REGISTRYINDEX);
    }

    lua_pushvalue(L, 1);
    lua_rawget(L, -2);
    if (lua_isnil(L, -1))
    {
        lua_pop(L, 1);
        lua_newtable(L);

        lua_pushvalue(L, 1);
        lua_pushvalue(L, -2);
        lua_rawset(L, -4);
    }

    lua_pushstring(L, prop);
    lua_pushvalue(L, 3);
    lua_rawset(L, -3);

    TrackCallbackValue(L, 1, 2, 3);

    lua_settop(L, top);
    return 0;
}

int getpcd(lua_State* L)
{

    luaL_checktype(L, 1, LUA_TUSERDATA);

    lua_pushstring(L, ("PhysicalConfigData"));

    return gethiddenproperty(L);
}

int getbspval(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TUSERDATA);
    const bool encodeBase64 = (lua_gettop(L) < 3 || lua_isnil(L, 3)) ? true : (lua_toboolean(L, 3) != 0);
    if (lua_gettop(L) < 2 || lua_isnil(L, 2))
    {
        lua_settop(L, 1);
        lua_pushstring(L, ("PhysicalConfigData"));
    }
    else
    {
        luaL_checktype(L, 2, LUA_TSTRING);
        lua_settop(L, 2);
    }

    int ret = gethiddenproperty(L);
    if (encodeBase64 && ret >= 1 && lua_isstring(L, -ret))
    {
        int valIdx = lua_gettop(L) - ret + 1;
        lua_getglobal(L, ("base64encode"));
        if (lua_isfunction(L, -1))
        {
            lua_pushvalue(L, valIdx);
            if (lua_pcall(L, 1, 1, 0) == LUA_OK)
            {
                lua_replace(L, valIdx);
            }
            else
            {
                lua_pop(L, 1);
            }
        }
        else
        {
            lua_pop(L, 1);
        }
    }
    return ret;
}

int getreferencedby(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TUSERDATA);
    if (lua_objlen(L, 1) < sizeof(void*))
    {
        lua_newtable(L);
        return 1;
    }
    void* targetPtr = *static_cast<void**>(lua_touserdata(L, 1));

    lua_newtable(L);
    int resultIdx = lua_gettop(L);

    struct RefCtx
    {
        lua_State* L;
        void* targetPtr;
        int resultIdx;
        int count;
    } ctx{L, targetPtr, resultIdx, 0};

    auto oldThreshold = L->global->GCthreshold;
    L->global->GCthreshold = SIZE_MAX;
    struct GcThresholdGuard
    {
        lua_State* L;
        size_t old;
        ~GcThresholdGuard()
        {
            L->global->GCthreshold = old;
        }
    } gcGuard{L, oldThreshold};

    luaM_visitgco(L, &ctx,
                  [](void* rawCtx, lua_Page*, GCObject* gco) -> bool
                  {
                      auto* c = static_cast<RefCtx*>(rawCtx);
                      if (isdead(c->L->global, gco))
                          return false;

                      if (gco->gch.tt == LUA_TTABLE)
                      {
                          LuaTable* t = gco2h(gco);
                          bool found = false;

                          for (int i = 0; i < t->sizearray && !found; ++i)
                          {
                              const TValue* v = &t->array[i];
                              if (ttisuserdata(v))
                              {
                                  Udata* u = uvalue(v);
                                  void* ud = u ? u->data : nullptr;
                                  if (u && u->len >= sizeof(void*) && ud && *static_cast<void**>(ud) == c->targetPtr)
                                      found = true;
                              }
                          }

                          int nodeCount = sizenode(t);
                          for (int i = 0; i < nodeCount && !found; ++i)
                          {
                              const LuaNode* n = &t->node[i];
                              if (ttisnil(&n->val))
                                  continue;

                              if (ttisuserdata(&n->val))
                              {
                                  Udata* u = uvalue(&n->val);
                                  void* ud = u ? u->data : nullptr;
                                  if (u && u->len >= sizeof(void*) && ud && *static_cast<void**>(ud) == c->targetPtr)
                                      found = true;
                              }
                              else if (ttisuserdata(&n->key))
                              {
                                  Udata* u = uvalue(&n->key);
                                  void* ud = u ? u->data : nullptr;
                                  if (u && u->len >= sizeof(void*) && ud && *static_cast<void**>(ud) == c->targetPtr)
                                      found = true;
                              }
                          }

                          if (found)
                          {
                              if (!lua_checkstack(c->L, 2))
                                  return false;
                              TValue* top = c->L->top;
                              sethvalue(c->L, top, t);
                              c->L->top++;
                              if (!lua_rawequal(c->L, -1, c->resultIdx))
                                  lua_rawseti(c->L, c->resultIdx, ++c->count);
                              else
                                  lua_pop(c->L, 1);
                          }
                      }
                      return false;
                  });

    return 1;
}

void register_lib(lua_State* L)
{
    if (!L)
        return;
    Environment->make_global(L, ("getpcd"), getpcd, Reflection::funcnameinc++);
    Environment->make_global(L, ("getpcdprop"), getpcd, Reflection::funcnameinc++);
    Environment->make_global(L, ("getbspval"), getbspval, Reflection::funcnameinc++);
    Environment->make_global(L, ("getreferencedby"), getreferencedby, Reflection::funcnameinc++);
    Environment->make_global(L, ("getreferences"), getreferencedby, Reflection::funcnameinc++);
    Environment->make_global(L, ("isscriptable"), isscriptable, Reflection::funcnameinc++);
    Environment->make_global(L, ("is_scriptable"), isscriptable, Reflection::funcnameinc++);

    Environment->make_global(L, ("setscriptable"), setscriptable, Reflection::funcnameinc++);
    Environment->make_global(L, ("set_scriptable"), setscriptable, Reflection::funcnameinc++);

    Environment->make_global(L, ("gethiddenproperty"), gethiddenproperty, Reflection::funcnameinc++);
    Environment->make_global(L, ("get_hidden_property"), gethiddenproperty, Reflection::funcnameinc++);
    Environment->make_global(L, ("gethiddenprop"), gethiddenproperty, Reflection::funcnameinc++);
    Environment->make_global(L, ("get_hidden_prop"), gethiddenproperty, Reflection::funcnameinc++);

    Environment->make_global(L, ("sethiddenproperty"), sethiddenproperty, Reflection::funcnameinc++);
    Environment->make_global(L, ("set_hidden_property"), sethiddenproperty, Reflection::funcnameinc++);
    Environment->make_global(L, ("sethiddenprop"), sethiddenproperty, Reflection::funcnameinc++);
    Environment->make_global(L, ("set_hidden_prop"), sethiddenproperty, Reflection::funcnameinc++);

    Environment->make_global(L, ("gethiddenproperties"), gethiddenproperties, Reflection::funcnameinc++);
    Environment->make_global(L, ("get_hidden_properties"), gethiddenproperties, Reflection::funcnameinc++);

    Environment->make_global(L, ("getproperties"), getproperties, Reflection::funcnameinc++);
    Environment->make_global(L, ("get_properties"), getproperties, Reflection::funcnameinc++);

    Environment->make_global(L, "getcallbackvalue", getcallbackvalue, Reflection::funcnameinc++);
    Environment->make_global(L, ("get_callback_value"), getcallbackvalue, Reflection::funcnameinc++);
    Environment->make_global(L, ("getcallbackmember"), getcallbackvalue, Reflection::funcnameinc++);
    Environment->make_global(L, ("get_callback_member"), getcallbackvalue, Reflection::funcnameinc++);

    Environment->make_global(L, ("getcallbackthread"), getcallbackthread, Reflection::funcnameinc++);
    Environment->make_global(L, ("get_callback_thread"), getcallbackthread, Reflection::funcnameinc++);

    Environment->make_global(L, ("geteventmember"), geteventmember, Reflection::funcnameinc++);
    Environment->make_global(L, ("get_event_member"), geteventmember, Reflection::funcnameinc++);

    Environment->make_global(L, ("setcallbackvalue"), setcallbackvalue, Reflection::funcnameinc++);
    Environment->make_global(L, ("set_callback_value"), setcallbackvalue, Reflection::funcnameinc++);
    Environment->make_global(L, ("setcallbackmember"), setcallbackvalue, Reflection::funcnameinc++);
    Environment->make_global(L, ("set_callback_member"), setcallbackvalue, Reflection::funcnameinc++);
}
} // namespace Reflection
