// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <ntifs.h>
#include <initguid.h>
#include "HfpAudioInternal.h"
#include "HfpTopology.h"
#include "HfpWcn.h"
#include <bthhfpddi.h>
#include <devpkey.h>
#include <ksmedia.h>
#include <wdmguid.h>

struct MTK_HFP_NAMES {
    LIST_ENTRY Entry;
    GUID Container;
    WCHAR Filters[2][2][42]; // T70Hfp + container GUID in hex + direction + filter
};

namespace {
struct HfpNotice {
    LIST_ENTRY Entry;
    UNICODE_STRING Link;
    BOOLEAN Arrival;
};

constexpr ULONG WaveName = 0, TopologyName = 1;
constexpr LONG WatchDisconnected = 1, WatchConnected = 2, WatchFailed = 3;
constexpr LONGLONG PumpPeriod = -40000; // 4 ms in 100-ns units while a pin is running.

bool SameGuid(const GUID &A, const GUID &B)
{
    return RtlEqualMemory(&A, &B, sizeof(A)) != FALSE;
}

VOID AdapterReference(MTK_HFP_ADAPTER *Adapter)
{
    InterlockedIncrement(&Adapter->References);
}

VOID AdapterDereference(MTK_HFP_ADAPTER *Adapter)
{
    if (InterlockedDecrement(&Adapter->References) != 0)
        return;
    NT_ASSERT(IsListEmpty(&Adapter->Peers) && IsListEmpty(&Adapter->Notices));
    while (!IsListEmpty(&Adapter->Names)) {
        auto Names = CONTAINING_RECORD(RemoveHeadList(&Adapter->Names), MTK_HFP_NAMES, Entry);
        ExFreePoolWithTag(Names, MTK_HFP_TAG);
    }
    ObDereferenceObject(Adapter->Device);
    ExFreePoolWithTag(Adapter, MTK_HFP_TAG);
}

MTK_HFP_NAMES *GetNames(MTK_HFP_ADAPTER *Adapter, const GUID &Container)
{
    for (auto Entry = Adapter->Names.Flink; Entry != &Adapter->Names; Entry = Entry->Flink) {
        auto Names = CONTAINING_RECORD(Entry, MTK_HFP_NAMES, Entry);
        if (SameGuid(Names->Container, Container))
            return Names;
    }

    auto Names = static_cast<MTK_HFP_NAMES *>(
        ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(MTK_HFP_NAMES), MTK_HFP_TAG));
    if (!Names)
        return nullptr;
    Names->Container = Container;
    constexpr WCHAR Prefix[] = L"T70Hfp";
    constexpr WCHAR Hex[] = L"0123456789ABCDEF";
    const auto Raw = reinterpret_cast<const UCHAR *>(&Container);
    for (ULONG D = 0; D != 2; ++D) {
        for (ULONG F = 0; F != 2; ++F) {
            auto Name = Names->Filters[D][F];
            RtlCopyMemory(Name, Prefix, sizeof(Prefix) - sizeof(WCHAR));
            ULONG I = RTL_NUMBER_OF(Prefix) - 1;
            for (ULONG J = 0; J != sizeof(Container); ++J) {
                Name[I++] = Hex[Raw[J] >> 4];
                Name[I++] = Hex[Raw[J] & 0xf];
            }
            Name[I++] = D == MTK_HFP_CAPTURE ? L'C' : L'R';
            Name[I++] = F == TopologyName ? L'T' : L'W';
            Name[I] = 0;
        }
    }
    InsertTailList(&Adapter->Names, &Names->Entry);
    return Names;
}

void CloseSco(MTK_HFP_ADAPTER *Adapter)
{
    auto Peer = Adapter->Owner;
    if (!Peer)
        return;
    auto &Pcm = Adapter->Pcm.V1;
    if (Adapter->Token)
        (void)Pcm.Release(Pcm.Header.Context, Adapter->Token);
    Adapter->Token = 0;
    MtkHfpWcnClose(&Adapter->Pcm);
    (void)MtkHfpPeerStreamClose(&Peer->Target);
    Adapter->Owner = nullptr;
}

void RevokeSco(MTK_HFP_HEADSET *Peer)
{
    if (Peer->Adapter->Owner != Peer)
        return;
    for (auto &Stream : Peer->Streams) {
        MtkHfpRevokeStream(Stream);
        Stream = nullptr;
    }
    CloseSco(Peer->Adapter);
}

BOOLEAN IsConnected(PVOID Context)
{
    auto Peer = static_cast<MTK_HFP_HEADSET *>(Context);
    if (ReadAcquire(&Peer->Published) && !ReadAcquire(&Peer->Adapter->Stopping) &&
        ReadAcquire(&Peer->WatchDisabled)) {
        // A failed HFP watch can still be refreshed when the topology is queried.
        if (InterlockedCompareExchange(&Peer->Refresh, 1, 0) == 0)
            KeSetEvent(&Peer->Adapter->Wake, IO_NO_INCREMENT, FALSE);
    }
    return ReadAcquire(&Peer->Connected) != 0 ? TRUE : FALSE;
}

NTSTATUS RequestConnection(PVOID Context, BOOLEAN Connect)
{
    auto Peer = static_cast<MTK_HFP_HEADSET *>(Context);
    MtkHfpGuard Lock(Peer->Adapter);
    if (ReadAcquire(&Peer->Adapter->Stopping) || !ReadAcquire(&Peer->Published))
        return STATUS_DEVICE_NOT_CONNECTED;
    return MtkHfpPeerRequestConnection(&Peer->Target, Connect);
}

void UpdateConnection(MTK_HFP_HEADSET *Peer, BOOLEAN Connected)
{
    bool Changed;
    {
        MtkHfpGuard Lock(Peer->Adapter);
        Changed = InterlockedExchange(&Peer->Connected, Connected != FALSE) !=
                  (Connected != FALSE);
        if (!Connected)
            RevokeSco(Peer);
    }
    if (Changed) {
        for (const auto &Filter : Peer->Filters) {
            if (Filter.Miniport)
                MtkHfpTopologyConnectionChanged(Filter.Miniport);
        }
    }
}

VOID ConnectionComplete(PVOID Context, NTSTATUS Status, BOOLEAN Connected)
{
    auto Peer = static_cast<MTK_HFP_HEADSET *>(Context);
    const LONG Update = Status == STATUS_SUCCESS
        ? (Connected ? WatchConnected : WatchDisconnected) : WatchFailed;
    InterlockedExchange(&Peer->ConnectionUpdate, Update);
    KeSetEvent(&Peer->Adapter->Wake, IO_NO_INCREMENT, FALSE);
}

void ArmWatch(MTK_HFP_HEADSET *Peer)
{
    MtkHfpGuard Lock(Peer->Adapter);
    if (ReadAcquire(&Peer->WatchDisabled) || ReadAcquire(&Peer->Adapter->Stopping))
        return;
    const auto Status = MtkHfpPeerStartConnectionWatch(&Peer->Target, ConnectionComplete, Peer);
    if (!NT_SUCCESS(Status))
        InterlockedExchange(&Peer->WatchDisabled, 1);
}

void ServiceConnection(MTK_HFP_HEADSET *Peer)
{
    const auto Update = InterlockedExchange(&Peer->ConnectionUpdate, 0);
    if (Update) {
        {
            MtkHfpGuard Lock(Peer->Adapter);
            MtkHfpPeerStopConnectionWatch(&Peer->Target);
        }
        if (Update == WatchFailed) {
            InterlockedExchange(&Peer->WatchDisabled, 1);
            InterlockedExchange(&Peer->Refresh, 1);
        } else {
            UpdateConnection(Peer, Update == WatchConnected ? TRUE : FALSE);
            ArmWatch(Peer);
        }
    }
    if (InterlockedExchange(&Peer->Refresh, 0) && ReadAcquire(&Peer->WatchDisabled)) {
        BOOLEAN Connected = FALSE;
        NTSTATUS Status;
        {
            MtkHfpGuard Lock(Peer->Adapter);
            Status = MtkHfpPeerGetConnected(&Peer->Target, &Connected);
        }
        if (NT_SUCCESS(Status))
            UpdateConnection(Peer, Connected);
    }
}

NTSTATUS ProgramFriendlyName(MTK_HFP_HEADSET *Peer, PWSTR Name)
{
    const auto &Friendly = Peer->Target.FriendlyName;
    if (!Friendly.Length)
        return STATUS_SUCCESS;
    PDEVICE_OBJECT Pdo = nullptr;
    auto Status = PcGetPhysicalDeviceObject(Peer->Adapter->Device, &Pdo);
    if (!NT_SUCCESS(Status))
        return Status;
    UNICODE_STRING Reference, Link{};
    RtlInitUnicodeString(&Reference, Name);
    Status = IoRegisterDeviceInterface(Pdo, &KSCATEGORY_AUDIO, &Reference, &Link);
    if (!NT_SUCCESS(Status))
        return Status;
    Status = IoSetDeviceInterfacePropertyData(&Link, &DEVPKEY_DeviceInterface_FriendlyName,
        LOCALE_NEUTRAL, PLUGPLAY_PROPERTY_PERSISTENT, DEVPROP_TYPE_STRING_INDIRECT,
        Friendly.Length + sizeof(WCHAR), Friendly.Buffer);
    RtlFreeUnicodeString(&Link);
    return Status;
}

NTSTATUS CreateFilters(MTK_HFP_HEADSET *Peer, ULONG Direction)
{
    auto &F = Peer->Filters[Direction];
    auto Device = Peer->Adapter->Device;
    MTK_HFP_TOPOLOGY_CONFIG Config{};
    Config.Capture = Direction == MTK_HFP_CAPTURE ? TRUE : FALSE;
    Config.PinCategory = Config.Capture ? Peer->Target.InputPinCategory
                                       : Peer->Target.OutputPinCategory;
    Config.ContainerId = Peer->Target.ContainerId;
    Config.Context = Peer;
    Config.Reference = MtkHfpHeadsetReference;
    Config.Dereference = MtkHfpHeadsetDereference;
    Config.IsConnected = IsConnected;
    Config.RequestConnection = RequestConnection;
    auto Status = MtkHfpCreateTopology(&Config, &F.Miniport);
    if (!NT_SUCCESS(Status))
        return Status;
    Status = PcNewPort(&F.Topology, CLSID_PortTopology);
    if (!NT_SUCCESS(Status))
        return Status;
    Status = F.Topology->Init(Device, nullptr, F.Miniport, nullptr, nullptr);
    if (!NT_SUCCESS(Status))
        return Status;
    Status = F.Topology->QueryInterface(IID_IUnregisterSubdevice,
                                        reinterpret_cast<void **>(&F.UnregisterTopology));
    if (!NT_SUCCESS(Status))
        return Status;
    Status = F.Topology->QueryInterface(IID_IUnregisterPhysicalConnection,
                                        reinterpret_cast<void **>(&F.Unlink));
    if (!NT_SUCCESS(Status))
        return Status;
    PMINIPORTWAVERT Wave = nullptr;
    Status = MtkHfpCreateWave(Peer, Direction, &Wave);
    if (!NT_SUCCESS(Status))
        return Status;
    Status = PcNewPort(&F.Wave, CLSID_PortWaveRT);
    if (NT_SUCCESS(Status))
        Status = F.Wave->Init(Device, nullptr, Wave, nullptr, nullptr);
    Wave->Release();
    if (!NT_SUCCESS(Status))
        return Status;
    return F.Wave->QueryInterface(IID_IUnregisterSubdevice,
                                  reinterpret_cast<void **>(&F.UnregisterWave));
}

NTSTATUS PublishFilters(MTK_HFP_HEADSET *Peer, ULONG Direction)
{
    auto &F = Peer->Filters[Direction];
    auto Device = Peer->Adapter->Device;
    auto Names = Peer->Names->Filters[Direction];
    auto Status = ProgramFriendlyName(Peer, Names[TopologyName]);
    if (!NT_SUCCESS(Status))
        return Status;
    Status = PcRegisterSubdevice(Device, Names[TopologyName], F.Topology);
    if (!NT_SUCCESS(Status))
        return Status;
    F.TopologyRegistered = true;
    Status = PcRegisterSubdevice(Device, Names[WaveName], F.Wave);
    if (!NT_SUCCESS(Status))
        return Status;
    F.WaveRegistered = true;
    Status = Direction == MTK_HFP_CAPTURE
        ? PcRegisterPhysicalConnection(Device, F.Topology, MTK_HFP_TOPO_BRIDGE[Direction],
                                        F.Wave, MTK_HFP_BRIDGE_PIN)
        : PcRegisterPhysicalConnection(Device, F.Wave, MTK_HFP_BRIDGE_PIN,
                                        F.Topology, MTK_HFP_TOPO_BRIDGE[Direction]);
    if (NT_SUCCESS(Status))
        F.Linked = true;
    return Status;
}

NTSTATUS WithdrawFilters(MTK_HFP_HEADSET *Peer, ULONG Direction)
{
    auto &F = Peer->Filters[Direction];
    auto Device = Peer->Adapter->Device;
    if (F.Linked) {
        const auto Status = Direction == MTK_HFP_CAPTURE
            ? F.Unlink->UnregisterPhysicalConnection(Device, F.Topology,
                  MTK_HFP_TOPO_BRIDGE[Direction], F.Wave, MTK_HFP_BRIDGE_PIN)
            : F.Unlink->UnregisterPhysicalConnection(Device, F.Wave,
                  MTK_HFP_BRIDGE_PIN, F.Topology, MTK_HFP_TOPO_BRIDGE[Direction]);
        if (!NT_SUCCESS(Status))
            return Status;
        F.Linked = false;
    }
    if (F.WaveRegistered) {
        const auto Status = F.UnregisterWave->UnregisterSubdevice(Device, F.Wave);
        if (!NT_SUCCESS(Status))
            return Status;
        F.WaveRegistered = false;
    }
    if (F.TopologyRegistered) {
        const auto Status = F.UnregisterTopology->UnregisterSubdevice(Device, F.Topology);
        if (!NT_SUCCESS(Status))
            return Status;
        F.TopologyRegistered = false;
    }
    return STATUS_SUCCESS;
}

void ReleaseFilters(MTK_HFP_FILTERS &F)
{
    if (F.Unlink)
        F.Unlink->Release();
    if (F.UnregisterWave)
        F.UnregisterWave->Release();
    if (F.UnregisterTopology)
        F.UnregisterTopology->Release();
    if (F.Wave)
        F.Wave->Release();
    if (F.Topology)
        F.Topology->Release();
    if (F.Miniport)
        F.Miniport->Release();
    F = {};
}

bool RetirePeer(MTK_HFP_HEADSET *Peer, bool Final)
{
    auto Adapter = Peer->Adapter;
    bool WasConnected;
    {
        MtkHfpGuard Lock(Adapter);
        InterlockedExchange(&Peer->Published, 0);
        WasConnected = InterlockedExchange(&Peer->Connected, 0) != 0;
        RevokeSco(Peer);
    }
    // This drains the connection callback before the list's reference is dropped.
    MtkHfpPeerClose(&Peer->Target);
    for (const auto &F : Peer->Filters) {
        if (F.Miniport) {
            if (WasConnected)
                MtkHfpTopologyConnectionChanged(F.Miniport);
            (void)MtkHfpTopologyClose(F.Miniport);
        }
    }
    const auto Capture = WithdrawFilters(Peer, MTK_HFP_CAPTURE);
    const auto Render = WithdrawFilters(Peer, MTK_HFP_RENDER);
    if (!Final && (!NT_SUCCESS(Capture) || !NT_SUCCESS(Render)))
        return false;

    for (auto &F : Peer->Filters)
        ReleaseFilters(F);
    Adapter->UsedSlots[Peer->Slot] = false;
    RemoveEntryList(&Peer->Entry);
    MtkHfpHeadsetDereference(Peer);
    return true;
}

MTK_HFP_HEADSET *FindPeer(MTK_HFP_ADAPTER *Adapter, PCUNICODE_STRING Link)
{
    for (auto Entry = Adapter->Peers.Flink; Entry != &Adapter->Peers; Entry = Entry->Flink) {
        auto Peer = CONTAINING_RECORD(Entry, MTK_HFP_HEADSET, Entry);
        if (RtlEqualUnicodeString(&Peer->Link, Link, TRUE))
            return Peer;
    }
    return nullptr;
}

NTSTATUS AddPeer(MTK_HFP_ADAPTER *Adapter, PCUNICODE_STRING Link)
{
    auto Previous = FindPeer(Adapter, Link);
    if (Previous) {
        if (ReadAcquire(&Previous->Published))
            return STATUS_SUCCESS;
        if (!RetirePeer(Previous, false))
            return STATUS_DEVICE_BUSY;
    }
    // Do not publish an endpoint when the paired driver package lacks PCM V2.
    MTK_CONN_SCO_PCM_INTERFACE_V2 Available{};
    auto Status = MtkHfpWcnOpen(&Available);
    if (!NT_SUCCESS(Status))
        return Status;
    MtkHfpWcnClose(&Available);
    ULONG Slot = 0;
    while (Slot != MTK_HFP_MAX_PEERS && Adapter->UsedSlots[Slot])
        ++Slot;
    if (Slot == MTK_HFP_MAX_PEERS)
        return STATUS_INSUFFICIENT_RESOURCES;
    auto Peer = static_cast<MTK_HFP_HEADSET *>(
        ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(MTK_HFP_HEADSET) + Link->MaximumLength,
                        MTK_HFP_TAG));
    if (!Peer)
        return STATUS_INSUFFICIENT_RESOURCES;
    AdapterReference(Adapter);
    Peer->References = 1;
    Peer->Adapter = Adapter;
    Peer->Slot = Slot;
    Peer->Link = *Link;
    Peer->Link.Buffer = reinterpret_cast<PWSTR>(Peer + 1);
    RtlCopyMemory(Peer->Link.Buffer, Link->Buffer, Link->Length);
    InsertTailList(&Adapter->Peers, &Peer->Entry);
    Adapter->UsedSlots[Slot] = true;

    Status = MtkHfpPeerOpen(&Peer->Target, &Peer->Link);
    if (NT_SUCCESS(Status)) {
        Peer->Names = GetNames(Adapter, Peer->Target.ContainerId);
        if (!Peer->Names)
            Status = STATUS_INSUFFICIENT_RESOURCES;
    }
    if (NT_SUCCESS(Status)) {
        for (auto Entry = Adapter->Peers.Flink; Entry != &Adapter->Peers; Entry = Entry->Flink) {
            const auto Other = CONTAINING_RECORD(Entry, MTK_HFP_HEADSET, Entry);
            if (Other != Peer && Other->Names == Peer->Names) {
                Status = STATUS_OBJECT_NAME_COLLISION;
                break;
            }
        }
    }
    if (NT_SUCCESS(Status)) {
        BOOLEAN Connected = FALSE;
        (void)MtkHfpPeerGetConnected(&Peer->Target, &Connected);
        InterlockedExchange(&Peer->Connected, Connected != FALSE);
        for (ULONG Direction = 0; Direction != 2 && NT_SUCCESS(Status); ++Direction)
            Status = CreateFilters(Peer, Direction);
        for (ULONG Direction = 0; Direction != 2 && NT_SUCCESS(Status); ++Direction)
            Status = PublishFilters(Peer, Direction);
    }
    if (!NT_SUCCESS(Status) || ReadAcquire(&Adapter->Stopping)) {
        (void)RetirePeer(Peer, false);
        return NT_SUCCESS(Status) ? STATUS_DELETE_PENDING : Status;
    }
    InterlockedExchange(&Peer->Published, 1);
    ArmWatch(Peer);
    return STATUS_SUCCESS;
}

NTSTATUS InterfaceNotice(PVOID Data, PVOID Context)
{
    const auto Change = static_cast<PDEVICE_INTERFACE_CHANGE_NOTIFICATION>(Data);
    auto Adapter = static_cast<MTK_HFP_ADAPTER *>(Context);
    if (!Change || !Change->SymbolicLinkName ||
        !SameGuid(Change->InterfaceClassGuid, GUID_DEVINTERFACE_BLUETOOTH_HFP_SCO_HCIBYPASS))
        return STATUS_SUCCESS;
    const bool Arrival = SameGuid(Change->Event, GUID_DEVICE_INTERFACE_ARRIVAL);
    if ((!Arrival && !SameGuid(Change->Event, GUID_DEVICE_INTERFACE_REMOVAL)) ||
        ReadAcquire(&Adapter->Stopping))
        return STATUS_SUCCESS;
    auto Link = Change->SymbolicLinkName;
    if (!Link->Buffer || !Link->Length || Link->Length % sizeof(WCHAR) ||
        Link->Length > MAXUSHORT - sizeof(WCHAR))
        return STATUS_SUCCESS;
    const auto Bytes = static_cast<USHORT>(Link->Length + sizeof(WCHAR));
    auto Notice = static_cast<HfpNotice *>(
        ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(HfpNotice) + Bytes, MTK_HFP_TAG));
    if (!Notice)
        return STATUS_INSUFFICIENT_RESOURCES;
    Notice->Arrival = Arrival ? TRUE : FALSE;
    Notice->Link.Length = Link->Length;
    Notice->Link.MaximumLength = Bytes;
    Notice->Link.Buffer = reinterpret_cast<PWSTR>(Notice + 1);
    RtlCopyMemory(Notice->Link.Buffer, Link->Buffer, Link->Length);
    ExInterlockedInsertTailList(&Adapter->Notices, &Notice->Entry, &Adapter->NoticesLock);
    KeSetEvent(&Adapter->Wake, IO_NO_INCREMENT, FALSE);
    return STATUS_SUCCESS;
}

void ProcessNotices(MTK_HFP_ADAPTER *Adapter)
{
    while (auto Entry = ExInterlockedRemoveHeadList(&Adapter->Notices, &Adapter->NoticesLock)) {
        auto Notice = CONTAINING_RECORD(Entry, HfpNotice, Entry);
        if (!ReadAcquire(&Adapter->Stopping)) {
            if (Notice->Arrival) {
                const auto Status = AddPeer(Adapter, &Notice->Link);
                if (!NT_SUCCESS(Status))
                    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_WARNING_LEVEL,
                               "MtkAudio HFP endpoint registration: 0x%08x\n", Status);
            } else {
                auto Peer = FindPeer(Adapter, &Notice->Link);
                if (Peer)
                    (void)RetirePeer(Peer, false);
            }
        }
        ExFreePoolWithTag(Notice, MTK_HFP_TAG);
    }
}

NTSTATUS PumpSilence(MTK_HFP_ADAPTER *Adapter)
{
    const auto &Pcm = Adapter->Pcm;
    const auto Context = Pcm.V1.Header.Context;
    ULONGLONG Frames;
    ULONG Queued;
    auto Status = Pcm.GetTxProgress(Context, Adapter->Token, &Frames, &Queued);
    if (!NT_SUCCESS(Status))
        return Status;
    const int16_t Silence[MTK_CONN_SCO_PCM_TX_FRAMES] = {};
    for (; Queued < MTK_HFP_TX_LEAD_BLOCKS; ++Queued) {
        Status = Pcm.V1.QueueTx(Context, Adapter->Token, Silence, 1);
        if (Status == STATUS_DEVICE_BUSY)
            return STATUS_SUCCESS;
        if (!NT_SUCCESS(Status))
            return Status;
    }
    return STATUS_SUCCESS;
}

bool ServiceSco(MTK_HFP_ADAPTER *Adapter)
{
    MtkHfpGuard Lock(Adapter);
    auto Peer = Adapter->Owner;
    if (!Peer)
        return false;
    const bool Render = MtkHfpIsRunning(Peer->Streams[MTK_HFP_RENDER]);
    const bool Capture = MtkHfpIsRunning(Peer->Streams[MTK_HFP_CAPTURE]);
    if (!(Render || Capture))
        return false;
    auto Status = Render ? MtkHfpPumpStream(Peer->Streams[MTK_HFP_RENDER])
                         : PumpSilence(Adapter);
    if (NT_SUCCESS(Status) && Capture)
        Status = MtkHfpPumpStream(Peer->Streams[MTK_HFP_CAPTURE]);
    if (!NT_SUCCESS(Status)) {
        RevokeSco(Peer);
        return false;
    }
    return true;
}

void DrainPeers(MTK_HFP_ADAPTER *Adapter, bool Final)
{
    auto Entry = Adapter->Peers.Flink;
    while (Entry != &Adapter->Peers) {
        auto Peer = CONTAINING_RECORD(Entry, MTK_HFP_HEADSET, Entry);
        Entry = Entry->Flink;
        (void)RetirePeer(Peer, Final);
    }
}

VOID PumpTimer(PEX_TIMER, PVOID Context)
{
    auto Adapter = static_cast<MTK_HFP_ADAPTER *>(Context);
    KeSetEvent(&Adapter->PumpWake, IO_NO_INCREMENT, FALSE);
}

VOID ScoWorker(PVOID Context)
{
    auto Adapter = static_cast<MTK_HFP_ADAPTER *>(Context);
    do {
        if (ServiceSco(Adapter))
            ExSetTimer(Adapter->PumpTimer, PumpPeriod, 0, nullptr);
        else
            ExCancelTimer(Adapter->PumpTimer, nullptr);
        KeWaitForSingleObject(&Adapter->PumpWake, Executive, KernelMode, FALSE, nullptr);
    } while (!ReadAcquire(&Adapter->Stopping));
    PsTerminateSystemThread(STATUS_SUCCESS);
}

VOID AudioWorker(PVOID Context)
{
    auto Adapter = static_cast<MTK_HFP_ADAPTER *>(Context);
    do {
        ProcessNotices(Adapter);
        for (auto Entry = Adapter->Peers.Flink; Entry != &Adapter->Peers; Entry = Entry->Flink) {
            auto Peer = CONTAINING_RECORD(Entry, MTK_HFP_HEADSET, Entry);
            if (ReadAcquire(&Peer->Published))
                ServiceConnection(Peer);
        }
        KeWaitForSingleObject(&Adapter->Wake, Executive, KernelMode, FALSE, nullptr);
    } while (!ReadAcquire(&Adapter->Stopping));
    ProcessNotices(Adapter);
    DrainPeers(Adapter, Adapter->FinalRemoval != FALSE);
    PsTerminateSystemThread(STATUS_SUCCESS);
}
} // namespace

VOID MtkHfpHeadsetReference(PVOID Headset)
{
    InterlockedIncrement(&static_cast<MTK_HFP_HEADSET *>(Headset)->References);
}

VOID MtkHfpHeadsetDereference(PVOID Headset)
{
    auto Peer = static_cast<MTK_HFP_HEADSET *>(Headset);
    if (InterlockedDecrement(&Peer->References) == 0) {
        auto Adapter = Peer->Adapter;
        ExFreePoolWithTag(Peer, MTK_HFP_TAG);
        AdapterDereference(Adapter);
    }
}

NTSTATUS MtkHfpAttachStream(MTK_HFP_HEADSET *Peer, ULONG Direction, MtkHfpStream *Stream)
{
    auto Adapter = Peer->Adapter;
    if (Peer->Streams[Direction] || (Adapter->Owner && Adapter->Owner != Peer))
        return STATUS_DEVICE_BUSY;
    if (!Adapter->Owner) {
        BOOLEAN Connected = ReadAcquire(&Peer->Connected) != 0 ? TRUE : FALSE;
        NTSTATUS Status = STATUS_SUCCESS;
        if (ReadAcquire(&Peer->WatchDisabled))
            Status = MtkHfpPeerGetConnected(&Peer->Target, &Connected);
        if (!NT_SUCCESS(Status) || !Connected)
            return NT_SUCCESS(Status) ? STATUS_DEVICE_NOT_CONNECTED : Status;
        if (Peer->Target.OpenStream) {
            Status = MtkHfpPeerStreamClose(&Peer->Target);
            if (!NT_SUCCESS(Status))
                return Status;
        }
        Status = MtkHfpWcnOpen(&Adapter->Pcm);
        if (!NT_SUCCESS(Status))
            return Status;
        Status = MtkHfpPeerStreamOpen(&Peer->Target);
        if (NT_SUCCESS(Status)) {
            auto &Pcm = Adapter->Pcm.V1;
            Status = Pcm.Acquire(Pcm.Header.Context, MTK_SCO_RX | MTK_SCO_TX, &Adapter->Token);
        }
        if (!NT_SUCCESS(Status)) {
            (void)MtkHfpPeerStreamClose(&Peer->Target);
            MtkHfpWcnClose(&Adapter->Pcm);
            return Status;
        }
        Adapter->Owner = Peer;
    }
    Peer->Streams[Direction] = Stream;
    return STATUS_SUCCESS;
}

VOID MtkHfpDetachStream(MTK_HFP_HEADSET *Peer, ULONG Direction, MtkHfpStream *Stream)
{
    if (Peer->Streams[Direction] != Stream)
        return;
    Peer->Streams[Direction] = nullptr;
    if (!Peer->Streams[MTK_HFP_CAPTURE] && !Peer->Streams[MTK_HFP_RENDER])
        CloseSco(Peer->Adapter);
    else
        (void)MtkHfpResetStream(Peer, Direction);
}

NTSTATUS MtkHfpResetStream(MTK_HFP_HEADSET *Peer, ULONG Direction)
{
    auto Adapter = Peer->Adapter;
    if (Adapter->Owner != Peer || !Adapter->Token)
        return STATUS_DEVICE_NOT_CONNECTED;
    auto &Pcm = Adapter->Pcm;
    return Pcm.ResetDirections(Pcm.V1.Header.Context, Adapter->Token,
                               Direction == MTK_HFP_CAPTURE ? MTK_SCO_RX : MTK_SCO_TX);
}

NTSTATUS MtkHfpAudioStart(MTK_HFP_ADAPTER **Slot, PDEVICE_OBJECT Device)
{
    PAGED_CODE();
    auto Adapter = *Slot;
    if (Adapter && Adapter->Worker)
        return STATUS_SUCCESS;
    if (!Adapter) {
        Adapter = static_cast<MTK_HFP_ADAPTER *>(
            ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*Adapter), MTK_HFP_TAG));
        if (!Adapter)
            return STATUS_INSUFFICIENT_RESOURCES;
        Adapter->References = 1;
        Adapter->Device = Device;
        ObReferenceObject(Device);
        KeInitializeMutex(&Adapter->Gate, 0);
        KeInitializeEvent(&Adapter->Wake, SynchronizationEvent, FALSE);
        KeInitializeEvent(&Adapter->PumpWake, SynchronizationEvent, FALSE);
        KeInitializeSpinLock(&Adapter->NoticesLock);
        InitializeListHead(&Adapter->Notices);
        InitializeListHead(&Adapter->Peers);
        InitializeListHead(&Adapter->Names);
        *Slot = Adapter;
    }
    DrainPeers(Adapter, false);
    if (!IsListEmpty(&Adapter->Peers))
        return STATUS_DEVICE_BUSY;
    Adapter->FinalRemoval = FALSE;
    InterlockedExchange(&Adapter->Stopping, 0);
    Adapter->PumpTimer = ExAllocateTimer(PumpTimer, Adapter, EX_TIMER_HIGH_RESOLUTION);
    if (!Adapter->PumpTimer)
        return STATUS_INSUFFICIENT_RESOURCES;
    OBJECT_ATTRIBUTES Attributes;
    InitializeObjectAttributes(&Attributes, nullptr, OBJ_KERNEL_HANDLE, nullptr, nullptr);
    auto Status = PsCreateSystemThread(&Adapter->PumpWorker, SYNCHRONIZE, &Attributes,
                                       nullptr, nullptr, ScoWorker, Adapter);
    if (NT_SUCCESS(Status))
        Status = PsCreateSystemThread(&Adapter->Worker, SYNCHRONIZE, &Attributes,
                                      nullptr, nullptr, AudioWorker, Adapter);
    if (!NT_SUCCESS(Status)) {
        MtkHfpAudioStop(Slot, FALSE);
        return Status;
    }
    Status = IoRegisterPlugPlayNotification(EventCategoryDeviceInterfaceChange,
        PNPNOTIFY_DEVICE_INTERFACE_INCLUDE_EXISTING_INTERFACES,
        const_cast<GUID *>(&GUID_DEVINTERFACE_BLUETOOTH_HFP_SCO_HCIBYPASS),
        Device->DriverObject, InterfaceNotice, Adapter, &Adapter->Notification);
    if (!NT_SUCCESS(Status))
        MtkHfpAudioStop(Slot, FALSE);
    return Status;
}

void MtkHfpAudioStop(MTK_HFP_ADAPTER **Slot, BOOLEAN FinalRemoval)
{
    PAGED_CODE();
    auto Adapter = *Slot;
    if (!Adapter)
        return;
    Adapter->FinalRemoval = FinalRemoval;
    InterlockedExchange(&Adapter->Stopping, 1);
    if (Adapter->Notification) {
        (void)IoUnregisterPlugPlayNotificationEx(Adapter->Notification);
        Adapter->Notification = nullptr;
    }
    if (Adapter->Worker) {
        KeSetEvent(&Adapter->Wake, IO_NO_INCREMENT, FALSE);
        ZwWaitForSingleObject(Adapter->Worker, FALSE, nullptr);
        ZwClose(Adapter->Worker);
        Adapter->Worker = nullptr;
    }
    if (Adapter->PumpWorker) {
        KeSetEvent(&Adapter->PumpWake, IO_NO_INCREMENT, FALSE);
        ZwWaitForSingleObject(Adapter->PumpWorker, FALSE, nullptr);
        ZwClose(Adapter->PumpWorker);
        Adapter->PumpWorker = nullptr;
    }
    if (Adapter->PumpTimer) {
        ExDeleteTimer(Adapter->PumpTimer, TRUE, TRUE, nullptr);
        Adapter->PumpTimer = nullptr;
    }
    DrainPeers(Adapter, FinalRemoval != FALSE);
}

void MtkHfpAudioRelease(MTK_HFP_ADAPTER *Adapter)
{
    if (Adapter)
        AdapterDereference(Adapter);
}

NTSTATUS MtkHfpAudioQueryStop(MTK_HFP_ADAPTER *Adapter)
{
    PAGED_CODE();
    if (!Adapter)
        return STATUS_SUCCESS;
    MtkHfpGuard Lock(Adapter);
    return Adapter->Owner ? STATUS_DEVICE_BUSY : STATUS_SUCCESS;
}
