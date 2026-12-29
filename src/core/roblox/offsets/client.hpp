// version-dad5a61e875c45b3 (0.751.0.7511608) offsets
#pragma once
#include <Windows.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

struct lua_State;

#define REBASE(Address)                                                                                                \
    ((Address) == 0 ? uintptr_t{0} : ((Address) + reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr))))

typedef enum
{
    SUCCESS,
    YIELD,
    ERR
} CoroutineResult;

namespace RBX
{
struct LiveThreadRef
{
    int _Refs;
    char Pad0[0x24];
    lua_State* thread;
    int32_t thread_ref;
    int32_t objectId;
};

struct debugger_result_t
{
    std::int32_t result;
    std::int32_t unk[0x4];
};
} // namespace RBX

namespace ClientOffsets
{
const uintptr_t Print = REBASE(0x1DA7D10);
const uintptr_t RawScheduler = REBASE(0x939FA88);
const uintptr_t OpcodeLookupTable = REBASE(0x77EAA60);
const uintptr_t AppdataInfoState = 0x380;
const uintptr_t AppdataInfo = REBASE(0x151C8E0);
const uintptr_t SingleSurfaceApp = REBASE(0x876F338);
const uintptr_t LuaVMLoad = REBASE(0x200D860);
const uintptr_t FireMouseClick = REBASE(0x4731F50);
const uintptr_t FireRightMouseClick = REBASE(0x47320F0);

const uintptr_t FireMouseHoverEnter = REBASE(0x47334C0);
const uintptr_t FireMouseHoverLeave = REBASE(0x4733660);

const uintptr_t FireTouchInterest = REBASE(0x155F5D0);
const uintptr_t FireProximityPrompt = REBASE(0x3B5D480);

const uintptr_t TaskDefer = REBASE(0x21AC500);

const uintptr_t ScriptContextResume = REBASE(0x20EA610);
const uintptr_t GetScriptVMState = REBASE(0x2019290);
const uintptr_t CastArgs = REBASE(0x1F67860);

namespace InstanceBridge
{
const uintptr_t Push = REBASE(0x1FFDC50);
}

namespace RobloxProperty
{
const uintptr_t GetProperty = REBASE(0x1DEB490);
const uintptr_t KTable = REBASE(0x8A64AC0);
const uintptr_t NameManagerPtr = REBASE(0x8B3B7F0);
const uintptr_t InternPropertyName = REBASE(0x34F7BE0); // ClassDescriptor::HashLookUp(name) -> interned name node
const uintptr_t LookupPropertyName = REBASE(0x34F7FF0);
const uintptr_t OperatorDelete = REBASE(0x4F94A00);
constexpr uintptr_t PropertyMapOffset = 0x1E8;
constexpr uintptr_t NameId = 0x20;
constexpr uint32_t MaxNameId = 0x4000;
} // namespace RobloxProperty

namespace MemberKind
{
constexpr uint32_t Property = 0;
constexpr uint32_t Callback = 4;
} // namespace MemberKind

namespace MemberMap
{
constexpr uintptr_t Capacity = 0x1EC;
constexpr uintptr_t Mask = 0x1F0;
} // namespace MemberMap

namespace CallbackDesc
{
constexpr uintptr_t IsAsync = 0x80;
constexpr uintptr_t InstanceOffset = 0x88;
} // namespace CallbackDesc

namespace CallbackChain
{
constexpr uintptr_t HolderObject = 0x0;
constexpr uintptr_t CaptureObject = 0x10;
constexpr uintptr_t CaptureContext = 0x0;
constexpr uintptr_t ContextLiveRef = 0x10;
constexpr uintptr_t FunctionImpl = 0x10;
constexpr uintptr_t LambdaLiveRef = 0x10;
constexpr uintptr_t LiveRefAlive = 0x10;
constexpr uintptr_t LiveRefThread = 0x28;
constexpr uintptr_t LiveRefValueRef = 0x34;
} // namespace CallbackChain

namespace RobloxThread
{
const uintptr_t IdentityPtr = REBASE(0x8A94788);
const uintptr_t GetTlsPointer = REBASE(0x8840);
const uintptr_t GetCapabilities = REBASE(0x1DED120);
constexpr uintptr_t IdentityStructIdentity = 0x0;
constexpr uintptr_t IdentityStructCapabilities = 0x28;
constexpr uintptr_t IdentityStructCapabilityResolver = 0x30;
} // namespace RobloxThread

namespace Flags
{
const uintptr_t LockViolationInstanceCrash = REBASE(0x870DDC0);
const uintptr_t LockViolationScriptCrash = REBASE(0x86C0290);
const uintptr_t TaskSchedulerTargetFps = REBASE(0x86DDF38);
} // namespace Flags

namespace Bytecode
{
constexpr unsigned OpcodeWireMultiplier = 227;
}

namespace Luau
{
const uintptr_t Luau_Execute = REBASE(0x24F8270);
const uintptr_t LuaO_NilObject = REBASE(0x6C1D328);
const uintptr_t LuaH_DummyNode = REBASE(0x6C1D1E0);
const uintptr_t LuaC_Step = REBASE(0x24E26D0);
const uintptr_t GcStep = REBASE(0x24E2460);
const uintptr_t Freeobj = REBASE(0x24E0D70);
const uintptr_t Luau_Load = REBASE(0x24E5D10);
} // namespace Luau

const uintptr_t LuaD_throw = REBASE(0x24C7B60);
const uintptr_t luaF_freeproto = REBASE(0x2553150);
const uintptr_t luaF_newproto = REBASE(0x2552280);
const uintptr_t luaL_argerrorL = REBASE(0x24D03F0);
const uintptr_t currfuncname = REBASE(0x24D0030);
const uintptr_t luaG_runerrorL = REBASE(0x24E3E90);
const uintptr_t luaO_pushvfstring = REBASE(0x2569520);
const uintptr_t luaD_rawrunprotected = REBASE(0x24C7B30);
const uintptr_t luaA_toobject = REBASE(0x24C1990);
const uintptr_t lua_pushvfstring = REBASE(0x24C2DC0);
const uintptr_t pseudo2addr = REBASE(0x24C18C0);
const uintptr_t lua_clock = REBASE(0x254D490);

namespace LuaError
{
const uintptr_t readonlyerror = REBASE(0x24E33C0);
const uintptr_t methoderror = REBASE(0x24E3380);
const uintptr_t indexerror = REBASE(0x24E3280);
const uintptr_t ordererror = REBASE(0x24E3200);
const uintptr_t forerrorL = REBASE(0x24E30D0);
} // namespace LuaError

const uintptr_t newpage = REBASE(0x254DD40);
const uintptr_t newclasspage = REBASE(0x254E6A0);
const uintptr_t freeclasspage = REBASE(0x254DB60);
const uintptr_t freeblock = REBASE(0x254D590);
const uintptr_t luaM_free = REBASE(0x254D650);
const uintptr_t luaM_freegco = REBASE(0x254D700);
const uintptr_t luaM_visitgco = REBASE(0x254D8F0);
const uintptr_t luaM_toobig = REBASE(0x254D530);

namespace Signal
{
namespace SignalSlot
{
constexpr uintptr_t disconnected = 0x20;
constexpr uintptr_t engineDisconnect = 0x20;
constexpr uintptr_t isSubmitTask = 0xB4;
constexpr uintptr_t isOnce = 0xB5;
constexpr uintptr_t onceFired = 0xB6;
namespace Refs
{
// 0.751.0.7511608: slot wrapper refs swapped vs 0.751.0.7511605
// (function_id = 0x30, function_id_fallback = 0x34).
constexpr uintptr_t functionRefId = 0x30;
constexpr uintptr_t luaThreadRefId = 0x34;
} // namespace Refs
} // namespace SignalSlot

} // namespace Signal

namespace Slot_wrapper
{
constexpr uintptr_t weak_object_ref = 0xA0;
constexpr uintptr_t thread = 0x28;
constexpr uintptr_t weak_object_ref_candidates[] = {0x68, 0x90, 0xA0, 0x60, 0x28, 0x38, 0x80, 0x88};
} // namespace Slot_wrapper

namespace Connection
{
constexpr uintptr_t next = 0x10;
constexpr uintptr_t enabled = 0x20;
constexpr uintptr_t slot_wrapper = 0x30;
constexpr uintptr_t slot_scan_first = 0x08;
constexpr uintptr_t slot_scan_last = 0x80;
constexpr uintptr_t userdata_slot_alias = 0x08;
constexpr uintptr_t userdata_slot_alias_bias = 0x08;
constexpr uintptr_t userdata_impl_scan_last = 0x50;
} // namespace Connection

namespace jobs_offsets
{
const uintptr_t start = 0xC8;
const uintptr_t end = 0xD0;
const uintptr_t scriptContext = 0x1C0;
const uintptr_t job_name = 0x18;
} // namespace jobs_offsets

namespace RunService
{
constexpr uintptr_t RenderStepBindings = 0x110;

namespace BindingTree
{
constexpr uintptr_t left = 0x0;
constexpr uintptr_t parent = 0x8;
constexpr uintptr_t right = 0x10;
constexpr uintptr_t isNil = 0x19;
constexpr uintptr_t priority = 0x20;
constexpr uintptr_t vecFirst = 0x28;
constexpr uintptr_t vecLast = 0x30;
} // namespace BindingTree

namespace Binding
{
constexpr uintptr_t stride = 0x50;
constexpr uintptr_t name = 0x0;
constexpr uintptr_t nameSize = 0x10;
constexpr uintptr_t nameCaps = 0x18;
constexpr uintptr_t callbackObject = 0x30;
} // namespace Binding

namespace CallbackRef
{
constexpr uintptr_t owner = 0x10;
constexpr uintptr_t thread = 0x28;
constexpr uintptr_t threadRefId = 0x30;
constexpr uintptr_t functionRefId = 0x34;
} // namespace CallbackRef

constexpr uintptr_t MaxNameLength = 0x400;
constexpr int MaxPriorityBuckets = 4096;
constexpr int MaxBindingsPerNode = 4096;
constexpr uint32_t MaxRefId = 0xFFFFFF;
} // namespace RunService

namespace DataModel
{
const uintptr_t Children = 0x70;
const uintptr_t InstanceSubobject = 0x1F0;
const uintptr_t PlaceId = 0x1A8;
const uintptr_t FakeDataModelToDataModel = 0x1F8;
const uintptr_t FakeDataModelPointer = REBASE(0x940F410);
const uintptr_t InParallelPhase = 0x58D;
} // namespace DataModel

namespace ScriptContext
{
const uintptr_t Face = 0xA78;
const uintptr_t RequireBypass = 0xB58;
const uintptr_t DataModel = 0x100;
const uintptr_t ModuleLoader = 0xAA8;
const uintptr_t StartedModules = 0xB30;
const uintptr_t ExtraSpaceLink = 0x18;
} // namespace ScriptContext

namespace StartedModuleSet
{
constexpr uintptr_t Head = 0x0;
constexpr uintptr_t Count = 0x8;
constexpr uintptr_t NodeLeft = 0x0;
constexpr uintptr_t NodeParent = 0x8;
constexpr uintptr_t NodeRight = 0x10;
constexpr uintptr_t NodeIsNil = 0x19;
constexpr uintptr_t NodeWeakPtr = 0x20;
constexpr uintptr_t NodeWeakCtrl = 0x28;
} // namespace StartedModuleSet

namespace BasePart
{
const uintptr_t Primitive = 0x178;
namespace PrimitiveStructure
{
const uintptr_t Overlap = 0x200;
}
} // namespace BasePart

namespace Instance
{
const uintptr_t ClassDescriptor = 0x18;
const uintptr_t SharedRefControl = 0x10;
const uintptr_t SharedRefUseCount = 0x8;
} // namespace Instance

namespace ClassDescriptor
{
const uintptr_t Name = 0x8;
}

namespace Property
{
const uintptr_t Name = 0x8;
const uintptr_t LockSlot = 0x44;
const uintptr_t TypeInfo = 0x70;
const uintptr_t Flags = 0xB4;
const uintptr_t GetSet = 0xB8;
const uintptr_t GetSetRef = 0xC0;
const uintptr_t GetSetVftGetter = 0x18;
const uintptr_t GetSetVftSetter = 0x20;
const uintptr_t RefDescriptorVftGetValue = 0x100;
const uintptr_t EnumDescriptorVftGetValue = 0x110;
const uintptr_t ValueGetUnavailable = REBASE(0xCA2C90);
const uintptr_t ValueSetUnavailable = REBASE(0x7F9970);
const uintptr_t OptionalCoordinateFrameDtor = REBASE(0x1DCFAE0);
const uintptr_t IdentityCoordinateFrame = REBASE(0x6BB8538);
const uintptr_t OptionalCoordinateFrameEngaged = 0x2;
const uintptr_t OptionalCoordinateFrameTagMask = 0x3;
const uintptr_t NetAssetRefRelease = REBASE(0x1DDF750);
const uintptr_t NetAssetRefHandleGuid = 0x10;
const uintptr_t NetAssetRefHandleType = 0x20;
const uintptr_t NetAssetManagerGet = REBASE(0x1DDFC50);
const uintptr_t NetAssetProxyHolder = 0x8;
const uintptr_t NetAssetProxyVftSolidMesh = REBASE(0x74415E8);
const uintptr_t SolidMeshSize = REBASE(0x3644230);
const uintptr_t SolidMeshWrite = REBASE(0x3644310);
const uintptr_t SharedRepWeakCount = 0xC;
const uintptr_t PushContent = REBASE(0x1FC7440);
const uintptr_t ContentSourcePayload = 0x10;
const uintptr_t FacsControlsVector = 0x20;
const uintptr_t StringTidy = REBASE(0x76FAD0);
const uintptr_t FloatVectorTidy = REBASE(0x76E6B0);
const uintptr_t SharedCountRelease = REBASE(0x751FB0);
constexpr uint32_t ContentSourceTypeMax = 4;
constexpr uint32_t FlagScriptable = 0x10;
} // namespace Property

namespace TypeInfo
{
const uintptr_t Name = 0x8;
const uintptr_t TypeNum = 0x30;
} // namespace TypeInfo

namespace EnumItem
{
const uintptr_t Name = 0x8;
const uintptr_t Value = 0x30;
} // namespace EnumItem

namespace AssetContentMap
{
const uintptr_t Size = 0x0;
const uintptr_t Capacity = 0x4;
const uintptr_t Control = 0x18;
const uintptr_t Slots = 0x20;
const uintptr_t BucketShift = 0xC;
const uintptr_t HeaderHighWater = 0x4;
const uintptr_t HeaderLeafWordBase = 0x10;
const uintptr_t HeaderBitmap = 0x18;
const uintptr_t SlotStride = 0x50;
const uintptr_t SlotKey = 0x0;
const uintptr_t SlotValue = 0x20;
const uintptr_t Destroy = REBASE(0xCB60C0);
} // namespace AssetContentMap

namespace RemoteEvent
{
const uintptr_t OwningInstance = 0x18;
const uintptr_t SignatureFromDescriptor = 0x60;
const uintptr_t SignatureEndFromDescriptor = 0x68;
const uintptr_t SignatureTypesStart = 0x8;
const uintptr_t SignatureNameStart = 0x0;
const uintptr_t SignatureTypeStride = 0x70;
const uintptr_t RaiseEventVftSlot = 0x18;
} // namespace RemoteEvent

namespace LocalScript
{
const uintptr_t Actor = 0x60;
const uintptr_t ProtectedString = 0x178;
} // namespace LocalScript

namespace ModuleScript
{
const uintptr_t ProtectedString = 0x120;
const uintptr_t VmSlotKey = 0x130;
const uintptr_t VmSlotRecord = 0x138;
const uintptr_t VmSlotMap = 0x160;
const uintptr_t Size = 0x168;
constexpr uintptr_t SlotTagMask = 0x7;
} // namespace ModuleScript

namespace ModuleState
{
constexpr uintptr_t State = 0x0;
constexpr uintptr_t Vm = 0x10;
constexpr uintptr_t ResultRef = 0x18;
constexpr uintptr_t WeakRef = 0x1C;
constexpr uintptr_t Size = 0x28;
constexpr uint8_t Loaded = 3;
} // namespace ModuleState

namespace ModuleStateMap
{
constexpr uintptr_t ListHead = 0x8;
constexpr uintptr_t Count = 0x10;
constexpr uintptr_t NodeNext = 0x0;
constexpr uintptr_t NodeKey = 0x10;
constexpr uintptr_t NodeRecord = 0x18;
} // namespace ModuleStateMap

namespace ProtectedString
{
const uintptr_t Data = 0x18;
const uintptr_t Size = 0x28;
const uintptr_t Kind = 0x10;
const uintptr_t Holder = 0x20;
const uintptr_t HolderData = 0x10;
const uintptr_t HolderSize = 0x18;
} // namespace ProtectedString

namespace RenderView
{
const uintptr_t RenderJobToView = 0x1E0;
const uintptr_t ViewToDevice = 0x10;
const uintptr_t DeviceToSwapChain = 0x80;
} // namespace RenderView

namespace RakNet
{
const uintptr_t PeerVTable = REBASE(0x75B2A80);
const int VTableSlotCount = 128;
const int SendSlot = 25;
const uint32_t JobToPeerOff = 0x1E0;
constexpr const char* JobNameSend = "Net Peer Send";
constexpr const char* JobNameRecv = "Net PacketReceive";
} // namespace RakNet

namespace RbxTransport
{
const uintptr_t ConnVTable = REBASE(0x761B2B8);
const int VTableSlotCount = 29;

const int SendSlot = 7;
const int SendRawSlot = 6;

const uintptr_t Send = REBASE(0x45ED1D0);
const uintptr_t SendRaw = REBASE(0x45EC0C0);

const int ConnShadowSlots = 30;

namespace RakNetConn
{
const uintptr_t VTable = 0;
}

const int PayloadDataSlot = 1;
const uint32_t PayloadLenOff = 0x030;
const uint32_t RawPayloadDataOff = 0x010;
const uint32_t RawPayloadLenOff = 0x030;

namespace Client
{
const uintptr_t MainVTable = REBASE(0x7670740);
const uintptr_t InterfaceVTable = REBASE(0x76706E0);
const uint32_t InterfaceVPtrOff = 0x98;
const int InterfaceSlotCount = 11;
const int OnReceiveSlot = 2;
const uintptr_t OnReceive = REBASE(0x45ED940);
const uint32_t OwnerConnOff = 0xF78;
const uint32_t OwnerConnScanLimit = 0x1200;
} // namespace Client
} // namespace RbxTransport

namespace Signal
{
const uintptr_t FunctionSlotVftable = REBASE(0x7564FD0);
const uintptr_t FunctionSlotAlternateVftable = REBASE(0x7564E50);
const uintptr_t WaitSlotVftable = REBASE(0x7564D30);
} // namespace Signal

namespace SharedString
{
const uintptr_t NodeString = 0x18;
const uintptr_t NodeRefCount = 0x40;
const uintptr_t Release = REBASE(0x8300B0);
} // namespace SharedString

namespace Flags
{
const uintptr_t Registry = REBASE(0x8B05B58);
const uintptr_t ValueGetSetIntVftable = REBASE(0x767BDD8);
const uintptr_t ValueGetSetDynamicIntVftable = REBASE(0x767BEF0);
const uintptr_t ValueGetSetStringVftable = REBASE(0x767BBA8);
const uintptr_t ValueGetSetBoolVftable = REBASE(0x767BA90);
const uintptr_t ValueGetSetDynamicBoolVftable = REBASE(0x767C008);
const uintptr_t ValueGetSetChannelVftable = REBASE(0x767BCC0);
const uintptr_t UseRbxTransportClient = REBASE(0x86F4668);
const uintptr_t RakNetFallbackToRbxTransport = REBASE(0x87208B0);
namespace Reg
{
constexpr uintptr_t ListHead = 0x8;
constexpr uintptr_t Buckets = 0x18;
constexpr uintptr_t Mask = 0x30;
constexpr uintptr_t NodePrevLink = 0x8;
constexpr uintptr_t NodeNext = 0x0;
constexpr uintptr_t NodeKey = 0x10;
constexpr uintptr_t NodeEntry = 0x30;
constexpr uintptr_t EntryStorage = 0x20;
constexpr uintptr_t EntrySnapshot = 0x28;
constexpr size_t MaxFlags = 65536;
} // namespace Reg
} // namespace Flags

namespace Luau
{
const uintptr_t NewUserdataTagged = REBASE(0x24C5BD0);
const uintptr_t Throw = REBASE(0x24C7B60);
const uintptr_t CallInternal = REBASE(0x24C3D20);
const uintptr_t CallYieldable = REBASE(0x24C7940);
const uintptr_t Execute = REBASE(0x2505630);
const uintptr_t ExecuteSingleStep = REBASE(0x24F8790);
const uintptr_t GetTypeName = REBASE(0x24C25D0);
const uintptr_t GetObjectTypeName = REBASE(0x255D1F0);
const uintptr_t GetObjectTypeNameString = REBASE(0x255D060);
const uintptr_t GetLine = REBASE(0x24E2D80);
} // namespace Luau
const uintptr_t ConnectionDisconnect = REBASE(0x1FD87F0);

namespace Security
{
inline constexpr uintptr_t LuauLoadDtcPatch = 0x24E5F00;
}
const uintptr_t OpcodeDecodeTable = REBASE(0x77EDFE0);
} // namespace ClientOffsets

namespace ClientBuild
{
inline constexpr const char* Version = "version-dad5a61e875c45b3";
}
