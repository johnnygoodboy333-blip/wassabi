#include "client/env/libs/net/net.hpp"

#include "client/env/libs/raknet/raknet.hpp"
#include "core/features/feature_gates.hpp"

#include <lapi.h>
#include <lstate.h>
#include <lualib.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <new>
#include <vector>

namespace Net
{
namespace
{
constexpr int kChannelCount = 14;
constexpr int kMaxNetPacketBytes = 1024 * 1024;

struct ChannelDef
{
    const char* name;
    Raknet::PacketPriority priority;
    Raknet::PacketReliability reliability;
    char wireChannel;
};

const ChannelDef kChannels[kChannelCount] = {
    {"Chat", Raknet::MEDIUM_PRIORITY, Raknet::RELIABLE_ORDERED, 3},
    {"Data", Raknet::HIGH_PRIORITY, Raknet::RELIABLE_ORDERED, 0},
    {"DataImmediate", Raknet::IMMEDIATE_PRIORITY, Raknet::RELIABLE, 1},
    {"DataUnreliable", Raknet::MEDIUM_PRIORITY, Raknet::UNRELIABLE, 2},
    {"DataWithReceipt", Raknet::HIGH_PRIORITY, Raknet::RELIABLE_WITH_ACK_RECEIPT, 4},
    {"Isr", Raknet::MEDIUM_PRIORITY, Raknet::RELIABLE_ORDERED, 5},
    {"Physics", Raknet::HIGH_PRIORITY, Raknet::UNRELIABLE_SEQUENCED, 6},
    {"PhysicsTouches", Raknet::MEDIUM_PRIORITY, Raknet::UNRELIABLE_SEQUENCED, 7},
    {"Security", Raknet::HIGH_PRIORITY, Raknet::RELIABLE_ORDERED, 8},
    {"LowPrioritySecurity", Raknet::LOW_PRIORITY, Raknet::RELIABLE_ORDERED, 9},
    {"HighPrioritySecurity", Raknet::IMMEDIATE_PRIORITY, Raknet::RELIABLE_ORDERED, 10},
    {"Input", Raknet::HIGH_PRIORITY, Raknet::RELIABLE_ORDERED, 11},
    {"LargeReplicator", Raknet::MEDIUM_PRIORITY, Raknet::RELIABLE_ORDERED, 12},
    {"Terrain", Raknet::LOW_PRIORITY, Raknet::RELIABLE_ORDERED, 13},
};

struct NetPacketUD
{
    std::vector<uint8_t> data;
    int channel = 1;
    bool blocked = false;
    bool modified = false;
};

std::atomic<bool> g_enabled{false};
std::atomic<int> g_sendSignalRef{LUA_NOREF};
std::atomic<int> g_receiveSignalRef{LUA_NOREF};
int g_channelItemsRef = LUA_NOREF;
lua_State* g_lua = nullptr;

const char* kEnumItemMeta = "NetEnumItem";
const char* kPacketMeta = "NetPacket";

void packet_dtor(lua_State*, void* ptr)
{
    if (ptr)
        static_cast<NetPacketUD*>(ptr)->~NetPacketUD();
}

NetPacketUD* check_packet(lua_State* L, int idx = 1)
{
    return static_cast<NetPacketUD*>(luaL_checkudata(L, idx, kPacketMeta));
}

int enum_item_index(lua_State* L);
int packet_get_data(lua_State* L);
int packet_set_data(lua_State* L);
int packet_get_channel(lua_State* L);
int packet_set_channel(lua_State* L);
int packet_block(lua_State* L);

void ensure_enum_meta(lua_State* L)
{
    if (luaL_newmetatable(L, kEnumItemMeta))
    {
        lua_pushstring(L, "EnumItem");
        lua_setfield(L, -2, "__type");
        lua_pushstring(L, "The metatable is locked");
        lua_setfield(L, -2, "__metatable");
        lua_pushcfunction(L, enum_item_index, "EnumItem.__index");
        lua_setfield(L, -2, "__index");
    }
    lua_pop(L, 1);
}

void ensure_packet_meta(lua_State* L)
{
    if (luaL_newmetatable(L, kPacketMeta))
    {
        lua_pushstring(L, "Packet");
        lua_setfield(L, -2, "__type");
        lua_pushstring(L, "The metatable is locked");
        lua_setfield(L, -2, "__metatable");
        lua_pushcfunction(L, packet_get_data, "Packet.GetData");
        lua_setfield(L, -2, "GetData");
        lua_pushcfunction(L, packet_set_data, "Packet.SetData");
        lua_setfield(L, -2, "SetData");
        lua_pushcfunction(L, packet_get_channel, "Packet.GetChannel");
        lua_setfield(L, -2, "GetChannel");
        lua_pushcfunction(L, packet_set_channel, "Packet.SetChannel");
        lua_setfield(L, -2, "SetChannel");
        lua_pushcfunction(L, packet_block, "Packet.Block");
        lua_setfield(L, -2, "Block");
        lua_pushvalue(L, -1);
        lua_setfield(L, -2, "__index");
    }
    lua_pop(L, 1);
}

int channel_get_enum_items(lua_State* L)
{
    lua_newtable(L);
    const int outIdx = lua_gettop(L);
    if (g_channelItemsRef != LUA_NOREF)
    {
        lua_getref(L, g_channelItemsRef);
        if (lua_istable(L, -1))
        {
            for (int i = 1; i <= kChannelCount; ++i)
            {
                lua_rawgeti(L, -1, i);
                lua_rawseti(L, outIdx, i);
            }
        }
        lua_pop(L, 1);
    }
    return 1;
}

int enum_item_index(lua_State* L)
{
    const char* key = luaL_checkstring(L, 2);
    if (key && std::strcmp(key, "GetEnumItems") == 0)
    {
        lua_pushcfunction(L, channel_get_enum_items, "EnumItem.GetEnumItems");
        return 1;
    }
    lua_pushnil(L);
    return 1;
}

bool push_channel_item(lua_State* L, int value)
{
    if (value < 0 || value >= kChannelCount || g_channelItemsRef == LUA_NOREF)
    {
        lua_pushnil(L);
        return false;
    }
    lua_getref(L, g_channelItemsRef);
    if (!lua_istable(L, -1))
    {
        lua_pop(L, 1);
        lua_pushnil(L);
        return false;
    }
    lua_rawgeti(L, -1, value + 1);
    lua_remove(L, -2);
    return true;
}

int parse_channel(lua_State* L, int idx)
{
    if (lua_isnumber(L, idx))
    {
        const int value = static_cast<int>(lua_tointeger(L, idx));
        if (value >= 0 && value < kChannelCount)
            return value;
        luaL_argerror(L, idx, "invalid ChannelId");
    }
    if (!lua_istable(L, idx))
        luaL_typeerror(L, idx, "ChannelId");
    lua_getfield(L, idx, "Value");
    const int ok = lua_isnumber(L, -1);
    const int value = ok ? static_cast<int>(lua_tointeger(L, -1)) : -1;
    lua_pop(L, 1);
    if (!ok || value < 0 || value >= kChannelCount)
        luaL_argerror(L, idx, "invalid ChannelId");
    return value;
}

int packet_get_data(lua_State* L)
{
    NetPacketUD* packet = check_packet(L);
    void* out = lua_newbuffer(L, packet->data.size());
    if (out && !packet->data.empty())
        std::memcpy(out, packet->data.data(), packet->data.size());
    return 1;
}

int packet_set_data(lua_State* L)
{
    NetPacketUD* packet = check_packet(L);
    luaL_checktype(L, 2, LUA_TBUFFER);
    size_t length = 0;
    const void* data = lua_tobuffer(L, 2, &length);
    if (length > kMaxNetPacketBytes)
        luaL_argerror(L, 2, "packet data too large");
    if (data && length > 0)
        packet->data.assign(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + length);
    else
        packet->data.clear();
    packet->modified = true;
    return 0;
}

int packet_get_channel(lua_State* L)
{
    NetPacketUD* packet = check_packet(L);
    push_channel_item(L, packet->channel);
    return 1;
}

int packet_set_channel(lua_State* L)
{
    NetPacketUD* packet = check_packet(L);
    packet->channel = parse_channel(L, 2);
    packet->modified = true;
    return 0;
}

int packet_block(lua_State* L)
{
    NetPacketUD* packet = check_packet(L);
    packet->blocked = true;
    return 0;
}

void push_packet(lua_State* L, const uint8_t* data, uint32_t size, int channel)
{
    void* mem = lua_newuserdatadtor(L, sizeof(NetPacketUD), packet_dtor);
    NetPacketUD* packet = new (mem) NetPacketUD();
    if (data && size > 0)
        packet->data.assign(data, data + size);
    packet->channel = (channel >= 0 && channel < kChannelCount) ? channel : 1;
    luaL_getmetatable(L, kPacketMeta);
    lua_setmetatable(L, -2);
}

bool push_new_signal(lua_State* L)
{
    lua_getglobal(L, "Signal");
    if (!lua_istable(L, -1))
    {
        lua_pop(L, 1);
        return false;
    }
    lua_getfield(L, -1, "new");
    lua_remove(L, -2);
    if (!lua_isfunction(L, -1))
    {
        lua_pop(L, 1);
        return false;
    }
    if (lua_pcall(L, 0, 1, 0) != LUA_OK)
    {
        lua_pop(L, 1);
        return false;
    }
    if (!lua_istable(L, -1))
    {
        lua_pop(L, 1);
        return false;
    }
    return true;
}

int ensure_signal(lua_State* L, bool isSend)
{
    std::atomic<int>& slot = isSend ? g_sendSignalRef : g_receiveSignalRef;
    const int existing = slot.load(std::memory_order_acquire);
    if (existing != LUA_NOREF && g_lua && L && g_lua->global == L->global)
        return existing;

    const int top = lua_gettop(L);
    if (!push_new_signal(L))
    {
        lua_settop(L, top);
        return LUA_NOREF;
    }
    const int newRef = lua_ref(L, -1);
    lua_getglobal(L, "net");
    if (lua_istable(L, -1))
    {
        lua_pushvalue(L, -2);
        lua_setfield(L, -2, isSend ? "on_send" : "on_receive");
    }
    lua_settop(L, top);
    g_lua = L;
    slot.store(newRef, std::memory_order_release);
    return newRef;
}

int net_index(lua_State* L)
{
    const char* key = luaL_checkstring(L, 2);
    if (!key || !g_enabled.load(std::memory_order_acquire))
    {
        lua_pushnil(L);
        return 1;
    }
    const bool isSend = std::strcmp(key, "on_send") == 0;
    const bool isReceive = std::strcmp(key, "on_receive") == 0;
    if (!isSend && !isReceive)
    {
        lua_pushnil(L);
        return 1;
    }
    const int ref = ensure_signal(L, isSend);
    if (ref == LUA_NOREF)
    {
        lua_pushnil(L);
        return 1;
    }
    lua_getref(L, ref);
    lua_pushvalue(L, -1);
    lua_setfield(L, 1, key);
    return 1;
}

void fire_signal(lua_State* L, int signalRef, const uint8_t* data, uint32_t size, int channel)
{
    if (!L || signalRef == LUA_NOREF || !g_enabled.load(std::memory_order_acquire))
        return;
    const int top = lua_gettop(L);
    if (!lua_checkstack(L, 8))
        return;
    lua_getref(L, signalRef);
    if (!lua_istable(L, -1))
    {
        lua_settop(L, top);
        return;
    }
    lua_getfield(L, -1, "Fire");
    if (!lua_isfunction(L, -1))
    {
        lua_settop(L, top);
        return;
    }
    lua_pushvalue(L, -2); // Signal as self
    push_packet(L, data, size, channel);
    if (lua_pcall(L, 2, 0, 0) != LUA_OK)
        lua_pop(L, 1);
    lua_settop(L, top);
}

void require_enabled(lua_State* L)
{
    if (!g_enabled.load(std::memory_order_acquire))
        luaL_error(L, "net library is not enabled (create %%APPDATA%%\\Orion\\net.on and rejoin)");
}

int net_is_available(lua_State* L)
{
    lua_pushboolean(L, g_enabled.load(std::memory_order_acquire) ? 1 : 0);
    return 1;
}

int net_send(lua_State* L)
{
    require_enabled(L);
    luaL_checktype(L, 1, LUA_TBUFFER);
    const int channel = parse_channel(L, 2);
    size_t length = 0;
    const void* data = lua_tobuffer(L, 1, &length);
    if (length > kMaxNetPacketBytes)
        luaL_argerror(L, 1, "packet data too large");
    if (length == 0)
        return 0;
    const ChannelDef& def = kChannels[channel];
    Raknet::SendRawPacket(static_cast<const uint8_t*>(data), static_cast<uint32_t>(length), def.priority,
                          def.reliability, def.wireChannel);
    return 0;
}

int net_receive(lua_State* L)
{
    require_enabled(L);
    luaL_checktype(L, 1, LUA_TBUFFER);
    const int channel = parse_channel(L, 2);
    size_t length = 0;
    const void* data = lua_tobuffer(L, 1, &length);
    if (length > kMaxNetPacketBytes)
        luaL_argerror(L, 1, "packet data too large");

    const uint8_t* bytes = static_cast<const uint8_t*>(data);
    const int ref = ensure_signal(L, false);
    if (ref != LUA_NOREF)
        fire_signal(L, ref, bytes, static_cast<uint32_t>(length), channel);
    return 0;
}

} // namespace

bool ShouldQueue(bool isSend)
{
    if (!g_enabled.load(std::memory_order_acquire))
        return false;
    const int ref = (isSend ? g_sendSignalRef : g_receiveSignalRef).load(std::memory_order_acquire);
    return ref != LUA_NOREF;
}

void DispatchQueued(lua_State* L, bool isSend, const uint8_t* data, uint32_t size, int priority, int reliability,
                    int channel)
{
    (void)priority;
    (void)reliability;
    if (!L || !g_enabled.load(std::memory_order_acquire))
        return;
    const int ref = (isSend ? g_sendSignalRef : g_receiveSignalRef).load(std::memory_order_acquire);
    if (ref == LUA_NOREF)
        return;
    int mapped = channel;
    if (mapped < 0 || mapped >= kChannelCount)
        mapped = 1;
    fire_signal(L, ref, data, size, mapped);
}

void ResetLibraryState(lua_State* L)
{
    const int oldSend = g_sendSignalRef.exchange(LUA_NOREF, std::memory_order_acq_rel);
    const int oldReceive = g_receiveSignalRef.exchange(LUA_NOREF, std::memory_order_acq_rel);
    const int oldChannels = g_channelItemsRef;
    g_channelItemsRef = LUA_NOREF;
    if (L && g_lua == L)
    {
        if (oldSend != LUA_NOREF)
            lua_unref(L, oldSend);
        if (oldReceive != LUA_NOREF)
            lua_unref(L, oldReceive);
        if (oldChannels != LUA_NOREF)
            lua_unref(L, oldChannels);
    }
    g_lua = nullptr;
    g_enabled.store(false, std::memory_order_release);

    std::lock_guard<std::mutex> lock(Raknet::callbackQueueMutex);
    Raknet::callbackQueue.erase(std::remove_if(Raknet::callbackQueue.begin(), Raknet::callbackQueue.end(),
                                               [](const Raknet::QueuedCallback& qc) { return qc.isNet; }),
                                Raknet::callbackQueue.end());
}

void register_lib(lua_State* L)
{
    const int entryTop = lua_gettop(L);
    ResetLibraryState(L);
    g_lua = L;
    const bool enabled = FeatureGates::NetEnabled();
    g_enabled.store(enabled, std::memory_order_release);

    ensure_enum_meta(L);
    ensure_packet_meta(L);

    lua_newtable(L);
    const int channelTableIdx = lua_gettop(L);
    lua_newtable(L);
    const int itemsIdx = lua_gettop(L);
    for (int i = 0; i < kChannelCount; ++i)
    {
        lua_newtable(L);
        luaL_getmetatable(L, kEnumItemMeta);
        lua_setmetatable(L, -2);
        lua_pushstring(L, kChannels[i].name);
        lua_setfield(L, -2, "Name");
        lua_pushinteger(L, i);
        lua_setfield(L, -2, "Value");
        lua_pushvalue(L, channelTableIdx);
        lua_setfield(L, -2, "EnumType");

        lua_pushvalue(L, -1);
        lua_rawseti(L, itemsIdx, i + 1);
        lua_setfield(L, channelTableIdx, kChannels[i].name);
    }
    g_channelItemsRef = lua_ref(L, itemsIdx);
    lua_pop(L, 1); // items array

    lua_pushcfunction(L, channel_get_enum_items, "ChannelId.GetEnumItems");
    lua_setfield(L, channelTableIdx, "GetEnumItems");
    lua_pushvalue(L, channelTableIdx);
    lua_setglobal(L, "ChannelId");
    lua_pop(L, 1); // channel table

    lua_newtable(L);
    const int netIdx = lua_gettop(L);
    lua_pushcfunction(L, net_is_available, "net.is_available");
    lua_setfield(L, netIdx, "is_available");
    lua_pushcfunction(L, net_send, "net.send");
    lua_setfield(L, netIdx, "send");
    lua_pushcfunction(L, net_receive, "net.receive");
    lua_setfield(L, netIdx, "receive");
    lua_newtable(L);
    lua_pushcfunction(L, net_index, "net.__index");
    lua_setfield(L, -2, "__index");
    lua_setmetatable(L, netIdx);
    lua_setglobal(L, "net");
    lua_settop(L, entryTop);
}

} // namespace Net
