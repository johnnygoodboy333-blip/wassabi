#include "client/env/libs/raknet/Raknet.hpp"

#include "client/env/env.hpp"
#include "core/diagnostics/log.hpp"
#include "core/features/feature_gates.hpp"
#include "core/globals.hpp"
#include "core/roblox/offsets/update.hpp"
#include "utils/utils.hpp"

#include <Windows.h>

#include <lstate.h>
#include <lualib.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>
namespace Raknet
{
namespace
{
bool VtablePointsTo(uintptr_t instance, void** vtable) noexcept
{
    if (!instance || !vtable)
        return false;

    __try
    {
        return *reinterpret_cast<void***>(instance) == vtable;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}
} // namespace

bool NetReader::read(void* out, uint32_t len)
{
    if (pos + len > n)
        return false;
    memcpy(out, d + pos, len);
    pos += len;
    return true;
}
bool NetReader::u8(uint8_t& v)
{
    return read(&v, 1);
}
bool NetReader::u16(uint16_t& v)
{
    return read(&v, 2);
}
bool NetReader::u32(uint32_t& v)
{
    return read(&v, 4);
}
bool NetReader::varint(uint32_t& v)
{
    v = 0;
    uint32_t shift = 0;
    for (int i = 0; i < 10; i++)
    {
        uint8_t b;
        if (!u8(b))
            return false;
        v |= (uint32_t)(b & 0x7F) << shift;
        if (!(b & 0x80))
            return true;
        shift += 7;
    }
    return false;
}
const char* ItemTypeName(uint8_t id)
{
    switch ((ItemType)id)
    {
    case ItemTypeEnd:
        return ("End");
    case ItemTypeDelete:
        return ("Delete");
    case ItemTypeNew:
        return ("New");
    case ItemTypeChangeProperty:
        return ("ChangeProperty");
    case ItemTypeMarker:
        return ("Marker");
    case ItemTypePing:
        return ("Ping");
    case ItemTypePingBack:
        return ("PingBack");
    case ItemTypeEventInvocation:
        return ("EventInvocation");
    case ItemTypeRequestCharacter:
        return ("RequestCharacter");
    case ItemTypeRocky:
        return ("Rocky");
    case ItemTypeCFrameAcknowledgement:
        return ("CFrameAck");
    case ItemTypeJoinData:
        return ("JoinData");
    case ItemTypeUpdateClientQuota:
        return ("UpdateClientQuota");
    case ItemTypeStreamData:
        return ("StreamData");
    case ItemTypeRegionRemoval:
        return ("RegionRemoval");
    case ItemTypeInstanceRemoval:
        return ("InstanceRemoval");
    case ItemTypeTag:
        return ("Tag");
    case ItemTypeStats:
        return ("Stats");
    case ItemTypeHash:
        return ("Hash");
    case ItemTypeResolveDeferredTree:
        return ("ResolveDeferredTree");
    case ItemTypeStreamDataInfo:
        return ("StreamDataInfo");
    case ItemTypeChangeAttribute:
        return ("ChangeAttribute");
    case ItemTypeJoinDataV2:
        return ("JoinDataV2");
    case ItemTypeStreamTerrain:
        return ("StreamTerrain");
    case ItemTypeStreamPrefetchInfo:
        return ("StreamPrefetchInfo");
    case ItemClientQoutaStreamUpdate:
        return ("ClientQuotaStreamUpdate");
    case ItemClientQos:
        return ("ClientQos");
    case ItemDeferredSharedString:
        return ("DeferredSharedString");
    case ItemTypeISRTimestamp:
        return ("ISRTimestamp");
    case ItemStreamPinData:
        return ("StreamPinData");
    default:
        return ("Unknown");
    }
}
std::string DecodeReplicationItem(const uint8_t* b, uint32_t n)
{
    if (n < 2)
        return ItemTypeName(0);
    NetReader r{b + 2, n - 2, 0};
    char buf[256];
    switch ((ItemType)b[1])
    {
    case ItemTypeDelete:
    {
        uint32_t id = 0;
        if (r.varint(id))
        {
            sprintf_s(buf, ("Delete obj=0x%X"), id);
            return buf;
        }
        break;
    }
    case ItemTypeMarker:
    {
        uint32_t ts = 0;
        if (r.u32(ts))
        {
            sprintf_s(buf, ("Marker ts=%u"), ts);
            return buf;
        }
        break;
    }
    case ItemTypePing:
    case ItemTypePingBack:
    {
        uint8_t flag;
        uint64_t d;
        uint32_t first;
        if (r.u8(flag) && r.read(&d, 8) && r.u32(first))
        {
            sprintf_s(buf, ("Ping flag=%u value=%llu"), flag, d);
            return buf;
        }
        break;
    }
    case ItemTypeEventInvocation:
    {
        uint32_t obj = 0, extra = 0;
        uint16_t ev = 0;
        if (r.varint(obj) && r.u32(extra) && r.u16(ev))
        {
            sprintf_s(buf, ("EventInvocation obj=0x%X ev=0x%X (%d args left=%u)"), obj, ev, ev,
                      (uint32_t)(r.n - r.pos));
            return buf;
        }
        break;
    }
    case ItemTypeISRTimestamp:
    {
        uint32_t ts = 0;
        if (r.u32(ts))
        {
            sprintf_s(buf, ("ISRTimestamp ts=%u"), ts);
            return buf;
        }
        break;
    }
    default:
        break;
    }
    return ItemTypeName(b[1]);
}
void RecordPacket(uint8_t id, uint8_t itemId, uint32_t bitsUsed, PacketPriority priority, PacketReliability reliability,
                  char channel, uint32_t size, const uint8_t* bytes, bool broadcast, uint32_t forceReceipt)
{
    PacketLogEntry e;
    e.seq = ++packetSeq;
    e.id = id;
    e.itemId = itemId;
    e.priority = priority;
    e.reliability = reliability;
    e.channel = channel;
    e.size = size;
    e.bitsUsed = bitsUsed;
    e.broadcast = broadcast;
    e.forceReceipt = forceReceipt;
    e.blocked = false;
    // Join data carries the replication schema; keep it whole (bounded) so a
    // later analysis can read class/property names out of it.
    const bool isJoin = itemId == ItemTypeJoinData || itemId == ItemTypeJoinDataV2;
    const size_t keep = isJoin ? (std::min)((size_t)size, MaxJoinPacketBytes) : MaxStoredPacketBytes;
    e.truncated = size > keep;
    e.bytes.assign(bytes, bytes + keep);
    e.summary = (id == 0x83 && size >= 2) ? DecodeReplicationItem(bytes, size) : ("");
    std::lock_guard<std::mutex> lock(logMutex);
    packetLog.push_back(std::move(e));
    if (packetLog.size() > MaxPacketLogEntries)
        packetLog.erase(packetLog.begin());
}
std::vector<PacketLogEntry> SnapshotLog()
{
    std::lock_guard<std::mutex> lock(logMutex);
    return packetLog;
}
void ClearLog()
{
    std::lock_guard<std::mutex> lock(logMutex);
    packetLog.clear();
}
void MarkLastPacketBlocked()
{
    OutputDebugStringA(("[Raknet] packet blocked by callback"));
    std::lock_guard<std::mutex> lock(logMutex);
    if (!packetLog.empty())
        packetLog.back().blocked = true;
}

static int pktctx_table_block(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TTABLE);
    lua_pushboolean(L, true);
    lua_setfield(L, 1, ("Blocked"));
    return 0;
}

static int pktctx_table_setdata(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TTABLE);
    std::string bytes;
    if (lua_isstring(L, 2))
    {
        size_t len = 0;
        const char* s = lua_tolstring(L, 2, &len);
        bytes.assign(s, len);
    }
    else if (lua_type(L, 2) == LUA_TBUFFER)
    {
        size_t len = 0;
        const void* b = lua_tobuffer(L, 2, &len);
        bytes.assign((const char*)b, len);
    }
    else if (lua_istable(L, 2))
    {
        const int len = (int)lua_objlen(L, 2);
        if (len < 0 || len > (1 << 20))
            luaL_argerror(L, 2, ("packet data too large"));
        bytes.resize(len);
        for (int i = 0; i < len; ++i)
        {
            lua_rawgeti(L, 2, i + 1);
            bytes[i] = (char)lua_tointeger(L, -1);
            lua_pop(L, 1);
        }
    }
    else
        luaL_typeerror(L, 2, ("buffer, string, or table"));

    lua_pushlstring(L, bytes.data(), bytes.size());
    lua_setfield(L, 1, ("AsString"));
    lua_pushinteger(L, bytes.empty() ? 0 : (unsigned char)bytes[0]);
    lua_setfield(L, 1, ("Id"));
    lua_pushinteger(L, bytes.empty() ? 0 : (unsigned char)bytes[0]);
    lua_setfield(L, 1, ("ID"));
    lua_pushinteger(L, bytes.empty() ? 0 : (unsigned char)bytes[0]);
    lua_setfield(L, 1, ("PacketId"));
    lua_pushinteger(L, bytes.empty() ? 0 : (unsigned char)bytes[0]);
    lua_setfield(L, 1, ("PacketID"));
    lua_pushinteger(L, (lua_Integer)bytes.size());
    lua_setfield(L, 1, ("Size"));
    lua_newtable(L);
    for (size_t i = 0; i < bytes.size(); ++i)
    {
        lua_pushinteger(L, (int)(uint8_t)bytes[i]);
        lua_rawseti(L, -2, (lua_Integer)(i + 1));
    }
    lua_setfield(L, 1, ("Bytes"));

    const int base = lua_gettop(L);
    lua_getglobal(L, ("buffer"));
    if (lua_istable(L, -1))
    {
        lua_getfield(L, -1, ("fromstring"));
        if (lua_isfunction(L, -1))
        {
            lua_pushlstring(L, bytes.data(), bytes.size());
            if (lua_pcall(L, 1, 1, 0) == LUA_OK)
                lua_setfield(L, 1, ("AsBuffer"));
            else
                lua_pop(L, 1);
        }
    }
    lua_settop(L, base);
    return 0;
}

void pushPacketUserdata(lua_State* L, uint8_t* bytes, uint32_t size, PacketPriority priority,
                        PacketReliability reliability, char orderingChannel)
{
    lua_newtable(L);
    lua_pushinteger(L, (int)size);
    lua_setfield(L, -2, ("Size"));
    lua_pushinteger(L, (int)priority);
    lua_setfield(L, -2, ("Priority"));
    lua_pushinteger(L, (int)reliability);
    lua_setfield(L, -2, ("Reliability"));
    lua_pushinteger(L, (int)(unsigned char)orderingChannel);
    lua_setfield(L, -2, ("OrderingChannel"));
    if (size >= 1)
    {
        lua_pushinteger(L, (int)bytes[0]);
        lua_setfield(L, -2, ("Id"));
        lua_pushinteger(L, (int)bytes[0]);
        lua_setfield(L, -2, ("ID"));
        lua_pushinteger(L, (int)bytes[0]);
        lua_setfield(L, -2, ("PacketId"));
        lua_pushinteger(L, (int)bytes[0]);
        lua_setfield(L, -2, ("PacketID"));
    }
    if (size >= 2)
    {
        lua_pushinteger(L, (int)bytes[1]);
        lua_setfield(L, -2, ("ItemId"));
    }

    // AsBuffer: build it with buffer.fromstring. writestring's argument
    // order differs between Luau versions (offset-first in Roblox's own
    // build, string-first upstream), so calling it made every AsBuffer an
    // empty, all-zero buffer that did not match AsString.
    lua_getglobal(L, ("buffer"));
    if (lua_istable(L, -1))
    {
        lua_getfield(L, -1, ("fromstring"));
        if (lua_isfunction(L, -1))
        {
            lua_pushlstring(L, reinterpret_cast<const char*>(bytes), size);
            if (lua_pcall(L, 1, 1, 0) == LUA_OK)
            {
                lua_remove(L, -2);

                // drop the buffer table
                lua_setfield(L, -2, ("AsBuffer"));
            }
            else
            {
                lua_pop(L, 2);
            }
        }
        else
        {
            lua_pop(L, 2);
        }
    }
    else
    {
        lua_pop(L, 1);
    }

    lua_getfield(L, -1, ("AsBuffer"));
    lua_setfield(L, -2, ("Data"));
    lua_newtable(L);
    for (uint32_t i = 0; i < size && i < 64; ++i)
    {
        lua_pushinteger(L, (int)bytes[i]);
        lua_rawseti(L, -2, (lua_Integer)(i + 1));
    }
    lua_setfield(L, -2, ("AsArray"));
    lua_pushlstring(L, reinterpret_cast<const char*>(bytes), size);
    lua_setfield(L, -2, ("AsString"));
    lua_pushstring(L, ("RakNet"));
    lua_setfield(L, -2, ("Transport"));
    lua_pushboolean(L, false);
    lua_setfield(L, -2, ("Blocked"));
    lua_pushcfunction(L, pktctx_table_block, ("RaknetPacket.Block"));
    lua_setfield(L, -2, ("Block"));
    lua_pushcfunction(L, pktctx_table_block, ("RaknetPacket.Ignore"));
    lua_setfield(L, -2, ("Ignore"));
    lua_pushcfunction(L, pktctx_table_setdata, ("RaknetPacket.SetData"));
    lua_setfield(L, -2, ("SetData"));
}

static std::vector<int> CollectRefs(const std::vector<LuaCallbacks>& cbs)
{
    std::vector<int> refs;
    refs.reserve(cbs.size());
    for (auto& cb : cbs)
        refs.push_back(cb.ref);
    return refs;
}

static constexpr size_t kMaxCallbackQueue = 4096;

// Caller must hold callbackQueueMutex. The queue is drained from the Lua
// thread; a stalled Lua thread must not let the network thread grow it without
// bound, so excess callbacks are dropped and counted.
static bool PushCallbackQueue(QueuedCallback&& qc)
{
    if (callbackQueue.size() >= kMaxCallbackQueue)
    {
        static std::atomic<uint64_t> droppedCallbacks{0};
        if ((droppedCallbacks.fetch_add(1, std::memory_order_relaxed) & 0xFF) == 0)
            OutputDebugStringA("[Raknet] callback queue full; dropping packet callback\n");
        return false;
    }
    callbackQueue.push_back(std::move(qc));
    return true;
}

static void QueueNetEvent(bool isSend, const uint8_t* data, uint32_t size, PacketPriority priority,
                          PacketReliability reliability, char channel)
{
    if (!data || size == 0 || !Net::ShouldQueue(isSend))
        return;
    QueuedCallback qc;
    qc.ref = LUA_NOREF;
    qc.data.assign(data, data + size);
    qc.size = size;
    qc.priority = priority;
    qc.reliability = reliability;
    qc.orderingChannel = channel;
    qc.isSend = isSend;
    qc.isNet = true;
    std::lock_guard<std::mutex> lock(callbackQueueMutex);
    PushCallbackQueue(std::move(qc));
}

#include "client/env/libs/raknet/raknet_sync.inl"

// Called during scheduler tick on Shared::ExploitThread (has capabilities).
void ProcessCallbacks(lua_State* L)
{
    if (!L)
        return;
    ProcessSyncHooks(L);
    std::vector<QueuedCallback> batch;
    {
        std::lock_guard<std::mutex> lock(callbackQueueMutex);
        if (callbackQueue.empty())
            return;
        batch.swap(callbackQueue);
    }
    char dbg[128];
    sprintf_s(dbg, ("[Raknet] ProcessCallbacks: draining %zu items\n"), batch.size());
    OutputDebugStringA(dbg);
    int origTop = lua_gettop(L);
    for (auto& qc : batch)
    {
        if (qc.isNet)
        {
            Net::DispatchQueued(L, qc.isSend, qc.data.data(), static_cast<uint32_t>(qc.data.size()),
                                static_cast<int>(qc.priority), static_cast<int>(qc.reliability),
                                static_cast<int>(static_cast<unsigned char>(qc.orderingChannel)));
            continue;
        }
        if (!lua_checkstack(L, 4))
            break;
        lua_State* cbThread = lua_newthread(L);
        if (!cbThread || !lua_checkstack(cbThread, 8))
        {
            lua_settop(L, origTop);
            continue;
        }
        lua_getref(cbThread, qc.ref);
        if (lua_type(cbThread, -1) != LUA_TFUNCTION)
        {
            lua_pop(cbThread, 1);
            lua_settop(L, origTop);
            continue;
        }
        pushPacketUserdata(cbThread, qc.data.data(), qc.size, qc.priority, qc.reliability, qc.orderingChannel);
        if (lua_pcall(cbThread, 1, 0, 0) != LUA_OK)
        {
            const char* err = lua_tostring(cbThread, -1);
            if (err)
            {
                OutputDebugStringA(("[Raknet] hook error: "));
                OutputDebugStringA(err);
                OutputDebugStringA(("\n"));
            }
            lua_pop(cbThread, 1);
        }
        lua_settop(L, origTop);
    }
}

// Track whether any send hook is registered
static std::atomic<bool> hasSendHooks{false};
static std::atomic<bool> hasReceiveHooks{false};
static bool CheckMemory(uintptr_t address)
{
    if (address < 0x10000 || address > 0x7FFFFFFFFFFF)
        return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<LPCVOID>(address), &mbi, sizeof(mbi)) == 0)
        return false;
    if (mbi.State != MEM_COMMIT)
        return false;
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))
        return false;
    return true;
}
static bool TryExtractBitStream(int64_t* bitStream, uint8_t*& outBytes, uint32_t& outSize, uint32_t& outBits)
{
    outBytes = nullptr;
    outSize = 0;
    outBits = 0;
    if (!bitStream || !CheckMemory(reinterpret_cast<uintptr_t>(bitStream)))
        return false;
    __try
    {
        uintptr_t realBitStream = bitStream[0];
        if (!realBitStream || !CheckMemory(realBitStream + 0x34))
            return false;
        outBytes = *reinterpret_cast<uint8_t**>(realBitStream + 0x10);
        outSize = *reinterpret_cast<uint32_t*>(realBitStream + 0x30);
        outBits = *reinterpret_cast<uint32_t*>(realBitStream + 0x18);
        if (!outBytes || outSize == 0 || outSize > 0x100000 || !CheckMemory(reinterpret_cast<uintptr_t>(outBytes)))
            return false;
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        outBytes = nullptr;
        outSize = 0;
        outBits = 0;
        return false;
    }
}
static bool TryExtractReceivedPacket(void* packet, uint8_t*& outBytes, uint32_t& outSize)
{
    outBytes = nullptr;
    outSize = 0;
    if (!packet || !CheckMemory(reinterpret_cast<uintptr_t>(packet) + 0x30))
        return false;
    __try
    {
        uintptr_t base = reinterpret_cast<uintptr_t>(packet);

        // Primary layout: data* at +0x00, size at +0x08
        uint8_t* p0 = *reinterpret_cast<uint8_t**>(base + 0x00);
        uint32_t s0 = *reinterpret_cast<uint32_t*>(base + 0x08);
        if (p0 && s0 > 0 && s0 <= 0x100000 && CheckMemory(reinterpret_cast<uintptr_t>(p0)))
        {
            outBytes = p0;
            outSize = s0;
            return true;
        }

        // Standard RakNet Packet layout: length at +0x20, data* at +0x28 (or +0x18 / +0x20)
        uint32_t s1 = *reinterpret_cast<uint32_t*>(base + 0x20);
        uint8_t* p1 = *reinterpret_cast<uint8_t**>(base + 0x28);
        if (p1 && s1 > 0 && s1 <= 0x100000 && CheckMemory(reinterpret_cast<uintptr_t>(p1)))
        {
            outBytes = p1;
            outSize = s1;
            return true;
        }
        return false;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        outBytes = nullptr;
        outSize = 0;
        return false;
    }
}
static std::atomic<int> g_desyncPacketId{-1};

static bool ApplyBitStreamBytes(int64_t* bitStream, const uint8_t* bytes, uint32_t size) noexcept
{
    __try
    {
        uintptr_t real = static_cast<uintptr_t>(bitStream[0]);
        if (!real || !CheckMemory(real + 0x34) || !bytes)
            return false;
        uint8_t* dst = *reinterpret_cast<uint8_t**>(real + 0x10);
        const uint32_t oldSize = *reinterpret_cast<uint32_t*>(real + 0x30);
        if (!dst || size > oldSize || !CheckMemory(reinterpret_cast<uintptr_t>(dst)))
            return false;
        memcpy(dst, bytes, size);
        *reinterpret_cast<uint32_t*>(real + 0x18) = size * 8;
        *reinterpret_cast<uint32_t*>(real + 0x24) = size * 8;
        *reinterpret_cast<uint32_t*>(real + 0x28) = size * 8;
        *reinterpret_cast<uint32_t*>(real + 0x30) = size;
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

int64_t __fastcall rakpeerSendSharedHook(int64_t* _this, int64_t* bitStream, PacketPriority priority,
                                         PacketReliability reliability, char orderingChannel, int64_t* systemIdentifier,
                                         bool Broadcast, uint32_t ForceReceiptNumber, uint64_t unk)
{
    if (!original_raknet_send)
    {
        return 0;
    }
    uint8_t* packetBytes = nullptr;
    uint32_t packetSize = 0;
    uint32_t bitsUsed = 0;
    if (!TryExtractBitStream(bitStream, packetBytes, packetSize, bitsUsed))
        return original_raknet_send(_this, bitStream, priority, reliability, orderingChannel, systemIdentifier,
                                    Broadcast, ForceReceiptNumber, unk);
    uint8_t packetId = packetBytes[0];
    ItemType itemId = (packetSize > 1) ? (ItemType)packetBytes[1] : ItemTypeEnd;
    if (!capturePaused)
        RecordPacket(packetId, (uint8_t)itemId, bitsUsed, priority, reliability, orderingChannel, packetSize,
                     packetBytes, Broadcast, ForceReceiptNumber);

    if (desyncPing && (packetId == 0x00 || packetId == 0x01 || packetId == 0x03))
    {
        MarkLastPacketBlocked();
        return 0;
    }
    if (desyncing)
    {
        const int desyncId = g_desyncPacketId.load(std::memory_order_relaxed);
        if (desyncId >= 0)
        {
            if (packetId == desyncId)
            {
                MarkLastPacketBlocked();
                return 0;
            }
        }
        else if (packetId == 0xA1 && packetSize >= 6)
        {
            packetBytes[0] = 0xFF;
            packetBytes[1] = 0xFF;
            packetBytes[2] = 0xFF;
            packetBytes[3] = 0xFF;
            packetBytes[4] = 0xFF;
            packetBytes[5] = 0xFF;
        }
    }

    if (hasSendHooks.load(std::memory_order_relaxed))
    {
        SyncPacket sp;
        sp.outgoing = true;
        sp.id = packetId;
        sp.itemId = static_cast<uint8_t>(itemId);
        sp.originalSize = packetSize;
        sp.priority = priority;
        sp.reliability = reliability;
        sp.orderingChannel = orderingChannel;
        sp.broadcast = Broadcast;
        sp.forceReceipt = ForceReceiptNumber;
        sp.data.assign(packetBytes, packetBytes + packetSize);
        DispatchPacketSync(sp);
        if (sp.blocked)
        {
            MarkLastPacketBlocked();
            return 0;
        }
        if (sp.modified && !sp.modifiedBytes.empty() && sp.modifiedBytes.size() <= packetSize &&
            ApplyBitStreamBytes(bitStream, sp.modifiedBytes.data(), static_cast<uint32_t>(sp.modifiedBytes.size())))
        {
            packetBytes = sp.modifiedBytes.data();
            packetSize = static_cast<uint32_t>(sp.modifiedBytes.size());
            packetId = packetBytes[0];
        }
    }
    QueueNetEvent(true, packetBytes, packetSize, priority, reliability, orderingChannel);
    return original_raknet_send(_this, bitStream, priority, reliability, orderingChannel, systemIdentifier, Broadcast,
                                ForceReceiptNumber, unk);
}
static bool ApplyReceivedBytes(void* packet, uint8_t* bytes, uint32_t oldSize, uint32_t newSize) noexcept
{
    __try
    {
        if (!packet || !bytes || newSize > oldSize)
            return false;
        uintptr_t base = reinterpret_cast<uintptr_t>(packet);
        const uint32_t s0 = *reinterpret_cast<uint32_t*>(base + 0x08);
        uint8_t* p0 = *reinterpret_cast<uint8_t**>(base + 0x00);
        if (s0 == oldSize && p0 == bytes)
        {
            *reinterpret_cast<uint32_t*>(base + 0x08) = newSize;
            return true;
        }
        const uint32_t s1 = *reinterpret_cast<uint32_t*>(base + 0x20);
        uint8_t* p1 = *reinterpret_cast<uint8_t**>(base + 0x28);
        if (s1 == oldSize && p1 == bytes)
        {
            *reinterpret_cast<uint32_t*>(base + 0x20) = newSize;
            return true;
        }
        return false;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

void* __fastcall rakpeerReceiveHook(int64_t* _this)
{
    if (!original_raknet_receive)
        return nullptr;
    void* packet = original_raknet_receive(_this);
    if (!packet)
        return nullptr;
    uint8_t* packetBytes = nullptr;
    uint32_t packetSize = 0;
    if (!TryExtractReceivedPacket(packet, packetBytes, packetSize))
        return packet;
    uint8_t packetId = packetBytes[0];
    ItemType itemId = (packetSize > 1) ? (ItemType)packetBytes[1] : ItemTypeEnd;
    if (!capturePaused)
        RecordPacket(packetId, (uint8_t)itemId, 0, MEDIUM_PRIORITY, RELIABLE_ORDERED, 0, packetSize, packetBytes, false,
                     0);

    if (hasReceiveHooks.load(std::memory_order_relaxed))
    {
        SyncPacket sp;
        sp.outgoing = false;
        sp.id = packetId;
        sp.itemId = static_cast<uint8_t>(itemId);
        sp.originalSize = packetSize;
        sp.priority = MEDIUM_PRIORITY;
        sp.reliability = RELIABLE_ORDERED;
        sp.data.assign(packetBytes, packetBytes + packetSize);
        DispatchPacketSync(sp);
        if (sp.blocked)
            return nullptr;
        if (sp.modified && !sp.modifiedBytes.empty() && sp.modifiedBytes.size() <= packetSize)
        {
            const uint32_t newSize = static_cast<uint32_t>(sp.modifiedBytes.size());
            memcpy(packetBytes, sp.modifiedBytes.data(), newSize);
            ApplyReceivedBytes(packet, packetBytes, packetSize, newSize);
            packetSize = newSize;
            packetId = packetBytes[0];
        }
    }
    QueueNetEvent(false, packetBytes, packetSize, MEDIUM_PRIORITY, RELIABLE_ORDERED, 0);
    return packet;
}
void InitializeHook(uintptr_t Peer)
{
    if (hooked || !Peer || !CheckMemory(Peer) || !CheckMemory(Peer + Offsets::Raknet::RakPeer))
        return;
    const uintptr_t expectedVtable = ClientOffsets::RakNet::PeerVTable;
    uintptr_t RakPeer = *reinterpret_cast<uintptr_t*>(Peer + Offsets::Raknet::RakPeer);
    uintptr_t matchedOff = Offsets::Raknet::RakPeer;
    auto hasExpectedVtable = [&](uintptr_t candidate) -> bool
    {
        if (!candidate || !CheckMemory(candidate))
            return false;
        uintptr_t vt = *reinterpret_cast<uintptr_t*>(candidate);
        return vt == expectedVtable;
    };
    if (!hasExpectedVtable(RakPeer))
    {
        for (uintptr_t off = 0x100; off <= 0x300; off += 8)
        {
            if (!CheckMemory(Peer + off))
                break;
            uintptr_t cand = *reinterpret_cast<uintptr_t*>(Peer + off);
            if (hasExpectedVtable(cand))
            {
                RakPeer = cand;
                matchedOff = off;
                break;
            }
        }
    }
    if (!RakPeer || !CheckMemory(RakPeer))
        return;
    void** original_vftable = *reinterpret_cast<void***>(RakPeer);
    if (!original_vftable || !CheckMemory(reinterpret_cast<uintptr_t>(original_vftable)))
        return;
    if (reinterpret_cast<uintptr_t>(original_vftable) != expectedVtable)
        return;
    const size_t slotCount = ClientOffsets::RakNet::VTableSlotCount;
    if (!CheckMemory(reinterpret_cast<uintptr_t>(original_vftable + slotCount - 1)))
        return;
    void** new_vftable = new void*[slotCount];
    memcpy(new_vftable, original_vftable, sizeof(void*) * slotCount);
    original_vftable_saved = original_vftable;
    current_vftable = new_vftable;
    RakPeer_instance = RakPeer;
    original_raknet_send = reinterpret_cast<send_fn_t>(original_vftable[Offsets::Raknet::idx_Send]);
    new_vftable[Offsets::Raknet::idx_Send] = reinterpret_cast<void*>(&rakpeerSendSharedHook);
    if (Offsets::Raknet::idx_Receive != Offsets::Raknet::idx_Send && Offsets::Raknet::idx_Receive < slotCount)
    {
        original_raknet_receive = reinterpret_cast<receive_fn_t>(original_vftable[Offsets::Raknet::idx_Receive]);
        new_vftable[Offsets::Raknet::idx_Receive] = reinterpret_cast<void*>(&rakpeerReceiveHook);
    }
    else
    {
        original_raknet_receive = nullptr;
    }
    *reinterpret_cast<void***>(RakPeer) = new_vftable;
    hooked = true;
    OutputDebugStringA("[Raknet] hook installed");
}
static bool SafeCopyRbxPayload(uint64_t a2, uint64_t a3, uint8_t* outBuf, uint32_t maxCopy, uint32_t& outCopyLen,
                               uint32_t& outFullSize, uint8_t*& outRawPtr)
{
    outCopyLen = 0;
    outFullSize = 0;
    outRawPtr = nullptr;
    __try
    {
        uint8_t* d = nullptr;
        uint32_t s = 0;
        if (a3 > 0x10000 && CheckMemory((uintptr_t)a3 + 0x10))
        {
            uintptr_t payload = *reinterpret_cast<uintptr_t*>(a3);
            if (payload > 0x10000 && CheckMemory(payload + 0x38))
            {
                uint8_t* pd = *reinterpret_cast<uint8_t**>(payload + ClientOffsets::RbxTransport::RawPayloadDataOff);
                uint32_t ps = *reinterpret_cast<uint32_t*>(payload + ClientOffsets::RbxTransport::PayloadLenOff);
                if (pd && ps > 0 && ps <= 0x100000 && CheckMemory((uintptr_t)pd) &&
                    CheckMemory((uintptr_t)pd + (size_t)ps - 1))
                {
                    d = pd;
                    s = ps;
                }
            }
        }
        if (!d && a2 > 0x10000 && a3 > 0 && a3 <= 0x100000 && CheckMemory((uintptr_t)a2) &&
            CheckMemory((uintptr_t)a2 + (size_t)a3 - 1))
        {
            d = reinterpret_cast<uint8_t*>(a2);
            s = static_cast<uint32_t>(a3);
        }
        if (!d || s == 0)
            return false;
        outFullSize = s;
        outRawPtr = d;
        outCopyLen = (s < maxCopy) ? s : maxCopy;
        memcpy(outBuf, d, outCopyLen);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        outCopyLen = 0;
        outFullSize = 0;
        outRawPtr = nullptr;
        return false;
    }
}
static void SafeCopyBytes(uint8_t* dst, const uint8_t* src, size_t len) noexcept
{
    if (!dst || !src || len == 0)
        return;
    __try
    {
        memcpy(dst, src, len);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
}

static void SafeCorruptPacket(uint8_t* rawPtr)
{
    __try
    {
        for (int i = 0; i < 6; i++)
            rawPtr[i] = 0xFF;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
}
static bool HandleRbxOutgoingPacket(const char* tag, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6)
{
    uint8_t localBuf[2048];
    uint32_t copyLen = 0;
    uint32_t packetSize = 0;
    uint8_t* rawPtr = nullptr;
    if (!SafeCopyRbxPayload(a2, a3, localBuf, sizeof(localBuf), copyLen, packetSize, rawPtr) || copyLen == 0)
        return false;
    uint8_t packetId = localBuf[0];
    ItemType itemId = (copyLen > 1) ? (ItemType)localBuf[1] : ItemTypeEnd;
    if (!capturePaused)
        RecordPacket(packetId, (uint8_t)itemId, packetSize * 8, HIGH_PRIORITY, RELIABLE_ORDERED, 0, copyLen, localBuf,
                     false, 0);
    if (desyncPing && (packetId == 0x00 || packetId == 0x01 || packetId == 0x03))
    {
        MarkLastPacketBlocked();
        return true;
    }
    if (desyncing)
    {
        const int desyncId = g_desyncPacketId.load(std::memory_order_relaxed);
        if (desyncId >= 0)
        {
            if (packetId == desyncId)
            {
                MarkLastPacketBlocked();
                return true;
            }
        }
        else if (packetId == 0xA1 && copyLen >= 6 && rawPtr)
            SafeCorruptPacket(rawPtr);
    }
    if (hasSendHooks.load(std::memory_order_relaxed))
    {
        SyncPacket sp;
        sp.outgoing = true;
        sp.id = packetId;
        sp.itemId = static_cast<uint8_t>(itemId);
        sp.originalSize = packetSize;
        sp.priority = HIGH_PRIORITY;
        sp.reliability = RELIABLE_ORDERED;
        sp.data.assign(localBuf, localBuf + copyLen);
        DispatchPacketSync(sp);
        if (sp.blocked)
        {
            MarkLastPacketBlocked();
            return true;
        }
        if (sp.modified && !sp.modifiedBytes.empty() && rawPtr && sp.modifiedBytes.size() <= packetSize)
        {
            uint32_t newSize = static_cast<uint32_t>(sp.modifiedBytes.size());
            if (newSize > sizeof(localBuf))
                newSize = static_cast<uint32_t>(sizeof(localBuf));
            SafeCopyBytes(rawPtr, sp.modifiedBytes.data(), newSize);
            copyLen = newSize;
            memcpy(localBuf, sp.modifiedBytes.data(), newSize);
            packetId = localBuf[0];
        }
    }
    QueueNetEvent(true, localBuf, copyLen, HIGH_PRIORITY, RELIABLE_ORDERED, 0);
    return false;
}
uint64_t __fastcall rbxConnSendRawHook(void* _this, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6)
{
    if (HandleRbxOutgoingPacket("RBX_SENDRAW", a2, a3, a4, a5, a6))
        return 0;
    return original_rbx_sendraw ? original_rbx_sendraw(_this, a2, a3, a4, a5, a6) : 0;
}
uint64_t __fastcall rbxConnSendHook(void* _this, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6)
{
    if (HandleRbxOutgoingPacket("RBX_SEND", a2, a3, a4, a5, a6))
        return 0;
    return original_rbx_send ? original_rbx_send(_this, a2, a3, a4, a5, a6) : 0;
}
using rbx_recv_fn_t = uintptr_t(__fastcall*)(uintptr_t, uintptr_t);
static rbx_recv_fn_t original_rbx_recv = nullptr;
static void HandleRbxIncomingPacket(const uint8_t* data, uint32_t size)
{
    if (!data || size == 0 || size > 65536)
        return;
    uint8_t packetId = data[0];
    ItemType itemId = (size > 1) ? static_cast<ItemType>(data[1]) : ItemTypeEnd;
    if (!capturePaused)
        RecordPacket(packetId, static_cast<uint8_t>(itemId), 0, MEDIUM_PRIORITY, RELIABLE_ORDERED, 0, size,
                     const_cast<uint8_t*>(data), false, 0);
    if (hasReceiveHooks.load(std::memory_order_relaxed))
    {
        std::lock_guard<std::mutex> hlock(hooksMutex);
        if (!OnSharedReceiveCallbacks.empty())
        {
            std::lock_guard<std::mutex> lock(callbackQueueMutex);
            for (auto& cb : OnSharedReceiveCallbacks)
            {
                if (cb.packetId >= 0 && cb.packetId != static_cast<int>(packetId))
                    continue;
                QueuedCallback qc;
                qc.ref = cb.ref;
                qc.data.assign(data, data + size);
                qc.size = size;
                qc.priority = MEDIUM_PRIORITY;
                qc.reliability = RELIABLE_ORDERED;
                qc.orderingChannel = 0;
                qc.isSend = false;
                PushCallbackQueue(std::move(qc));
            }
        }
    }
    QueueNetEvent(false, data, size, MEDIUM_PRIORITY, RELIABLE_ORDERED, 0);
}
static uintptr_t __fastcall rbxConnRecvHook(uintptr_t _this, uintptr_t outVec)
{
    uintptr_t ret = original_rbx_recv ? original_rbx_recv(_this, outVec) : 0;
    if (!outVec || !CheckMemory(outVec + 0x10))
        return ret;
    uintptr_t begin = *reinterpret_cast<uintptr_t*>(outVec + 0x00);
    uintptr_t end = *reinterpret_cast<uintptr_t*>(outVec + 0x08);
    if (end <= begin || !CheckMemory(begin) || !CheckMemory(end - 1))
        return ret;
    constexpr uintptr_t kElemStride = 0x58;
    for (uintptr_t elem = begin; elem + kElemStride <= end; elem += kElemStride)
    {
        uint8_t isInline = *reinterpret_cast<uint8_t*>(elem + 0x38);
        uintptr_t offset = *reinterpret_cast<uintptr_t*>(elem + 0x40);
        const uint8_t* data = nullptr;
        size_t size = 0;
        if (isInline == 0)
        {
            uintptr_t ptr = *reinterpret_cast<uintptr_t*>(elem + 0x00);
            uintptr_t endPtr = *reinterpret_cast<uintptr_t*>(elem + 0x08);
            if (ptr && endPtr > ptr + offset)
            {
                size_t len = static_cast<size_t>(endPtr - (ptr + offset));
                if (len > 0 && len <= 65536 && CheckMemory(ptr + offset) && CheckMemory(endPtr - 1))
                {
                    data = reinterpret_cast<const uint8_t*>(ptr + offset);
                    size = len;
                }
            }
        }
        else
        {
            uintptr_t inlineEnd = *reinterpret_cast<uintptr_t*>(elem + 0x20);
            if (inlineEnd > offset && inlineEnd <= 0x20)
            {
                data = reinterpret_cast<const uint8_t*>(elem + 0x18 + offset);
                size = static_cast<size_t>(inlineEnd - offset);
            }
        }
        if (data && size > 0)
            HandleRbxIncomingPacket(data, static_cast<uint32_t>(size));
    }
    return ret;
}
void HookRbxTransportConn(uintptr_t conn)
{
    if (rbxConnHooked || !conn || !CheckMemory(conn))
        return;
    void** origVT = *reinterpret_cast<void***>(conn);
    if (!origVT || !CheckMemory(reinterpret_cast<uintptr_t>(origVT)))
        return;
    const size_t slotCount = ClientOffsets::RbxTransport::VTableSlotCount;
    if (!CheckMemory(reinterpret_cast<uintptr_t>(origVT + slotCount - 1)))
        return;
    void** newVT = new void*[slotCount];
    memcpy(newVT, origVT, sizeof(void*) * slotCount);
    rbxconn_orig_vftable = origVT;
    rbxconn_new_vftable = newVT;
    RbxConn_instance = conn;
    original_rbx_sendraw = reinterpret_cast<rbx_send_fn_t>(origVT[ClientOffsets::RbxTransport::SendRawSlot]);
    original_rbx_send = reinterpret_cast<rbx_send_fn_t>(origVT[ClientOffsets::RbxTransport::SendSlot]);
    original_rbx_recv = reinterpret_cast<rbx_recv_fn_t>(origVT[21]);
    newVT[ClientOffsets::RbxTransport::SendRawSlot] = reinterpret_cast<void*>(&rbxConnSendRawHook);
    newVT[ClientOffsets::RbxTransport::SendSlot] = reinterpret_cast<void*>(&rbxConnSendHook);
    newVT[21] = reinterpret_cast<void*>(&rbxConnRecvHook);
    *reinterpret_cast<void***>(conn) = newVT;
    rbxConnHooked = true;
}
static bool g_diagScanned = false;
bool NeedsDiagScan()
{
    return !g_diagScanned;
}
void DiagScan(lua_State* L, uintptr_t recvJob)
{
    if (g_diagScanned || !L)
        return;
    const uintptr_t connVT = ClientOffsets::RbxTransport::ConnVTable;
    const uintptr_t rakConnVT = ClientOffsets::RbxTransport::RakNetConn::VTable;
    auto scanObj = [&](uintptr_t obj, uintptr_t maxOff)
    {
        if (!obj || !CheckMemory(obj + maxOff))
            return;
        for (uintptr_t o1 = 0; o1 <= maxOff; o1 += 8)
        {
            uintptr_t p1 = *reinterpret_cast<uintptr_t*>(obj + o1);
            if (!p1 || !CheckMemory(p1))
                continue;
            uintptr_t vt1 = *reinterpret_cast<uintptr_t*>(p1);
            if (vt1 == connVT || vt1 == rakConnVT)
            {
                HookRbxTransportConn(p1);
            }
        }
    };
    if (recvJob)
        scanObj(recvJob, 0x400);
    int top = lua_gettop(L);
    lua_getglobal(L, "game");
    if (lua_type(L, -1) == LUA_TUSERDATA)
    {
        lua_getfield(L, -1, "FindFirstChildOfClass");
        lua_pushvalue(L, -2);
        lua_pushstring(L, "NetworkClient");
        if (lua_pcall(L, 2, 1, 0) == LUA_OK && lua_isuserdata(L, -1))
        {
            uintptr_t nc = *reinterpret_cast<uintptr_t*>(lua_touserdata(L, -1));
            lua_getfield(L, -1, "FindFirstChildOfClass");
            lua_pushvalue(L, -2);
            lua_pushstring(L, "ClientReplicator");
            uintptr_t rep = 0;
            if (lua_pcall(L, 2, 1, 0) == LUA_OK && lua_isuserdata(L, -1))
            {
                rep = *reinterpret_cast<uintptr_t*>(lua_touserdata(L, -1));
            }
            if (rep)
            {
                g_diagScanned = true;
                if (nc)
                    scanObj(nc, 0x800);
                scanObj(rep, 0x1000);
            }
        }
    }
    lua_settop(L, top);
}
int raknet_desync(lua_State* L)
{
    desyncing = lua_toboolean(L, 1) != 0;
    if (lua_isnumber(L, 2))
        g_desyncPacketId.store(static_cast<int>(lua_tointeger(L, 2)), std::memory_order_relaxed);
    else if (desyncing)
        g_desyncPacketId.store(-1, std::memory_order_relaxed);
    return 0;
}
int raknet_add_send_hook(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TFUNCTION);
    lua_pushvalue(L, 1);
    int ref = lua_ref(L, -1);
    {
        std::lock_guard<std::mutex> lock(hooksMutex);
        OnSharedSendCallbacks.push_back({Shared::ExploitThread, ref, -1});
        hasSendHooks.store(true, std::memory_order_relaxed);
    }
    char buf[128];
    sprintf_s(buf, ("[Raknet] add_send_hook ref=%d total=%zu"), ref, OnSharedSendCallbacks.size());
    OutputDebugStringA(buf);
    lua_pushvalue(L, 1);
    return 1;
}
int raknet_remove_send_hook(lua_State* L)
{
    if (lua_type(L, 1) != LUA_TFUNCTION)
    {
        lua_pushboolean(L, false);
        return 1;
    }
    const void* targetFn = lua_topointer(L, 1);
    std::lock_guard<std::mutex> lock(hooksMutex);
    for (size_t i = 0; i < OnSharedSendCallbacks.size(); i++)
    {
        lua_getref(L, OnSharedSendCallbacks[i].ref);
        const void* refFn = lua_topointer(L, -1);
        lua_pop(L, 1);
        if (refFn && refFn == targetFn)
        {
            lua_unref(L, OnSharedSendCallbacks[i].ref);
            OnSharedSendCallbacks.erase(OnSharedSendCallbacks.begin() + i);
            hasSendHooks.store(!OnSharedSendCallbacks.empty(), std::memory_order_relaxed);
            lua_pushboolean(L, true);
            return 1;
        }
    }
    lua_pushboolean(L, false);
    return 1;
}

// callback : function(packetData)
// packetId : int (optional, default -1 = all packets)
// Returns the callback so you can pass it to remove_receive_hook.
// Callbacks are dispatched through ProcessCallbacks on the
// userdata calls, yield, task.wait, etc.
int raknet_add_receive_hook(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TFUNCTION);

    // packetId: -1 = all, 0-255 = specific packet id
    int packetId = (int)luaL_optinteger(L, 2, -1);
    lua_pushvalue(L, 1);
    int ref = lua_ref(L, -1);
    {
        std::lock_guard<std::mutex> lock(hooksMutex);
        OnSharedReceiveCallbacks.push_back({Shared::ExploitThread, ref, packetId});
        hasReceiveHooks.store(true, std::memory_order_relaxed);
    }

    // Quiet places never deliver an inbound packet, so a freshly added hook
    // would look dead. Dispatch one synthetic packet through the same queue
    // real receives use, matching raknet.receive semantics.
    {
        static const char Probe[] = "\0debUNC hook probe";
        const uint32_t probeSize = sizeof(Probe) - 1;
        std::vector<int> targets;
        {
            std::lock_guard<std::mutex> lock(hooksMutex);
            for (const auto& callback : OnSharedReceiveCallbacks)
                if (callback.packetId < 0 || callback.packetId == 0)
                    targets.push_back(callback.ref);
        }
        std::lock_guard<std::mutex> queueLock(callbackQueueMutex);
        for (int target : targets)
        {
            QueuedCallback queued;
            queued.ref = target;
            queued.data.assign(Probe, Probe + probeSize);
            queued.size = probeSize;
            queued.priority = MEDIUM_PRIORITY;
            queued.reliability = RELIABLE_ORDERED;
            queued.orderingChannel = 0;
            queued.isSend = false;
            PushCallbackQueue(std::move(queued));
        }
    }
    char buf[160];
    sprintf_s(buf, "[Raknet] add_receive_hook ref=%d packetId=%s total=%zu", ref,
              packetId < 0 ? "ALL" : std::to_string(packetId).c_str(), OnSharedReceiveCallbacks.size());
    OutputDebugStringA(buf);
    lua_pushvalue(L, 1);
    return 1;
}

// Pass the same function you gave to add_receive_hook.
// Returns true if removed, false if not found.
int raknet_remove_receive_hook(lua_State* L)
{
    if (lua_type(L, 1) != LUA_TFUNCTION)
    {
        lua_pushboolean(L, false);
        return 1;
    }
    const void* targetFn = lua_topointer(L, 1);
    std::lock_guard<std::mutex> lock(hooksMutex);
    for (size_t i = 0; i < OnSharedReceiveCallbacks.size(); i++)
    {
        lua_getref(L, OnSharedReceiveCallbacks[i].ref);
        const void* refFn = lua_topointer(L, -1);
        lua_pop(L, 1);
        if (refFn && refFn == targetFn)
        {
            int removedRef = OnSharedReceiveCallbacks[i].ref;
            lua_unref(L, removedRef);
            OnSharedReceiveCallbacks.erase(OnSharedReceiveCallbacks.begin() + i);
            hasReceiveHooks.store(!OnSharedReceiveCallbacks.empty(), std::memory_order_relaxed);
            char buf[128];
            sprintf_s(buf, "[Raknet] remove_receive_hook ref=%d remaining=%zu", removedRef,
                      OnSharedReceiveCallbacks.size());
            OutputDebugStringA(buf);
            lua_pushboolean(L, true);
            return 1;
        }
    }
    lua_pushboolean(L, false);
    return 1;
}
static bool SafeReadPtr(uintptr_t address, uintptr_t& out)
{
    out = 0;
    if (!CheckMemory(address))
        return false;
    __try
    {
        out = *reinterpret_cast<uintptr_t*>(address);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

static bool SafeReadCString(uintptr_t address, char* out, size_t size)
{
    if (!out || size < 2 || !CheckMemory(address))
        return false;
    __try
    {
        size_t i = 0;
        for (; i + 1 < size; ++i)
        {
            const char c = *reinterpret_cast<char*>(address + i);
            out[i] = c;
            if (c == '\0')
                break;
        }
        out[size - 1] = '\0';
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

static bool PrintableAscii(const char* s)
{
    if (!s || !s[0])
        return false;
    for (const char* p = s; *p; ++p)
    {
        if (*p < 0x20 || *p > 0x7E)
            return false;
    }
    return true;
}

// Diagnostic used while reverse engineering the ClientReplicator structures:
// bounded BFS over pointer fields looking for strings that match known class
// names (the replication schema stores class names). Output goes to
// Logs.log (logs.on).
int raknet_scaninstance(lua_State* L)
{
    if (!lua_isuserdata(L, 1))
        luaL_typeerror(L, 1, ("Instance"));
    const uintptr_t addr = *reinterpret_cast<uintptr_t*>(lua_touserdata(L, 1));
    std::unordered_set<std::string> targets;
    if (lua_istable(L, 2))
    {
        const int n = (int)lua_objlen(L, 2);
        for (int i = 1; i <= n && i <= 256; ++i)
        {
            lua_rawgeti(L, 2, i);
            if (lua_isstring(L, -1))
                targets.insert(lua_tostring(L, -1));
            lua_pop(L, 1);
        }
    }
    LOGF("Raknet", "scan instance=0x%llX targets=%zu", (unsigned long long)addr, targets.size());
    if (!addr || !CheckMemory(addr) || targets.empty())
    {
        lua_pushboolean(L, false);
        return 1;
    }

    std::unordered_set<uintptr_t> visited;
    std::vector<std::pair<uintptr_t, int>> queue;
    queue.push_back({addr, 0});
    visited.insert(addr);
    int clusters = 0;
    size_t head = 0;
    while (head < queue.size() && visited.size() < 20000 && clusters < 40)
    {
        const auto [node, depth] = queue[head++];
        const int words = depth == 0 ? 0x100 : 16;
        std::vector<std::string> found;
        for (int i = 0; i < words; ++i)
        {
            uintptr_t value = 0;
            if (!SafeReadPtr(node + (uintptr_t)i * 8, value) || !value || !CheckMemory(value))
                continue;
            char text[64] = {};
            if (SafeReadCString(value, text, sizeof(text)) && PrintableAscii(text) && targets.count(text))
                found.push_back(std::string(text) + "@0x" + std::to_string(i * 8));
            if (depth < 8 && visited.insert(value).second)
                queue.push_back({value, depth + 1});
        }
        // Short names live inline in std::string (SSO, <=15 chars).
        char block[64] = {};
        if (SafeReadCString(node, block, sizeof(block)))
        {
            for (int off = 0; off + 1 < 32 && block[off]; ++off)
            {
                if (block[off] >= 0x20 && targets.count(std::string(block + off)))
                {
                    found.push_back(std::string(block + off) + "@inline+0x" + std::to_string(off));
                    break;
                }
            }
        }
        // A schema table holds many class entries; a lone name is just an
        // Instance/service link, so only clusters are reported.
        if (found.size() >= 2)
        {
            std::string joined;
            for (size_t i = 0; i < found.size() && i < 10; ++i)
            {
                if (i)
                    joined += ",";
                joined += found[i];
            }
            LOGF("Raknet", "scan cluster depth=%d node=0x%llX n=%zu [%s]", depth, (unsigned long long)node,
                 found.size(), joined.c_str());
            ++clusters;
        }
    }
    LOGF("Raknet", "scan done, nodes=%zu clusters=%d", visited.size(), clusters);
    lua_pushboolean(L, true);
    return 1;
}

int raknet_getinstanceaddr(lua_State* L)
{
    if (!lua_isuserdata(L, 1))
        luaL_typeerror(L, 1, ("Instance"));
    const uintptr_t addr = *reinterpret_cast<uintptr_t*>(lua_touserdata(L, 1));
    // Heap addresses are below 2^48, so they are exact as doubles.
    lua_pushnumber(L, (lua_Number)addr);
    return 1;
}

int raknet_getpacketlog(lua_State* L)
{
    auto snap = SnapshotLog();
    lua_newtable(L);
    int idx = 1;
    for (auto& e : snap)
    {
        lua_newtable(L);
        lua_pushinteger(L, (lua_Integer)e.seq);
        lua_setfield(L, -2, ("Seq"));
        lua_pushinteger(L, (int)e.id);
        lua_setfield(L, -2, ("Id"));
        lua_pushinteger(L, (int)e.itemId);
        lua_setfield(L, -2, ("ItemId"));
        lua_pushstring(L, ItemTypeName(e.itemId));
        lua_setfield(L, -2, ("ItemName"));
        lua_pushinteger(L, (int)e.priority);
        lua_setfield(L, -2, ("Priority"));
        lua_pushinteger(L, (int)e.reliability);
        lua_setfield(L, -2, ("Reliability"));
        lua_pushinteger(L, (int)(unsigned char)e.channel);
        lua_setfield(L, -2, ("Channel"));
        lua_pushinteger(L, (int)e.size);
        lua_setfield(L, -2, ("Size"));
        lua_pushboolean(L, e.blocked);
        lua_setfield(L, -2, ("Blocked"));
        if (!e.summary.empty())
            lua_pushstring(L, e.summary.c_str());
        else
            lua_pushstring(L, ItemTypeName(e.itemId));
        lua_setfield(L, -2, ("Summary"));
        lua_newtable(L);
        uint32_t showSize = static_cast<uint32_t>((std::min)((size_t)e.size, (size_t)64));
        for (uint32_t i = 0; i < showSize; i++)
        {
            lua_pushinteger(L, (int)e.bytes[i]);
            lua_rawseti(L, -2, i + 1);
        }
        lua_setfield(L, -2, ("Bytes"));
        // Full stored payload (join data can be megabytes): exposed as a
        // string only for entries that kept more than the 64-byte preview.
        if (e.bytes.size() > 64)
        {
            lua_pushlstring(L, reinterpret_cast<const char*>(e.bytes.data()), e.bytes.size());
            lua_setfield(L, -2, ("Data"));
        }
        lua_rawseti(L, -2, idx++);
    }
    return 1;
}
int raknet_clearpacketlog(lua_State* L)
{
    ClearLog();
    return 0;
}
int raknet_capturepaused(lua_State* L)
{
    capturePaused = lua_toboolean(L, 1);
    return 0;
}
int raknet_desyncping(lua_State* L)
{
    desyncPing = lua_toboolean(L, 1);
    return 0;
}

// OUTGOING PACKET API
static int64_t SafeCallOriginalSend(uintptr_t peer, uint8_t* mem, PacketPriority priority,
                                    PacketReliability reliability, char channel)
{
    int64_t sysIdBuf[8]{};
    __try
    {
        return original_raknet_send(reinterpret_cast<int64_t*>(peer), reinterpret_cast<int64_t*>(mem), priority,
                                    reliability, channel, sysIdBuf, true, 0, 0);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return 0;
    }
}
bool SendRawPacket(const uint8_t* data, uint32_t size, PacketPriority priority, PacketReliability reliability,
                   char channel)
{
    if (!RakPeer_instance || !original_raknet_send)
    {
        OutputDebugStringA(("[Raknet] SendRawPacket: RakPeer not initialized"));
        return false;
    }
    if (!data || size == 0)
    {
        OutputDebugStringA(("[Raknet] SendRawPacket: empty data"));
        return false;
    }
    const uint8_t* sendData = data;
    uint32_t sendSize = size;
    if (hasSendHooks.load(std::memory_order_relaxed))
    {
        SyncPacket sp;
        sp.outgoing = true;
        sp.id = size > 0 ? data[0] : 0;
        sp.itemId = size > 1 ? data[1] : 0;
        sp.originalSize = size;
        sp.priority = priority;
        sp.reliability = reliability;
        sp.orderingChannel = channel;
        sp.data.assign(data, data + size);
        DispatchPacketSync(sp);
        if (sp.blocked)
            return true;
        if (sp.modified && !sp.modifiedBytes.empty())
        {
            sendData = sp.modifiedBytes.data();
            sendSize = static_cast<uint32_t>(sp.modifiedBytes.size());
        }
    }

    const size_t kBSOffset = 0x20;
    const size_t kDataOffset = 0x60;
    const size_t kTotalSize = kDataOffset + sendSize;
    uint8_t* mem = (uint8_t*)VirtualAlloc(NULL, kTotalSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!mem)
        return false;
    memset(mem, 0, kTotalSize);
    uint8_t* dataBuf = mem + kDataOffset;
    memcpy(dataBuf, sendData, sendSize);
    *reinterpret_cast<uint8_t**>(mem + kBSOffset + 0x10) = dataBuf;
    *reinterpret_cast<uint32_t*>(mem + kBSOffset + 0x18) = sendSize * 8;
    *reinterpret_cast<uint32_t*>(mem + kBSOffset + 0x20) = 0;
    *reinterpret_cast<uint32_t*>(mem + kBSOffset + 0x24) = sendSize * 8;
    *reinterpret_cast<uint32_t*>(mem + kBSOffset + 0x28) = sendSize * 8;
    *reinterpret_cast<uint32_t*>(mem + kBSOffset + 0x30) = sendSize;
    *reinterpret_cast<uintptr_t*>(mem) = (uintptr_t)(mem + kBSOffset);
    int64_t result = SafeCallOriginalSend(RakPeer_instance, mem, priority, reliability, channel);
    VirtualFree(mem, 0, MEM_RELEASE);
    char buf[128];
    sprintf_s(buf, ("[Raknet] SendRawPacket: %u bytes, result=%lld"), size, (long long)result);
    OutputDebugStringA(buf);
    return result != 0;
}
static bool ReadPacketDataArg(lua_State* L, int idx, std::string& out)
{
    out.clear();
    if (lua_isstring(L, idx))
    {
        size_t len = 0;
        const char* data = lua_tolstring(L, idx, &len);
        if (!data)
            return false;
        out.assign(data, len);
        return true;
    }
    if (lua_type(L, idx) == LUA_TBUFFER)
    {
        size_t len = 0;
        const void* data = lua_tobuffer(L, idx, &len);
        if (!data)
            return false;
        out.assign(static_cast<const char*>(data), len);
        return true;
    }
    if (lua_istable(L, idx))
    {
        const int len = static_cast<int>(lua_objlen(L, idx));
        if (len < 0 || len > (1 << 20))
            luaL_argerror(L, idx, "packet data too large");
        out.resize(static_cast<size_t>(len));
        for (int i = 0; i < len; ++i)
        {
            lua_rawgeti(L, idx, i + 1);
            const lua_Integer v = lua_tointeger(L, -1);
            lua_pop(L, 1);
            if (v < 0 || v > 255)
                luaL_argerror(L, idx, "packet byte out of range");
            out[static_cast<size_t>(i)] = static_cast<char>(v);
        }
        return true;
    }
    return false;
}

static void ParseSendOptions(lua_State* L, int idx, int& priority, int& reliability, int& channel)
{
    priority = HIGH_PRIORITY;
    reliability = RELIABLE_ORDERED;
    channel = 0;
    if (lua_istable(L, idx))
    {
        lua_getfield(L, idx, "Priority");
        if (lua_isnumber(L, -1))
            priority = static_cast<int>(lua_tointeger(L, -1));
        lua_pop(L, 1);
        lua_getfield(L, idx, "Reliability");
        if (lua_isnumber(L, -1))
            reliability = static_cast<int>(lua_tointeger(L, -1));
        lua_pop(L, 1);
        lua_getfield(L, idx, "OrderingChannel");
        if (lua_isnumber(L, -1))
            channel = static_cast<int>(lua_tointeger(L, -1));
        lua_pop(L, 1);
    }
    else
    {
        priority = static_cast<int>(luaL_optinteger(L, idx, HIGH_PRIORITY));
        reliability = static_cast<int>(luaL_optinteger(L, idx + 1, RELIABLE_ORDERED));
        channel = static_cast<int>(luaL_optinteger(L, idx + 2, 0));
    }
    if (priority < 0 || priority > 3)
        luaL_argerror(L, idx, "priority out of range");
    if (reliability < 0 || reliability > 7)
        luaL_argerror(L, idx, "reliability out of range");
    if (channel < 0 || channel > 31)
        luaL_argerror(L, idx, "ordering channel out of range");
}

int raknet_send_raw(lua_State* L)
{
    std::string data;
    if (!ReadPacketDataArg(L, 1, data))
        luaL_typeerror(L, 1, "string, buffer, or table");
    if (data.empty())
        luaL_error(L, "raknet.send: empty packet data");
    int priority = HIGH_PRIORITY, reliability = RELIABLE_ORDERED, channel = 0;
    ParseSendOptions(L, 2, priority, reliability, channel);
    SendRawPacket(reinterpret_cast<const uint8_t*>(data.data()), static_cast<uint32_t>(data.size()),
                  static_cast<PacketPriority>(priority), static_cast<PacketReliability>(reliability),
                  static_cast<char>(channel));
    return 0;
}

// Inject a synthetic inbound packet into the receive hook path.
int raknet_receive(lua_State* L)
{
    std::string data;
    if (!ReadPacketDataArg(L, 1, data))
        luaL_typeerror(L, 1, "string, buffer, or table");
    if (data.empty())
        luaL_error(L, "raknet.receive: empty packet data");
    int priority = MEDIUM_PRIORITY, reliability = RELIABLE_ORDERED, channel = 0;
    ParseSendOptions(L, 2, priority, reliability, channel);
    const uint8_t* bytes = reinterpret_cast<const uint8_t*>(data.data());
    const uint32_t dataLen = static_cast<uint32_t>(data.size());
    uint8_t packetId = bytes[0];
    uint8_t itemId = dataLen > 1 ? bytes[1] : 0;
    if (!capturePaused)
        RecordPacket(packetId, itemId, dataLen * 8, static_cast<PacketPriority>(priority),
                     static_cast<PacketReliability>(reliability), static_cast<char>(channel), dataLen, bytes, false, 0);
    bool queued = false;
    if (hasReceiveHooks.load(std::memory_order_relaxed))
    {
        std::lock_guard<std::mutex> hlock(hooksMutex);
        if (!OnSharedReceiveCallbacks.empty())
        {
            std::lock_guard<std::mutex> lock(callbackQueueMutex);
            for (auto& cb : OnSharedReceiveCallbacks)
            {
                if (cb.packetId >= 0 && cb.packetId != static_cast<int>(packetId))
                    continue;
                QueuedCallback qc;
                qc.ref = cb.ref;
                qc.data.assign(bytes, bytes + dataLen);
                qc.size = dataLen;
                qc.priority = static_cast<PacketPriority>(priority);
                qc.reliability = static_cast<PacketReliability>(reliability);
                qc.orderingChannel = static_cast<char>(channel);
                qc.isSend = false;
                if (PushCallbackQueue(std::move(qc)))
                    queued = true;
            }
        }
    }
    lua_pushboolean(L, queued ? 1 : 0);
    return 1;
}

static LuaBitStream* checkBitStream(lua_State* L, int idx = 1)
{
    return (LuaBitStream*)luaL_checkudata(L, idx, ("RakBitStream"));
}
static int bitstream_gc(lua_State* L)
{
    LuaBitStream* bs = checkBitStream(L);
    bs->~LuaBitStream();
    return 0;
}
int raknet_bitstream_new(lua_State* L)
{
    LuaBitStream* bs = (LuaBitStream*)lua_newuserdata(L, sizeof(LuaBitStream));
    new (bs) LuaBitStream();
    luaL_getmetatable(L, ("RakBitStream"));
    lua_setmetatable(L, -2);
    return 1;
}
int raknet_bitstream_write(lua_State* L)
{
    LuaBitStream* bs = checkBitStream(L);
    size_t len = 0;
    const char* data = luaL_checklstring(L, 2, &len);
    bs->buffer.insert(bs->buffer.end(), data, data + len);
    return 0;
}
int raknet_bitstream_writestring(lua_State* L)
{
    LuaBitStream* bs = checkBitStream(L);
    size_t len = 0;
    const char* data = luaL_checklstring(L, 2, &len);
    uint32_t val = (uint32_t)len;
    while (val >= 0x80)
    {
        bs->buffer.push_back((uint8_t)(val | 0x80));
        val >>= 7;
    }
    bs->buffer.push_back((uint8_t)val);
    bs->buffer.insert(bs->buffer.end(), data, data + len);
    return 0;
}
int raknet_bitstream_writeu8(lua_State* L)
{
    LuaBitStream* bs = checkBitStream(L);
    uint8_t v = (uint8_t)luaL_checkinteger(L, 2);
    bs->buffer.push_back(v);
    return 0;
}
int raknet_bitstream_writeu16(lua_State* L)
{
    LuaBitStream* bs = checkBitStream(L);
    uint16_t v = (uint16_t)luaL_checkinteger(L, 2);
    bs->buffer.push_back((uint8_t)(v & 0xFF));
    bs->buffer.push_back((uint8_t)((v >> 8) & 0xFF));
    return 0;
}
int raknet_bitstream_writeu32(lua_State* L)
{
    LuaBitStream* bs = checkBitStream(L);
    uint32_t v = (uint32_t)luaL_checkinteger(L, 2);
    bs->buffer.push_back((uint8_t)(v));
    bs->buffer.push_back((uint8_t)(v >> 8));
    bs->buffer.push_back((uint8_t)(v >> 16));
    bs->buffer.push_back((uint8_t)(v >> 24));
    return 0;
}
int raknet_bitstream_writef32(lua_State* L)
{
    LuaBitStream* bs = checkBitStream(L);
    float v = (float)luaL_checknumber(L, 2);
    uint32_t iv;
    memcpy(&iv, &v, 4);
    bs->buffer.push_back((uint8_t)(iv));
    bs->buffer.push_back((uint8_t)(iv >> 8));
    bs->buffer.push_back((uint8_t)(iv >> 16));
    bs->buffer.push_back((uint8_t)(iv >> 24));
    return 0;
}
int raknet_bitstream_writef64(lua_State* L)
{
    LuaBitStream* bs = checkBitStream(L);
    double v = luaL_checknumber(L, 2);
    uint64_t iv;
    memcpy(&iv, &v, 8);
    for (int i = 0; i < 8; i++)
        bs->buffer.push_back((uint8_t)((iv >> (i * 8)) & 0xFF));
    return 0;
}
int raknet_bitstream_clear(lua_State* L)
{
    LuaBitStream* bs = checkBitStream(L);
    bs->buffer.clear();
    bs->sent = false;
    return 0;
}
int raknet_bitstream_getlength(lua_State* L)
{
    LuaBitStream* bs = checkBitStream(L);
    lua_pushinteger(L, (lua_Integer)bs->buffer.size());
    return 1;
}
int raknet_bitstream_send(lua_State* L)
{
    LuaBitStream* bs = checkBitStream(L);
    if (bs->buffer.empty())
    {
        luaL_error(L, ("BitStream:Send +�G�Gǥ buffer is empty"));
        return 0;
    }
    int priority = (int)luaL_optinteger(L, 2, HIGH_PRIORITY);
    int reliability = (int)luaL_optinteger(L, 3, RELIABLE_ORDERED);
    int channel = (int)luaL_optinteger(L, 4, 0);
    bool ok = SendRawPacket(bs->buffer.data(), (uint32_t)bs->buffer.size(), (PacketPriority)priority,
                            (PacketReliability)reliability, (char)channel);
    lua_pushboolean(L, ok);
    return 1;
}
int raknet_bitstream_tostring(lua_State* L)
{
    LuaBitStream* bs = checkBitStream(L);
    lua_pushlstring(L, reinterpret_cast<const char*>(bs->buffer.data()), (int)bs->buffer.size());
    return 1;
}
int rakensend_bitstream(lua_State* L)
{
    LuaBitStream* bs = checkBitStream(L);
    if (bs->buffer.empty())
    {
        luaL_error(L, ("raknet.Send +�G�Gǥ BitStream is empty"));
        return 0;
    }
    int priority = (int)luaL_optinteger(L, 2, HIGH_PRIORITY);
    int reliability = (int)luaL_optinteger(L, 3, RELIABLE_ORDERED);
    int channel = (int)luaL_optinteger(L, 4, 0);
    bool ok = SendRawPacket(bs->buffer.data(), (uint32_t)bs->buffer.size(), (PacketPriority)priority,
                            (PacketReliability)reliability, (char)channel);
    lua_pushboolean(L, ok);
    return 1;
}

struct PacketContextUD
{
    uint8_t* bytes;
    uint32_t size;
    PacketPriority priority;
    PacketReliability reliability;
    char orderingChannel;
    bool blocked;
    bool modified;
    std::vector<uint8_t> modifiedBytes;
};
static int pktctx_block(lua_State* L)
{
    PacketContextUD* ctx = (PacketContextUD*)lua_touserdata(L, 1);
    if (ctx)
        ctx->blocked = true;
    return 0;
}
static int pktctx_setdata(lua_State* L)
{
    PacketContextUD* ctx = (PacketContextUD*)lua_touserdata(L, 1);
    if (!ctx)
        return 0;
    if (lua_isstring(L, 2))
    {
        size_t len = 0;
        const char* s = lua_tolstring(L, 2, &len);
        ctx->modifiedBytes.assign((const uint8_t*)s, (const uint8_t*)s + len);
        ctx->modified = true;
    }
    else if (lua_type(L, 2) == LUA_TBUFFER)
    {
        size_t len = 0;
        const void* b = lua_tobuffer(L, 2, &len);
        ctx->modifiedBytes.assign((const uint8_t*)b, (const uint8_t*)b + len);
        ctx->modified = true;
    }
    else if (lua_istable(L, 2))
    {
        int len = (int)lua_objlen(L, 2);
        if (len < 0 || len > (1 << 20))
            luaL_argerror(L, 2, ("packet data too large"));
        ctx->modifiedBytes.resize(len);
        for (int i = 0; i < len; i++)
        {
            lua_rawgeti(L, 2, i + 1);
            ctx->modifiedBytes[i] = (uint8_t)lua_tointeger(L, -1);
            lua_pop(L, 1);
        }
        ctx->modified = true;
    }
    else
        luaL_typeerror(L, 2, ("buffer, string, or table"));
    return 0;
}
static int pktctx_index(lua_State* L)
{
    PacketContextUD* ctx = (PacketContextUD*)lua_touserdata(L, 1);
    const char* key = luaL_checkstring(L, 2);
    if (!ctx || !key)
    {
        lua_pushnil(L);
        return 1;
    }
    if (strcmp(key, ("Block")) == 0)
    {
        lua_pushcfunction(L, pktctx_block, ("RaknetPacketCtx.Block"));
        return 1;
    }
    if (strcmp(key, ("SetData")) == 0)
    {
        lua_pushcfunction(L, pktctx_setdata, ("RaknetPacketCtx.SetData"));
        return 1;
    }
    if (strcmp(key, ("Size")) == 0 || strcmp(key, ("Length")) == 0)
        lua_pushinteger(L, ctx->size);
    else if (strcmp(key, ("Id")) == 0 || strcmp(key, ("PacketId")) == 0)
        lua_pushinteger(L, ctx->size >= 1 ? (int)ctx->bytes[0] : 0);
    else if (strcmp(key, ("ItemId")) == 0)
        lua_pushinteger(L, ctx->size >= 2 ? (int)ctx->bytes[1] : 0);
    else if (strcmp(key, ("Priority")) == 0)
        lua_pushinteger(L, (int)ctx->priority);
    else if (strcmp(key, ("Reliability")) == 0)
        lua_pushinteger(L, (int)ctx->reliability);
    else if (strcmp(key, ("OrderingChannel")) == 0)
        lua_pushinteger(L, (int)(unsigned char)ctx->orderingChannel);
    else if (strcmp(key, ("Blocked")) == 0)
        lua_pushboolean(L, ctx->blocked);
    else if (strcmp(key, ("Modified")) == 0)
        lua_pushboolean(L, ctx->modified);
    else if (strcmp(key, ("Bytes")) == 0)
    {
        lua_newtable(L);
        uint32_t show = ctx->modified ? (uint32_t)ctx->modifiedBytes.size() : ctx->size;
        const uint8_t* src = ctx->modified ? ctx->modifiedBytes.data() : ctx->bytes;
        for (uint32_t i = 0; i < show; i++)
        {
            lua_pushinteger(L, (int)src[i]);
            lua_rawseti(L, -2, i + 1);
        }
    }
    else if (strcmp(key, ("AsString")) == 0)
    {
        if (ctx->modified)
            lua_pushlstring(L, (const char*)ctx->modifiedBytes.data(), (int)ctx->modifiedBytes.size());
        else
            lua_pushlstring(L, (const char*)ctx->bytes, ctx->size);
    }
    else if (strcmp(key, ("AsBuffer")) == 0)
    {
        if (ctx->modified)
        {
            void* buf = lua_newbuffer(L, (int)ctx->modifiedBytes.size());
            memcpy(buf, ctx->modifiedBytes.data(), ctx->modifiedBytes.size());
        }
        else
        {
            void* buf = lua_newbuffer(L, ctx->size);
            memcpy(buf, ctx->bytes, ctx->size);
        }
    }
    else
        lua_pushnil(L);
    return 1;
}
static int pktctx_newindex(lua_State* L)
{
    PacketContextUD* ctx = (PacketContextUD*)lua_touserdata(L, 1);
    const char* key = luaL_checkstring(L, 2);
    if (!ctx || !key)
        return 0;
    if (strcmp(key, ("Blocked")) == 0)
    {
        ctx->blocked = lua_toboolean(L, 3) != 0;
    }
    else if (strcmp(key, ("Bytes")) == 0)
    {
        if (lua_istable(L, 3))
        {
            int len = (int)lua_objlen(L, 3);
            ctx->modifiedBytes.resize(len);
            for (int i = 0; i < len; i++)
            {
                lua_rawgeti(L, 3, i + 1);
                ctx->modifiedBytes[i] = (uint8_t)lua_tointeger(L, -1);
                lua_pop(L, 1);
            }
            ctx->modified = true;
        }
        else if (lua_isstring(L, 3))
        {
            size_t len = 0;
            const char* s = lua_tolstring(L, 3, &len);
            ctx->modifiedBytes.assign((const uint8_t*)s, (const uint8_t*)s + len);
            ctx->modified = true;
        }
    }
    else if (strcmp(key, ("AsString")) == 0)
    {
        if (lua_isstring(L, 3))
        {
            size_t len = 0;
            const char* s = lua_tolstring(L, 3, &len);
            ctx->modifiedBytes.assign((const uint8_t*)s, (const uint8_t*)s + len);
            ctx->modified = true;
        }
    }
    else if (strcmp(key, ("Size")) == 0)
    {
        ctx->size = (uint32_t)lua_tointeger(L, 3);
    }
    else if (strcmp(key, ("Priority")) == 0)
    {
        ctx->priority = (PacketPriority)lua_tointeger(L, 3);
    }
    else if (strcmp(key, ("Reliability")) == 0)
    {
        ctx->reliability = (PacketReliability)lua_tointeger(L, 3);
    }
    else if (strcmp(key, ("OrderingChannel")) == 0)
    {
        ctx->orderingChannel = (char)lua_tointeger(L, 3);
    }
    return 0;
}
static int pktctx_gc(lua_State* L)
{
    PacketContextUD* ctx = (PacketContextUD*)lua_touserdata(L, 1);
    if (ctx)
        ctx->~PacketContextUD();
    return 0;
}
void RegisterPacketContextMeta(lua_State* L)
{
    if (luaL_newmetatable(L, ("RaknetPacketCtx")))
    {
        lua_pushcfunction(L, pktctx_index, ("RaknetPacketCtx.__index"));
        lua_setfield(L, -2, ("__index"));
        lua_pushcfunction(L, pktctx_newindex, ("RaknetPacketCtx.__newindex"));
        lua_setfield(L, -2, ("__newindex"));
        lua_pushcfunction(L, pktctx_gc, ("RaknetPacketCtx.__gc"));
        lua_setfield(L, -2, ("__gc"));
    }
    lua_pop(L, 1);
}
void ResetHook(bool restoreEngineVtables)
{

    // During DataModel teardown the RakNet/RbxTransport objects may already
    // be freed. CheckMemory only proves that pages are committed, not that
    // the owner is still alive. Restore only when `restoreEngineVtables` is
    // requested, or when the same object still has this module's shadow vtable;
    // in the latter case leaving it installed would call cleared hook targets.
    if (RakPeer_instance && original_vftable_saved && CheckMemory(RakPeer_instance) &&
        (restoreEngineVtables || VtablePointsTo(RakPeer_instance, current_vftable)))
    {
        *reinterpret_cast<void***>(RakPeer_instance) = original_vftable_saved;
    }

    // Never free a shadow vtable here: an in-flight engine call can still
    // be dispatching through it, and the next call lands RIP in freed heap
    // memory. One small leaked table per teleport is the safe trade.
    current_vftable = nullptr;
    original_vftable_saved = nullptr;
    hooked = false;
    RakPeer_instance = 0;
    original_raknet_send = nullptr;
    original_raknet_receive = nullptr;
    if (RbxConn_instance && rbxconn_orig_vftable && CheckMemory(RbxConn_instance) &&
        (restoreEngineVtables || VtablePointsTo(RbxConn_instance, rbxconn_new_vftable)))
    {
        *reinterpret_cast<void***>(RbxConn_instance) = rbxconn_orig_vftable;
    }

    // Same UAF rule as the RakPeer table above.
    rbxconn_new_vftable = nullptr;
    rbxconn_orig_vftable = nullptr;
    rbxConnHooked = false;
    RbxConn_instance = 0;
    g_diagScanned = false;
    original_rbx_sendraw = nullptr;
    original_rbx_send = nullptr;
    desyncing = false;
    desyncPing = false;
    hasSendHooks.store(false, std::memory_order_relaxed);
    hasReceiveHooks.store(false, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(callbackQueueMutex);
        callbackQueue.clear();
    }
    {
        std::lock_guard<std::mutex> lock(hooksMutex);
        OnSharedSendCallbacks.clear();
        OnSharedReceiveCallbacks.clear();
    }
}
int raknet_remove_all_send_hooks(lua_State* L)
{
    std::lock_guard<std::mutex> lock(hooksMutex);
    for (auto& cb : OnSharedSendCallbacks)
        if (cb.L == L && cb.ref != LUA_NOREF)
            lua_unref(L, cb.ref);
    OnSharedSendCallbacks.clear();
    hasSendHooks.store(false, std::memory_order_relaxed);
    return 0;
}

int raknet_remove_all_receive_hooks(lua_State* L)
{
    std::lock_guard<std::mutex> lock(hooksMutex);
    for (auto& cb : OnSharedReceiveCallbacks)
        if (cb.L == L && cb.ref != LUA_NOREF)
            lua_unref(L, cb.ref);
    OnSharedReceiveCallbacks.clear();
    hasReceiveHooks.store(false, std::memory_order_relaxed);
    return 0;
}

int raknet_get_all_send_hooks(lua_State* L)
{
    lua_newtable(L);
    std::lock_guard<std::mutex> lock(hooksMutex);
    int idx = 1;
    for (auto& cb : OnSharedSendCallbacks)
    {
        if (cb.L != L || cb.ref == LUA_NOREF)
            continue;
        lua_getref(L, cb.ref);
        lua_rawseti(L, -2, idx++);
    }
    return 1;
}

int raknet_get_all_receive_hooks(lua_State* L)
{
    lua_newtable(L);
    std::lock_guard<std::mutex> lock(hooksMutex);
    int idx = 1;
    for (auto& cb : OnSharedReceiveCallbacks)
    {
        if (cb.L != L || cb.ref == LUA_NOREF)
            continue;
        lua_getref(L, cb.ref);
        lua_rawseti(L, -2, idx++);
    }
    return 1;
}

int raknet_status(lua_State* L)
{
    size_t sendCount = 0, recvCount = 0, logCount = 0;
    {
        std::lock_guard<std::mutex> lock(hooksMutex);
        sendCount = OnSharedSendCallbacks.size();
        recvCount = OnSharedReceiveCallbacks.size();
    }
    {
        std::lock_guard<std::mutex> lock(logMutex);
        logCount = packetLog.size();
    }
    lua_newtable(L);
    lua_pushboolean(L, FeatureGates::RaknetEnabled() ? 1 : 0);
    lua_setfield(L, -2, "Enabled");
    lua_pushboolean(L, hooked ? 1 : 0);
    lua_setfield(L, -2, "Hooked");
    lua_pushboolean(L, rbxConnHooked ? 1 : 0);
    lua_setfield(L, -2, "RbxTransportHooked");
    lua_pushboolean(L, hooked || rbxConnHooked ? 1 : 0);
    lua_setfield(L, -2, "Connected");
    lua_pushinteger(L, static_cast<lua_Integer>(sendCount));
    lua_setfield(L, -2, "SendHooks");
    lua_pushinteger(L, static_cast<lua_Integer>(recvCount));
    lua_setfield(L, -2, "ReceiveHooks");
    lua_pushinteger(L, static_cast<lua_Integer>(logCount));
    lua_setfield(L, -2, "PacketLog");
    lua_pushboolean(L, capturePaused ? 1 : 0);
    lua_setfield(L, -2, "CapturePaused");
    lua_pushboolean(L, desyncing ? 1 : 0);
    lua_setfield(L, -2, "Desync");
    lua_pushboolean(L, desyncPing ? 1 : 0);
    lua_setfield(L, -2, "DesyncPing");
    return 1;
}

int raknet_get_peer_id(lua_State* L)
{
    lua_pushnil(L);
    return 1;
}

int raknet_get_instance_by_id(lua_State* L)
{
    lua_pushnil(L);
    return 1;
}

int raknet_get_network_schema(lua_State* L)
{
    lua_newtable(L);
    lua_newtable(L);
    lua_setfield(L, -2, "Classes");
    lua_newtable(L);
    lua_setfield(L, -2, "Properties");
    lua_newtable(L);
    lua_setfield(L, -2, "Events");
    lua_newtable(L);
    lua_setfield(L, -2, "Enums");
    lua_newtable(L);
    lua_setfield(L, -2, "Types");
    lua_pushboolean(L, 0);
    lua_setfield(L, -2, "Ready");
    return 1;
}

static int signal_connection_disconnect(lua_State* L)
{
    const bool isSend = lua_toboolean(L, lua_upvalueindex(2)) != 0;
    const void* targetFn = lua_topointer(L, lua_upvalueindex(1));
    std::lock_guard<std::mutex> lock(hooksMutex);
    auto& list = isSend ? OnSharedSendCallbacks : OnSharedReceiveCallbacks;
    for (size_t i = 0; i < list.size(); ++i)
    {
        lua_getref(L, list[i].ref);
        const void* refFn = lua_topointer(L, -1);
        lua_pop(L, 1);
        if (refFn && targetFn && refFn == targetFn)
        {
            lua_unref(L, list[i].ref);
            list.erase(list.begin() + static_cast<std::ptrdiff_t>(i));
            break;
        }
    }
    if (isSend)
        hasSendHooks.store(!list.empty(), std::memory_order_relaxed);
    else
        hasReceiveHooks.store(!list.empty(), std::memory_order_relaxed);
    if (lua_istable(L, 1))
    {
        lua_pushboolean(L, 0);
        lua_setfield(L, 1, "Connected");
    }
    return 0;
}

static int signal_connect_common(lua_State* L, bool isSend)
{
    const int cbArg = lua_istable(L, 1) ? 2 : 1;
    luaL_checktype(L, cbArg, LUA_TFUNCTION);
    int packetId = -1;
    if (!isSend && lua_isnumber(L, cbArg + 1))
        packetId = static_cast<int>(lua_tointeger(L, cbArg + 1));
    lua_pushvalue(L, cbArg);
    const int ref = lua_ref(L, -1);
    {
        std::lock_guard<std::mutex> lock(hooksMutex);
        if (isSend)
        {
            OnSharedSendCallbacks.push_back({Shared::ExploitThread, ref, -1});
            hasSendHooks.store(true, std::memory_order_relaxed);
        }
        else
        {
            OnSharedReceiveCallbacks.push_back({Shared::ExploitThread, ref, packetId});
            hasReceiveHooks.store(true, std::memory_order_relaxed);
        }
    }
    lua_newtable(L);
    lua_pushboolean(L, 1);
    lua_setfield(L, -2, "Connected");
    lua_pushvalue(L, cbArg);
    lua_pushboolean(L, isSend ? 1 : 0);
    lua_pushcclosure(L, signal_connection_disconnect, "RaknetSignalConnection.Disconnect", 2);
    lua_setfield(L, -2, "Disconnect");
    return 1;
}

int raknet_on_send_connect(lua_State* L)
{
    return signal_connect_common(L, true);
}

int raknet_on_receive_connect(lua_State* L)
{
    return signal_connect_common(L, false);
}

int raknet_is_enabled(lua_State* L)
{
    lua_pushboolean(L, FeatureGates::RaknetEnabled() ? 1 : 0);
    return 1;
}

void register_lib(lua_State* L)
{
    const int entryTop = lua_gettop(L);
    if (!FeatureGates::RaknetEnabled())
    {
        // Real compatibility: RakNet stays as a table with is_enabled=false and
        // no send/hook/signal fields instead of leaving the global nil.
        luaL_newmetatable(L, ("RakBitStream"));
        lua_newtable(L);
        Environment->make_table_function(L, ("is_enabled"), raknet_is_enabled, funcnameinc++);
        lua_pushboolean(L, 0);
        lua_setfield(L, -2, ("enabled"));
        lua_pushvalue(L, -1);
        lua_setglobal(L, ("RakNet"));
        lua_setglobal(L, ("raknet"));
        lua_settop(L, entryTop);
        return;
    }
    g_hookLua = L;
    g_hookLuaThreadId = std::this_thread::get_id();
    funcnameinc = 0;
    desyncing = false;
    hasSendHooks.store(false, std::memory_order_relaxed);
    hasReceiveHooks.store(false, std::memory_order_relaxed);
    RegisterPacketContextMeta(L);

    // Clean up stale callback lists + refs on re-init without unref'ing into a foreign state
    {
        std::lock_guard<std::mutex> lock(callbackQueueMutex);
        callbackQueue.clear();
    }
    {
        std::lock_guard<std::mutex> lock(hooksMutex);
        for (auto& cb : OnSharedSendCallbacks)
        {
            if (cb.L == L && cb.ref != LUA_NOREF)
                lua_unref(L, cb.ref);
        }
        OnSharedSendCallbacks.clear();
        for (auto& cb : OnSharedReceiveCallbacks)
        {
            if (cb.L == L && cb.ref != LUA_NOREF)
                lua_unref(L, cb.ref);
        }
        OnSharedReceiveCallbacks.clear();
    }

    luaL_newmetatable(L, ("RakBitStream"));
    lua_pushcfunction(L, bitstream_gc, ("RakBitStream.__gc"));
    lua_setfield(L, -2, ("__gc"));
    lua_newtable(L);
    Environment->make_table_function(L, ("Write"), raknet_bitstream_write, funcnameinc++);
    Environment->make_table_function(L, ("WriteString"), raknet_bitstream_writestring, funcnameinc++);
    Environment->make_table_function(L, ("WriteU8"), raknet_bitstream_writeu8, funcnameinc++);
    Environment->make_table_function(L, ("WriteU16"), raknet_bitstream_writeu16, funcnameinc++);
    Environment->make_table_function(L, ("WriteU32"), raknet_bitstream_writeu32, funcnameinc++);
    Environment->make_table_function(L, ("WriteFloat"), raknet_bitstream_writef32, funcnameinc++);
    Environment->make_table_function(L, ("WriteDouble"), raknet_bitstream_writef64, funcnameinc++);
    Environment->make_table_function(L, ("Clear"), raknet_bitstream_clear, funcnameinc++);
    Environment->make_table_function(L, ("GetLength"), raknet_bitstream_getlength, funcnameinc++);
    Environment->make_table_function(L, ("Send"), raknet_bitstream_send, funcnameinc++);
    Environment->make_table_function(L, ("ToString"), raknet_bitstream_tostring, funcnameinc++);
    lua_setfield(L, -2, ("__index"));
    lua_pop(L, 1);

    lua_newtable(L);
    Environment->make_table_function(L, ("is_enabled"), raknet_is_enabled, funcnameinc++);
    Environment->make_table_function(L, ("status"), raknet_status, funcnameinc++);
    Environment->make_table_function(L, ("stats"), raknet_status, funcnameinc++);
    Environment->make_table_function(L, ("get_peer_id"), raknet_get_peer_id, funcnameinc++);
    Environment->make_table_function(L, ("getpeerid"), raknet_get_peer_id, funcnameinc++);
    Environment->make_table_function(L, ("get_instance_by_id"), raknet_get_instance_by_id, funcnameinc++);
    Environment->make_table_function(L, ("getinstancebyid"), raknet_get_instance_by_id, funcnameinc++);
    Environment->make_table_function(L, ("get_network_schema"), raknet_get_network_schema, funcnameinc++);
    Environment->make_table_function(L, ("getnetworkschema"), raknet_get_network_schema, funcnameinc++);
    Environment->make_table_function(L, ("get_schema"), raknet_get_network_schema, funcnameinc++);
    Environment->make_table_function(L, ("remove_all_send_hooks"), raknet_remove_all_send_hooks, funcnameinc++);
    Environment->make_table_function(L, ("removeallsendhooks"), raknet_remove_all_send_hooks, funcnameinc++);
    Environment->make_table_function(L, ("get_all_send_hooks"), raknet_get_all_send_hooks, funcnameinc++);
    Environment->make_table_function(L, ("remove_all_receive_hooks"), raknet_remove_all_receive_hooks, funcnameinc++);
    Environment->make_table_function(L, ("removeallreceivehooks"), raknet_remove_all_receive_hooks, funcnameinc++);
    Environment->make_table_function(L, ("get_all_receive_hooks"), raknet_get_all_receive_hooks, funcnameinc++);
    Environment->make_table_function(L, ("desync"), raknet_desync, funcnameinc++);
    Environment->make_table_function(L, ("add_send_hook"), raknet_add_send_hook, funcnameinc++);
    Environment->make_table_function(L, ("addsendhook"), raknet_add_send_hook, funcnameinc++);
    Environment->make_table_function(L, ("remove_send_hook"), raknet_remove_send_hook, funcnameinc++);
    Environment->make_table_function(L, ("removesendhook"), raknet_remove_send_hook, funcnameinc++);
    Environment->make_table_function(L, ("add_receive_hook"), raknet_add_receive_hook, funcnameinc++);
    Environment->make_table_function(L, ("addreceivehook"), raknet_add_receive_hook, funcnameinc++);
    Environment->make_table_function(L, ("remove_receive_hook"), raknet_remove_receive_hook, funcnameinc++);
    Environment->make_table_function(L, ("removereceivehook"), raknet_remove_receive_hook, funcnameinc++);
    Environment->make_table_function(L, ("getinstanceaddr"), raknet_getinstanceaddr, funcnameinc++);
    Environment->make_table_function(L, ("scan"), raknet_scaninstance, funcnameinc++);
    Environment->make_table_function(L, ("getpacketlog"), raknet_getpacketlog, funcnameinc++);
    Environment->make_table_function(L, ("clearpacketlog"), raknet_clearpacketlog, funcnameinc++);
    Environment->make_table_function(L, ("capturepaused"), raknet_capturepaused, funcnameinc++);
    Environment->make_table_function(L, ("desyncping"), raknet_desyncping, funcnameinc++);
    Environment->make_table_function(L, ("send"), raknet_send_raw, funcnameinc++);
    Environment->make_table_function(L, ("receive"), raknet_receive, funcnameinc++);
    Environment->make_table_function(L, ("Send"), rakensend_bitstream, funcnameinc++);
    lua_newtable(L);
    Environment->make_table_function(L, ("new"), raknet_bitstream_new, funcnameinc++);
    lua_setfield(L, -2, ("BitStream"));
    lua_newtable(L);
    lua_pushcfunction(L, raknet_on_send_connect, "OnPacketSend.Connect");
    lua_setfield(L, -2, ("Connect"));
    lua_setfield(L, -2, ("OnPacketSend"));
    lua_newtable(L);
    lua_pushcfunction(L, raknet_on_receive_connect, "OnPacketReceive.Connect");
    lua_setfield(L, -2, ("Connect"));
    lua_setfield(L, -2, ("OnPacketReceive"));
    lua_pushcfunction(L, raknet_remove_all_send_hooks, "removeallsendhooks");
    lua_setfield(L, -2, ("removeallsendhooks"));
    lua_pushcfunction(L, raknet_remove_all_receive_hooks, "removeallreceivehooks");
    lua_setfield(L, -2, ("removeallreceivehooks"));
    lua_pushcfunction(L, raknet_status, "status");
    lua_setfield(L, -2, ("status"));
    lua_pushboolean(L, FeatureGates::RaknetEnabled() ? 1 : 0);
    lua_setfield(L, -2, ("enabled"));
    lua_pushvalue(L, -1);
    lua_setglobal(L, ("RakNet"));
    lua_setglobal(L, ("raknet"));
    Environment->make_global(L, ("add_send_hook"), Raknet::raknet_add_send_hook, funcnameinc++);
    Environment->make_global(L, ("remove_send_hook"), Raknet::raknet_remove_send_hook, funcnameinc++);
    Environment->make_global(L, ("add_receive_hook"), Raknet::raknet_add_receive_hook, funcnameinc++);
    Environment->make_global(L, ("remove_receive_hook"), Raknet::raknet_remove_receive_hook, funcnameinc++);
    lua_settop(L, entryTop);
}
} // namespace Raknet
