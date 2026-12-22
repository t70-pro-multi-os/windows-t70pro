/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "HfpTopology.h"

#include <ksmedia.h>
#include <stdint.h>
#include <string.h>

namespace {
constexpr ULONG Tag = 0x4854504d; // MPTH
const GUID UnknownId = {0,0,0,{0xc0,0,0,0,0,0,0,0x46}};
const GUID MiniportId = {0xb4c90a24,0x5791,0x11d0,{0x86,0xf9,0,0xa0,0xc9,0x11,0xb5,0x44}};
const GUID TopologyId = {0xb4c90a31,0x5791,0x11d0,{0x86,0xf9,0,0xa0,0xc9,0x11,0xb5,0x44}};
const GUID PortEventsId = {0xa80f29c4,0x5498,0x11d2,{0x95,0xd9,0,0xc0,0x4f,0xb9,0x25,0xd3}};
const GUID JackSet = {0x4509f757,0x2d46,0x4637,{0x8e,0x62,0xce,0x7d,0xb9,0x44,0xf5,0x7b}};
const GUID BtAudioSet = {0x7fa06c40,0xb8f6,0x4c7e,{0x85,0x56,0xe8,0xc3,0x3a,0x12,0xe5,0x4d}};
GUID PinCapsChangeSet = {0xdd4f192e,0x3b78,0x49ad,{0xa5,0x34,0x2c,0x31,0x5b,0x82,0x20,0x00}};
const GUID GeneralTypeSet = {0x97e99ba0,0xbdea,0x11cf,{0xa5,0xd6,0x28,0xdb,0x04,0xc1,0x00,0x00}};
const GUID AudioFormat = {0x73647561,0,0x10,{0x80,0,0,0xaa,0,0x38,0x9b,0x71}};
const GUID PcmFormat = {1,0,0x10,{0x80,0,0,0xaa,0,0x38,0x9b,0x71}};
const GUID WaveFormat = {0x05589f81,0xc356,0x11ce,{0xbf,0x01,0,0xaa,0,0x55,0x59,0x5a}};
// PIN_CATEGORY_AUDIO / KSCATEGORY_AUDIO, matching the local topology pins.
const GUID AudioCategory = {0x6994ad04,0x93ef,0x11d0,{0xa3,0xcc,0,0xa0,0xc9,0x22,0x31,0x96}};

constexpr ULONG Get = KSPROPERTY_TYPE_GET;
constexpr ULONG Basic = KSPROPERTY_TYPE_BASICSUPPORT;
constexpr ULONG JackDescription = KSPROPERTY_JACK_DESCRIPTION;
constexpr ULONG JackDescription2 = KSPROPERTY_JACK_DESCRIPTION2;
constexpr ULONG JackContainerId = KSPROPERTY_JACK_CONTAINERID;
constexpr ULONG RequestReconnect = KSPROPERTY_ONESHOT_RECONNECT;
constexpr ULONG RequestDisconnect = KSPROPERTY_ONESHOT_DISCONNECT;

struct PropertySupport {
    ULONG AccessFlags;
    ULONG DescriptionSize;
    GUID TypeSet;
    ULONG TypeId;
    ULONG TypeFlags;
    ULONG MembersListCount;
    ULONG Reserved;
};
static_assert(sizeof(KSMULTIPLE_ITEM) == 8, "KS multiple-item layout");
static_assert(sizeof(KSJACK_DESCRIPTION) == 28, "KS jack-description layout");
static_assert(sizeof(KSJACK_DESCRIPTION2) == 8, "KS jack-description2 layout");
static_assert(sizeof(KSPROPERTY_DESCRIPTION) == sizeof(PropertySupport), "KS property-support layout");
static_assert(KSPROPERTY_JACK_DESCRIPTION == 1 && KSPROPERTY_JACK_DESCRIPTION2 == 2 &&
              KSPROPERTY_JACK_CONTAINERID == 4, "KS jack property identifiers");
static_assert(KSPROPERTY_ONESHOT_RECONNECT == 0 && KSPROPERTY_ONESHOT_DISCONNECT == 1,
              "Bluetooth audio property identifiers");
static_assert(KSEVENT_PINCAPS_JACKINFOCHANGE == 1, "KS jack-info event identifier");

bool IsZeroGuid(const GUID &Value)
{
    static const GUID Zero = {};
    return memcmp(&Value, &Zero, sizeof(Value)) == 0;
}

bool Overlap(const void *A, size_t ASize, const void *B, size_t BSize)
{
    const uintptr_t AAddress = reinterpret_cast<uintptr_t>(A);
    const uintptr_t BAddress = reinterpret_cast<uintptr_t>(B);
    if (!A || !B || !ASize || !BSize)
        return false;
    return ASize > UINTPTR_MAX - AAddress || BSize > UINTPTR_MAX - BAddress ||
           (AAddress < BAddress + BSize && BAddress < AAddress + ASize);
}
}

class MtkHfpTopologyMiniport final : public IMiniportTopology {
public:
    static NTSTATUS JackProperty(PPCPROPERTY_REQUEST Request);
    static NTSTATUS ConnectionProperty(PPCPROPERTY_REQUEST Request);
    static NTSTATUS JackEvent(PPCEVENT_REQUEST Request);

    MtkHfpTopologyMiniport(const MtkHfpTopologyMiniport &) = delete;
    MtkHfpTopologyMiniport &operator=(const MtkHfpTopologyMiniport &) = delete;

    STDMETHODIMP_(NTSTATUS) QueryInterface(REFIID Id, void **Object) override;
    STDMETHODIMP_(ULONG) AddRef() override;
    STDMETHODIMP_(ULONG) Release() override;
    STDMETHODIMP_(NTSTATUS) Init(PUNKNOWN Adapter, PRESOURCELIST Resources,
                                 PPORTTOPOLOGY Port) override;
    STDMETHODIMP_(NTSTATUS) GetDescription(PPCFILTER_DESCRIPTOR *Description) override;
    STDMETHODIMP_(NTSTATUS) DataRangeIntersection(ULONG Pin, PKSDATARANGE Client,
                                                  PKSDATARANGE Matching, ULONG OutputSize,
                                                  void *Output, PULONG ResultSize) override;
    NTSTATUS Close();
    void ConnectionChanged();

private:
    friend NTSTATUS MtkHfpCreateTopology(const MTK_HFP_TOPOLOGY_CONFIG *Config,
                                          PMINIPORTTOPOLOGY *Miniport);
    static void *operator new(size_t, void *Memory) noexcept { return Memory; }
    explicit MtkHfpTopologyMiniport(const MTK_HFP_TOPOLOGY_CONFIG &Config);
    ~MtkHfpTopologyMiniport();
    void ReleasePortEvents();
    // One read: Close clears the pointer; the port outlives these calls.
    IPortEvents *LoadPortEvents()
    {
        return static_cast<IPortEvents *>(InterlockedCompareExchangePointer(
            reinterpret_cast<PVOID volatile *>(&PortEvents), nullptr, nullptr));
    }
    NTSTATUS RequestConnection(BOOLEAN Connect);

    volatile LONG References;
    volatile LONG Closed;
    volatile LONG LastConnected;
    BOOLEAN Initialized;
    GUID TerminalCategory;
    GUID ContainerId;
    PVOID Context;
    VOID (*DereferencePeer)(PVOID);
    BOOLEAN (*GetConnected)(PVOID);
    NTSTATUS (*RequestPeerConnection)(PVOID, BOOLEAN);
    ULONG TerminalPin;
    IPortEvents * volatile PortEvents;

    KSDATARANGE BridgeRange;
    PKSDATARANGE BridgeRangePointer;
    PCPIN_DESCRIPTOR Pins[2];
    PCCONNECTION_DESCRIPTOR Connection;
    PCFILTER_DESCRIPTOR Filter;
};

namespace {
const PCPROPERTY_ITEM JackProperties[] = {
    {&JackSet, JackDescription, Get | Basic, MtkHfpTopologyMiniport::JackProperty},
    {&JackSet, JackDescription2, Get | Basic, MtkHfpTopologyMiniport::JackProperty},
    {&JackSet, JackContainerId, Get | Basic, MtkHfpTopologyMiniport::JackProperty},
};
const PCEVENT_ITEM JackEvents[] = {
    {&PinCapsChangeSet, KSEVENT_PINCAPS_JACKINFOCHANGE,
     PCEVENT_ITEM_FLAG_ENABLE, MtkHfpTopologyMiniport::JackEvent},
};
const PCAUTOMATION_TABLE JackAutomation = {
    sizeof(JackProperties[0]), RTL_NUMBER_OF(JackProperties), JackProperties,
    0, 0, nullptr,
    sizeof(JackEvents[0]), RTL_NUMBER_OF(JackEvents), JackEvents,
    0
};
const PCPROPERTY_ITEM FilterProperties[] = {
    {&BtAudioSet, RequestReconnect, Get | Basic, MtkHfpTopologyMiniport::ConnectionProperty},
    {&BtAudioSet, RequestDisconnect, Get | Basic, MtkHfpTopologyMiniport::ConnectionProperty},
};
const PCAUTOMATION_TABLE FilterAutomation = {
    sizeof(FilterProperties[0]), RTL_NUMBER_OF(FilterProperties), FilterProperties,
    0, 0, nullptr,
    0, 0, nullptr,
    0
};

NTSTATUS BasicSupport(PPCPROPERTY_REQUEST Request, ULONG TypeId)
{
    if (Request->ValueSize == 0) {
        Request->ValueSize = sizeof(PropertySupport);
        return STATUS_BUFFER_OVERFLOW;
    }
    if (Request->ValueSize < sizeof(ULONG))
        return STATUS_BUFFER_TOO_SMALL;

    const ULONG WriteSize = Request->ValueSize < sizeof(PropertySupport)
                                ? sizeof(ULONG) : sizeof(PropertySupport);
    if (!Request->Value ||
        Overlap(Request->Value, WriteSize, Request, sizeof(*Request)))
        return STATUS_INVALID_PARAMETER;

    const ULONG Access = Get | Basic;
    if (WriteSize == sizeof(ULONG)) {
        memcpy(Request->Value, &Access, sizeof(Access));
        Request->ValueSize = sizeof(Access);
        return STATUS_SUCCESS;
    }

    const PropertySupport Description = {
        Access, sizeof(PropertySupport), GeneralTypeSet, TypeId, 0, 0, 0
    };
    memcpy(Request->Value, &Description, sizeof(Description));
    Request->ValueSize = sizeof(Description);
    return STATUS_SUCCESS;
}
}

MtkHfpTopologyMiniport::MtkHfpTopologyMiniport(const MTK_HFP_TOPOLOGY_CONFIG &Config)
    : References(1),
      Closed(0),
      LastConnected(0),
      Initialized(FALSE),
      TerminalCategory(Config.PinCategory),
      ContainerId(Config.ContainerId),
      Context(Config.Context),
      DereferencePeer(Config.Dereference),
      GetConnected(Config.IsConnected),
      RequestPeerConnection(Config.RequestConnection),
      TerminalPin(Config.Capture ? 0U : 1U),
      PortEvents(nullptr),
      BridgeRange{},
      BridgeRangePointer(&BridgeRange),
      Pins{},
      Connection{},
      Filter{}
{
    BridgeRange.FormatSize = sizeof(BridgeRange);
    BridgeRange.MajorFormat = AudioFormat;
    BridgeRange.SubFormat = PcmFormat;
    BridgeRange.Specifier = WaveFormat;

    for (ULONG Pin = 0; Pin < RTL_NUMBER_OF(Pins); ++Pin) {
        KSPIN_DESCRIPTOR &Descriptor = Pins[Pin].KsPinDescriptor;
        Descriptor.DataRangesCount = 1;
        Descriptor.DataRanges = &BridgeRangePointer;
        Descriptor.DataFlow = Pin == 0 ? KSPIN_DATAFLOW_IN : KSPIN_DATAFLOW_OUT;
        Descriptor.Communication = KSPIN_COMMUNICATION_NONE;
        Descriptor.Category = Pin == TerminalPin ? &TerminalCategory : &AudioCategory;
    }
    Pins[TerminalPin].AutomationTable = &JackAutomation;

    Connection = {PCFILTER_NODE, 0, PCFILTER_NODE, 1};
    Filter.PinSize = sizeof(Pins[0]);
    Filter.PinCount = RTL_NUMBER_OF(Pins);
    Filter.Pins = Pins;
    Filter.NodeSize = sizeof(PCNODE_DESCRIPTOR);
    Filter.NodeCount = 0;
    Filter.Nodes = nullptr;
    Filter.ConnectionCount = 1;
    Filter.Connections = &Connection;
    Filter.AutomationTable = &FilterAutomation;
}

MtkHfpTopologyMiniport::~MtkHfpTopologyMiniport()
{
    ReleasePortEvents();
}

void MtkHfpTopologyMiniport::ReleasePortEvents()
{
    auto *Events = static_cast<IPortEvents *>(
        InterlockedExchangePointer(reinterpret_cast<PVOID volatile *>(&PortEvents), nullptr));
    if (Events)
        Events->Release();
}

NTSTATUS MtkHfpTopologyMiniport::QueryInterface(REFIID Id, void **Object)
{
    if (!Object)
        return STATUS_INVALID_PARAMETER;
    *Object = nullptr;
    if (memcmp(&Id, &UnknownId, sizeof(Id)) != 0 &&
        memcmp(&Id, &MiniportId, sizeof(Id)) != 0 &&
        memcmp(&Id, &TopologyId, sizeof(Id)) != 0)
        return STATUS_NOINTERFACE;

    *Object = static_cast<IMiniportTopology *>(this);
    AddRef();
    return STATUS_SUCCESS;
}

ULONG MtkHfpTopologyMiniport::AddRef()
{
    return static_cast<ULONG>(InterlockedIncrement(&References));
}

ULONG MtkHfpTopologyMiniport::Release()
{
    const LONG Remaining = InterlockedDecrement(&References);
    if (Remaining == 0) {
        PVOID PeerContext = Context;
        VOID (*PeerDereference)(PVOID) = DereferencePeer;
        this->~MtkHfpTopologyMiniport();
        ExFreePoolWithTag(this, Tag);
        PeerDereference(PeerContext);
    }
    return static_cast<ULONG>(Remaining);
}

NTSTATUS MtkHfpTopologyMiniport::Init(PUNKNOWN Adapter, PRESOURCELIST Resources,
                                      PPORTTOPOLOGY Port)
{
    UNREFERENCED_PARAMETER(Adapter);
    UNREFERENCED_PARAMETER(Resources);
    if (!Port || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    if (Initialized || InterlockedCompareExchange(&Closed, 0, 0))
        return STATUS_INVALID_DEVICE_STATE;

    IPortEvents *Events = nullptr;
    const NTSTATUS Status = Port->QueryInterface(PortEventsId,
                                                  reinterpret_cast<void **>(&Events));
    if (!NT_SUCCESS(Status)) {
        if (Events)
            Events->Release();
        return Status;
    }
    if (!Events)
        return STATUS_NOINTERFACE;

    PortEvents = Events;
    LastConnected = GetConnected(Context) ? 1 : 0;
    Initialized = TRUE;
    return STATUS_SUCCESS;
}

NTSTATUS MtkHfpTopologyMiniport::Close()
{
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;
    if (InterlockedExchange(&Closed, 1) == 0)
        ReleasePortEvents();
    return STATUS_SUCCESS;
}

NTSTATUS MtkHfpTopologyMiniport::GetDescription(PPCFILTER_DESCRIPTOR *Description)
{
    if (!Description || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    if (!Initialized || InterlockedCompareExchange(&Closed, 0, 0))
        return STATUS_DEVICE_NOT_READY;
    *Description = &Filter;
    return STATUS_SUCCESS;
}

NTSTATUS MtkHfpTopologyMiniport::DataRangeIntersection(ULONG Pin, PKSDATARANGE Client,
                                                       PKSDATARANGE Matching, ULONG OutputSize,
                                                       void *Output, PULONG ResultSize)
{
    if (Pin >= RTL_NUMBER_OF(Pins) || !Client || !Matching || !ResultSize ||
        (!Output && OutputSize) || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    if (InterlockedCompareExchange(&Closed, 0, 0))
        return STATUS_DEVICE_NOT_READY;
    if (Client->FormatSize != sizeof(BridgeRange) ||
        Matching->FormatSize != sizeof(BridgeRange) ||
        memcmp(Client, &BridgeRange, sizeof(BridgeRange)) != 0 ||
        memcmp(Matching, &BridgeRange, sizeof(BridgeRange)) != 0)
        return STATUS_NO_MATCH;
    if (Overlap(Output, OutputSize ? sizeof(BridgeRange) : 0, this, sizeof(*this)) ||
        Overlap(Output, OutputSize ? sizeof(BridgeRange) : 0, Client, sizeof(BridgeRange)) ||
        Overlap(Output, OutputSize ? sizeof(BridgeRange) : 0, Matching, sizeof(BridgeRange)) ||
        Overlap(Output, OutputSize ? sizeof(BridgeRange) : 0, ResultSize, sizeof(*ResultSize)))
        return STATUS_INVALID_PARAMETER;
    if (OutputSize == 0) {
        *ResultSize = sizeof(BridgeRange);
        return STATUS_BUFFER_OVERFLOW;
    }
    if (OutputSize < sizeof(BridgeRange))
        return STATUS_BUFFER_TOO_SMALL;
    memcpy(Output, &BridgeRange, sizeof(BridgeRange));
    *ResultSize = sizeof(BridgeRange);
    return STATUS_SUCCESS;
}

NTSTATUS MtkHfpTopologyMiniport::JackProperty(PPCPROPERTY_REQUEST Request)
{
    if (!Request || !Request->MajorTarget || !Request->PropertyItem ||
        !Request->PropertyItem->Set ||
        memcmp(Request->PropertyItem->Set, &JackSet, sizeof(JackSet)) != 0 ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;

    auto *Miniport = static_cast<MtkHfpTopologyMiniport *>(Request->MajorTarget);
    if (!Miniport->Initialized || InterlockedCompareExchange(&Miniport->Closed, 0, 0))
        return STATUS_DEVICE_NOT_READY;
    if (Request->InstanceSize < sizeof(ULONG) || !Request->Instance)
        return STATUS_INVALID_PARAMETER;

    ULONG PinId;
    memcpy(&PinId, Request->Instance, sizeof(PinId));
    if (PinId != Miniport->TerminalPin)
        return STATUS_INVALID_PARAMETER;

    const ULONG Verb = Request->Verb & ~ULONG(KSPROPERTY_TYPE_TOPOLOGY);
    if (Verb & Basic) {
        const ULONG TypeId = Request->PropertyItem->Id == JackContainerId ? VT_CLSID : VT_ILLEGAL;
        return BasicSupport(Request, TypeId);
    }
    if ((Verb & Get) == 0 || (Verb & KSPROPERTY_TYPE_SET) != 0)
        return STATUS_INVALID_DEVICE_REQUEST;

    if (Request->PropertyItem->Id == JackDescription) {
        const ULONG Required = sizeof(KSMULTIPLE_ITEM) + sizeof(KSJACK_DESCRIPTION);
        if (Request->ValueSize == 0) {
            Request->ValueSize = Required;
            return STATUS_BUFFER_OVERFLOW;
        }
        if (Request->ValueSize < Required)
            return STATUS_BUFFER_TOO_SMALL;
        if (!Request->Value ||
            Overlap(Request->Value, Required, Request, sizeof(*Request)) ||
            Overlap(Request->Value, Required, Request->Instance, sizeof(PinId)) ||
            Overlap(Request->Value, Required, Miniport, sizeof(*Miniport)))
            return STATUS_INVALID_PARAMETER;

        const BOOLEAN Connected = Miniport->GetConnected(Miniport->Context);
        auto *Multiple = static_cast<PKSMULTIPLE_ITEM>(Request->Value);
        auto *Description = reinterpret_cast<PKSJACK_DESCRIPTION>(Multiple + 1);
        Multiple->Size = Required;
        Multiple->Count = 1;
        Description->ChannelMapping = KSAUDIO_SPEAKER_MONO;
        Description->Color = 0;
        Description->ConnectionType = eConnTypeOtherDigital;
        Description->GeoLocation = eGeoLocNotApplicable;
        Description->GenLocation = eGenLocOther;
        Description->PortConnection = ePortConnUnknown;
        Description->IsConnected = Connected ? TRUE : FALSE;
        Request->ValueSize = Required;
        return STATUS_SUCCESS;
    }

    if (Request->PropertyItem->Id == JackDescription2) {
        const ULONG Required = sizeof(KSMULTIPLE_ITEM) + sizeof(KSJACK_DESCRIPTION2);
        if (Request->ValueSize == 0) {
            Request->ValueSize = Required;
            return STATUS_BUFFER_OVERFLOW;
        }
        if (Request->ValueSize < Required)
            return STATUS_BUFFER_TOO_SMALL;
        if (!Request->Value ||
            Overlap(Request->Value, Required, Request, sizeof(*Request)) ||
            Overlap(Request->Value, Required, Request->Instance, sizeof(PinId)) ||
            Overlap(Request->Value, Required, Miniport, sizeof(*Miniport)))
            return STATUS_INVALID_PARAMETER;

        auto *Multiple = static_cast<PKSMULTIPLE_ITEM>(Request->Value);
        auto *Description = reinterpret_cast<PKSJACK_DESCRIPTION2>(Multiple + 1);
        Multiple->Size = Required;
        Multiple->Count = 1;
        Description->DeviceStateInfo = 0;
        Description->JackCapabilities = JACKDESC2_PRESENCE_DETECT_CAPABILITY;
        Request->ValueSize = Required;
        return STATUS_SUCCESS;
    }

    if (Request->PropertyItem->Id == JackContainerId) {
        const ULONG Required = sizeof(GUID);
        if (Request->ValueSize == 0) {
            Request->ValueSize = Required;
            return STATUS_BUFFER_OVERFLOW;
        }
        if (Request->ValueSize < Required)
            return STATUS_BUFFER_TOO_SMALL;
        if (!Request->Value ||
            Overlap(Request->Value, Required, Request, sizeof(*Request)) ||
            Overlap(Request->Value, Required, Request->Instance, sizeof(PinId)) ||
            Overlap(Request->Value, Required, Miniport, sizeof(*Miniport)))
            return STATUS_INVALID_PARAMETER;

        memcpy(Request->Value, &Miniport->ContainerId, Required);
        Request->ValueSize = Required;
        return STATUS_SUCCESS;
    }

    return STATUS_INVALID_DEVICE_REQUEST;
}

NTSTATUS MtkHfpTopologyMiniport::ConnectionProperty(PPCPROPERTY_REQUEST Request)
{
    if (!Request || !Request->MajorTarget || !Request->PropertyItem ||
        !Request->PropertyItem->Set ||
        memcmp(Request->PropertyItem->Set, &BtAudioSet, sizeof(BtAudioSet)) != 0 ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;

    auto *Miniport = static_cast<MtkHfpTopologyMiniport *>(Request->MajorTarget);
    if (!Miniport->Initialized || InterlockedCompareExchange(&Miniport->Closed, 0, 0))
        return STATUS_DEVICE_NOT_READY;
    if (Request->InstanceSize != 0)
        return STATUS_INVALID_PARAMETER;

    const ULONG Verb = Request->Verb & ~ULONG(KSPROPERTY_TYPE_TOPOLOGY);
    if (Verb & Basic)
        return BasicSupport(Request, VT_ILLEGAL);
    if ((Verb & Get) == 0 || (Verb & KSPROPERTY_TYPE_SET) != 0)
        return STATUS_INVALID_DEVICE_REQUEST;
    if (Request->ValueSize != 0)
        return STATUS_INVALID_PARAMETER;

    if (Request->PropertyItem->Id == RequestReconnect)
        return Miniport->RequestConnection(TRUE);
    if (Request->PropertyItem->Id == RequestDisconnect)
        return Miniport->RequestConnection(FALSE);
    return STATUS_INVALID_DEVICE_REQUEST;
}

NTSTATUS MtkHfpTopologyMiniport::RequestConnection(BOOLEAN Connect)
{
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;
    if (InterlockedCompareExchange(&Closed, 0, 0))
        return STATUS_DEVICE_NOT_READY;
    return RequestPeerConnection(Context, Connect);
}

NTSTATUS MtkHfpTopologyMiniport::JackEvent(PPCEVENT_REQUEST Request)
{
    if (!Request || !Request->MajorTarget || !Request->EventItem ||
        !Request->EventItem->Set ||
        memcmp(Request->EventItem->Set, &PinCapsChangeSet, sizeof(PinCapsChangeSet)) != 0 ||
        Request->EventItem->Id != KSEVENT_PINCAPS_JACKINFOCHANGE ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;

    auto *Miniport = static_cast<MtkHfpTopologyMiniport *>(Request->MajorTarget);
    if (!Miniport->Initialized || InterlockedCompareExchange(&Miniport->Closed, 0, 0))
        return STATUS_DEVICE_NOT_READY;

    IPortEvents *Events;
    switch (Request->Verb) {
    case PCEVENT_VERB_SUPPORT:
        return STATUS_SUCCESS;
    case PCEVENT_VERB_ADD:
        Events = Miniport->LoadPortEvents();
        if (!Request->EventEntry || !Events)
            return STATUS_DEVICE_NOT_READY;
        Events->AddEventToEventList(Request->EventEntry);
        return STATUS_SUCCESS;
    case PCEVENT_VERB_REMOVE:
        return STATUS_SUCCESS;
    default:
        return STATUS_INVALID_DEVICE_REQUEST;
    }
}

void MtkHfpTopologyMiniport::ConnectionChanged()
{
    if (KeGetCurrentIrql() != PASSIVE_LEVEL ||
        !Initialized || InterlockedCompareExchange(&Closed, 0, 0))
        return;

    const LONG Connected = GetConnected(Context) ? 1 : 0;
    const LONG Previous = InterlockedExchange(&LastConnected, Connected);
    auto *Events = LoadPortEvents();
    if (Previous != Connected && Events) {
        Events->GenerateEventList(&PinCapsChangeSet, KSEVENT_PINCAPS_JACKINFOCHANGE,
                                  TRUE, TerminalPin, FALSE, ULONG(-1));
    }
}

NTSTATUS MtkHfpCreateTopology(const MTK_HFP_TOPOLOGY_CONFIG *Config,
                              PMINIPORTTOPOLOGY *Miniport)
{
    if (!Miniport)
        return STATUS_INVALID_PARAMETER;
    *Miniport = nullptr;
    if (!Config || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        !Config->Reference || !Config->Dereference || !Config->IsConnected ||
        !Config->RequestConnection || IsZeroGuid(Config->PinCategory) ||
        IsZeroGuid(Config->ContainerId))
        return STATUS_INVALID_PARAMETER;

    void *Memory = ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                   sizeof(MtkHfpTopologyMiniport), Tag);
    if (!Memory)
        return STATUS_INSUFFICIENT_RESOURCES;

    Config->Reference(Config->Context);
    auto *Object = new(Memory) MtkHfpTopologyMiniport(*Config);
    *Miniport = static_cast<IMiniportTopology *>(Object);
    return STATUS_SUCCESS;
}

VOID MtkHfpTopologyConnectionChanged(PMINIPORTTOPOLOGY Miniport)
{
    if (!Miniport || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    static_cast<MtkHfpTopologyMiniport *>(Miniport)->ConnectionChanged();
}

NTSTATUS MtkHfpTopologyClose(PMINIPORTTOPOLOGY Miniport)
{
    if (!Miniport || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    return static_cast<MtkHfpTopologyMiniport *>(Miniport)->Close();
}
