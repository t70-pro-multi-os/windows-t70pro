// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "HfpAudioInternal.h"
#include <ksmedia.h>

namespace {
constexpr ULONG SampleBytes = sizeof(int16_t);
constexpr ULONG TxBytes = MTK_CONN_SCO_PCM_TX_FRAMES * SampleBytes;
constexpr ULONG RxBytes = MTK_CONN_SCO_PCM_RX_FRAMES * SampleBytes;
constexpr ULONG MaximumBuffer = MTK_CONN_SCO_PCM_RATE * SampleBytes * 2;
// A controller IRQ can deliver six capture blocks in one batch. Leave
// space for that burst and keep one render block beyond the transmit lead.
constexpr ULONG MinimumBuffer = (MTK_HFP_TX_LEAD_BLOCKS + 1) * TxBytes;
static_assert(MinimumBuffer > 6 * RxBytes);
constexpr ULONG SampleRate = MTK_CONN_SCO_PCM_RATE;

bool EqualGuid(const GUID &A, const GUID &B)
{
    return RtlEqualMemory(&A, &B, sizeof(A)) != FALSE;
}

bool AcceptsGuid(const GUID &Actual, const GUID &Wanted)
{
    const GUID Any = {};
    return EqualGuid(Actual, Wanted) || EqualGuid(Actual, Any);
}

void SetPcmFormat(KSDATAFORMAT_WAVEFORMATEX *Format)
{
    RtlZeroMemory(Format, sizeof(*Format));
    Format->DataFormat.FormatSize = sizeof(*Format);
    Format->DataFormat.SampleSize = SampleBytes;
    Format->DataFormat.MajorFormat = KSDATAFORMAT_TYPE_AUDIO;
    Format->DataFormat.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
    Format->DataFormat.Specifier = KSDATAFORMAT_SPECIFIER_WAVEFORMATEX;
    auto &Wave = Format->WaveFormatEx;
    Wave.wFormatTag = WAVE_FORMAT_PCM;
    Wave.nChannels = 1;
    Wave.nSamplesPerSec = SampleRate;
    Wave.nAvgBytesPerSec = SampleRate * SampleBytes;
    Wave.nBlockAlign = SampleBytes;
    Wave.wBitsPerSample = 16;
}

bool IsPcmFormat(PKSDATAFORMAT Format)
{
    constexpr ULONG WaveOffset = FIELD_OFFSET(KSDATAFORMAT_WAVEFORMATEX, WaveFormatEx);
    if (!Format || Format->FormatSize < WaveOffset + sizeof(WAVEFORMATEX) ||
        !EqualGuid(Format->MajorFormat, KSDATAFORMAT_TYPE_AUDIO) ||
        !EqualGuid(Format->SubFormat, KSDATAFORMAT_SUBTYPE_PCM) ||
        !EqualGuid(Format->Specifier, KSDATAFORMAT_SPECIFIER_WAVEFORMATEX))
        return false;

    auto Wave = &reinterpret_cast<KSDATAFORMAT_WAVEFORMATEX *>(Format)->WaveFormatEx;
    if (Wave->nChannels != 1 || Wave->nSamplesPerSec != SampleRate ||
        Wave->nAvgBytesPerSec != SampleRate * SampleBytes ||
        Wave->nBlockAlign != SampleBytes || Wave->wBitsPerSample != 16)
        return false;
    if (Wave->wFormatTag == WAVE_FORMAT_PCM)
        return Wave->cbSize == 0;
    if (Wave->wFormatTag != WAVE_FORMAT_EXTENSIBLE ||
        Wave->cbSize < sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX) ||
        Format->FormatSize - WaveOffset - sizeof(WAVEFORMATEX) < Wave->cbSize)
        return false;
    auto Extended = reinterpret_cast<WAVEFORMATEXTENSIBLE *>(Wave);
    return Extended->Samples.wValidBitsPerSample == 16 &&
           (Extended->dwChannelMask == 0 || Extended->dwChannelMask == SPEAKER_FRONT_CENTER) &&
           EqualGuid(Extended->SubFormat, KSDATAFORMAT_SUBTYPE_PCM);
}
}

class MtkHfpStream final : public IMiniportWaveRTStreamNotification {
public:
    MtkHfpStream(MTK_HFP_HEADSET *Peer, ULONG Direction, PPORTWAVERTSTREAM Port)
        : Peer(Peer), Direction(Direction), Port(Port)
    {
        MtkHfpHeadsetReference(Peer);
        KeInitializeSpinLock(&CursorLock);
    }

    static void *operator new(size_t, void *Memory) noexcept { return Memory; }

    STDMETHODIMP_(NTSTATUS) QueryInterface(REFIID Id, void **Out) override
    {
        if (!Out)
            return STATUS_INVALID_PARAMETER;
        *Out = nullptr;
        if (!EqualGuid(Id, IID_IUnknown) && !EqualGuid(Id, IID_IMiniportWaveRTStream) &&
            !EqualGuid(Id, IID_IMiniportWaveRTStreamNotification))
            return STATUS_NOINTERFACE;
        *Out = static_cast<IMiniportWaveRTStreamNotification *>(this);
        AddRef();
        return STATUS_SUCCESS;
    }

    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&References); }

    STDMETHODIMP_(ULONG) Release() override
    {
        const auto Left = InterlockedDecrement(&References);
        if (Left == 0) {
            auto Keep = Peer;
            this->~MtkHfpStream();
            ExFreePoolWithTag(this, MTK_HFP_TAG);
            MtkHfpHeadsetDereference(Keep);
        }
        return Left;
    }

    STDMETHODIMP_(NTSTATUS) SetFormat(PKSDATAFORMAT Format) override
    {
        return IsPcmFormat(Format) ? STATUS_SUCCESS : STATUS_NO_MATCH;
    }

    STDMETHODIMP_(NTSTATUS) SetState(KSSTATE NewState) override
    {
        PAGED_CODE();
        if (NewState > KSSTATE_RUN)
            return STATUS_INVALID_PARAMETER;
        auto Adapter = Peer->Adapter;
        MtkHfpGuard Lock(Adapter);
        if (NewState == KSSTATE_STOP) {
            Stop();
            return STATUS_SUCCESS;
        }
        if (!ReadAcquire(&Peer->Published) || ReadAcquire(&Adapter->Stopping))
            return STATUS_DEVICE_NOT_CONNECTED;
        if (State == NewState)
            return STATUS_SUCCESS;
        if (State == KSSTATE_STOP) {
            if (NewState != KSSTATE_ACQUIRE)
                return STATUS_INVALID_DEVICE_STATE;
            const auto Status = MtkHfpAttachStream(Peer, Direction, this);
            if (NT_SUCCESS(Status))
                State = KSSTATE_ACQUIRE;
            return Status;
        }
        if (NewState == KSSTATE_RUN && !Buffer)
            return STATUS_INVALID_DEVICE_STATE;

        if (State == KSSTATE_RUN || NewState == KSSTATE_RUN) {
            const auto Status = MtkHfpResetStream(Peer, Direction);
            if (!NT_SUCCESS(Status))
                return Status;
            if (Direction == MTK_HFP_RENDER) {
                // Reset removes unsent blocks before the final cursor snapshot.
                if (State == KSSTATE_RUN) {
                    const auto PositionStatus = UpdateTxPosition();
                    if (!NT_SUCCESS(PositionStatus))
                        return PositionStatus;
                }
                auto &Pcm = Adapter->Pcm;
                ULONG Queued = 0;
                auto S = Pcm.GetTxProgress(Pcm.V1.Header.Context, Adapter->Token,
                                           &TxBase, &Queued);
                if (!NT_SUCCESS(S))
                    return S;
                TxBasePosition = Played;
                Submitted = Played;
                PublishCursor(Played);
            }
        }
        State = NewState;
        if (State == KSSTATE_RUN)
            KeSetEvent(&Adapter->PumpWake, IO_NO_INCREMENT, FALSE);
        return STATUS_SUCCESS;
    }

    STDMETHODIMP_(NTSTATUS) GetPosition(PKSAUDIO_POSITION Out) override
    {
        if (!Out)
            return STATUS_INVALID_PARAMETER;
        KIRQL Irql;
        KeAcquireSpinLock(&CursorLock, &Irql);
        *Out = Position;
        KeReleaseSpinLock(&CursorLock, Irql);
        return STATUS_SUCCESS;
    }

    STDMETHODIMP_(NTSTATUS) AllocateAudioBuffer(ULONG Requested, PMDL *Mdl, PULONG Size,
                                               PULONG Offset, MEMORY_CACHING_TYPE *Cache) override
    {
        return Allocate(0, Requested, Mdl, Size, Offset, Cache);
    }

    STDMETHODIMP_(VOID) FreeAudioBuffer(PMDL Mdl, ULONG) override
    {
        PAGED_CODE();
        MtkHfpGuard Lock(Peer->Adapter);
        if (Mdl && Mdl == BufferMdl) {
            if (State != KSSTATE_STOP)
                Stop();
            FreeBuffer();
        }
    }

    STDMETHODIMP_(NTSTATUS) AllocateBufferWithNotification(ULONG Notifications, ULONG Requested,
                    PMDL *Mdl, PULONG Size, PULONG Offset, MEMORY_CACHING_TYPE *Cache) override
    {
        if (Notifications != 1 && Notifications != 2)
            return STATUS_INVALID_PARAMETER;
        return Allocate(Notifications, Requested, Mdl, Size, Offset, Cache);
    }

    STDMETHODIMP_(VOID) FreeBufferWithNotification(PMDL Mdl, ULONG Size) override
    {
        FreeAudioBuffer(Mdl, Size);
    }

    STDMETHODIMP_(NTSTATUS) RegisterNotificationEvent(PKEVENT Event) override
    {
        if (!Event)
            return STATUS_INVALID_PARAMETER;
        KIRQL Irql;
        KeAcquireSpinLock(&CursorLock, &Irql);
        ULONG Free = RTL_NUMBER_OF(Events);
        NTSTATUS Status = STATUS_INSUFFICIENT_RESOURCES;
        for (ULONG I = 0; I != RTL_NUMBER_OF(Events); ++I) {
            if (Events[I] == Event) {
                Status = STATUS_OBJECT_NAME_COLLISION;
                break;
            }
            if (!Events[I] && Free == RTL_NUMBER_OF(Events))
                Free = I;
        }
        if (Status != STATUS_OBJECT_NAME_COLLISION && Free != RTL_NUMBER_OF(Events)) {
            Events[Free] = Event;
            Status = STATUS_SUCCESS;
        }
        KeReleaseSpinLock(&CursorLock, Irql);
        return Status;
    }

    STDMETHODIMP_(NTSTATUS) UnregisterNotificationEvent(PKEVENT Event) override
    {
        if (!Event)
            return STATUS_INVALID_PARAMETER;
        KIRQL Irql;
        KeAcquireSpinLock(&CursorLock, &Irql);
        NTSTATUS Status = STATUS_NOT_FOUND;
        for (auto &Registered : Events) {
            if (Registered == Event) {
                Registered = nullptr;
                Status = STATUS_SUCCESS;
                break;
            }
        }
        KeReleaseSpinLock(&CursorLock, Irql);
        return Status;
    }

    STDMETHODIMP_(VOID) GetHWLatency(KSRTAUDIO_HWLATENCY *Latency) override
    {
        RtlZeroMemory(Latency, sizeof(*Latency));
        Latency->FifoSize = Direction == MTK_HFP_CAPTURE ? RxBytes : TxBytes;
    }

    STDMETHODIMP_(NTSTATUS) GetPositionRegister(KSRTAUDIO_HWREGISTER *) override
    {
        return STATUS_NOT_SUPPORTED;
    }

    STDMETHODIMP_(NTSTATUS) GetClockRegister(KSRTAUDIO_HWREGISTER *) override
    {
        return STATUS_NOT_SUPPORTED;
    }

    bool Running() const { return State == KSSTATE_RUN; }

    NTSTATUS Pump()
    {
        if (!Running())
            return STATUS_SUCCESS;
        auto Adapter = Peer->Adapter;
        auto &Pcm = Adapter->Pcm.V1;
        const auto Context = Pcm.Header.Context;
        if (Direction == MTK_HFP_CAPTURE) {
            int16_t Samples[MTK_CONN_SCO_PCM_RX_FRAMES]{};
            // Bound the work under Gate when recovering from a delayed wake.
            for (ULONG I = 0; I != MTK_SCO_RX_QUEUE; ++I) {
                ULONG Count = 0;
                const auto Status = Pcm.ReadRx(Context, Adapter->Token, Samples, 1, &Count);
                if (!NT_SUCCESS(Status))
                    return Status;
                if (Count == 0)
                    break;
                if (Count != 1)
                    return STATUS_DEVICE_DATA_ERROR;
                CopyRing(Samples, Played, RxBytes, true);
                KeMemoryBarrier();
                PublishCursor(Played + RxBytes);
            }
            return STATUS_SUCCESS;
        }
        ULONG Queued = 0;
        const auto Status = UpdateTxPosition(&Queued);
        if (!NT_SUCCESS(Status))
            return Status;
        while (Queued < MTK_HFP_TX_LEAD_BLOCKS && Submitted - Played + TxBytes < Bytes) {
            int16_t Samples[MTK_CONN_SCO_PCM_TX_FRAMES]{};
            CopyRing(Samples, Submitted, TxBytes, false);
            const auto Result = Pcm.QueueTx(Context, Adapter->Token, Samples, 1);
            if (Result == STATUS_DEVICE_BUSY)
                break;
            if (!NT_SUCCESS(Result))
                return Result;
            Submitted += TxBytes;
            ++Queued;
        }
        PublishCursor(Played);
        return STATUS_SUCCESS;
    }

    void Revoke()
    {
        State = KSSTATE_STOP;
        KIRQL Irql;
        KeAcquireSpinLock(&CursorLock, &Irql);
        SignalEvents();
        KeReleaseSpinLock(&CursorLock, Irql);
    }

private:
    ~MtkHfpStream()
    {
        PAGED_CODE();
        MtkHfpGuard Lock(Peer->Adapter);
        Stop();
        FreeBuffer();
    }

    NTSTATUS Allocate(ULONG Notifications, ULONG Requested, PMDL *Mdl, PULONG Size,
                      PULONG Offset, MEMORY_CACHING_TYPE *Cache)
    {
        PAGED_CODE();
        if (!Mdl || !Size || !Offset || !Cache || !Requested || Requested > MaximumBuffer)
            return STATUS_INVALID_PARAMETER;
        *Mdl = nullptr;
        *Size = *Offset = 0;
        MtkHfpGuard Lock(Peer->Adapter);
        if (State == KSSTATE_RUN || Buffer)
            return STATUS_INVALID_DEVICE_STATE;
        if (!ReadAcquire(&Peer->Published) || ReadAcquire(&Peer->Adapter->Stopping))
            return STATUS_DEVICE_NOT_CONNECTED;
        const ULONG Align = SampleBytes * (Notifications ? Notifications : 1);
        const ULONG Wanted = max(Requested, MinimumBuffer);
        const ULONG Aligned = Wanted - Wanted % Align;
        PHYSICAL_ADDRESS AnyAddress;
        AnyAddress.QuadPart = MAXLONGLONG;
        auto Allocation = Port->AllocatePagesForMdl(AnyAddress, Aligned);
        if (!Allocation)
            return STATUS_INSUFFICIENT_RESOURCES;
        if (MmGetMdlByteCount(Allocation) < Aligned) {
            Port->FreePagesFromMdl(Allocation);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        auto Address = Port->MapAllocatedPages(Allocation, MmCached);
        if (!Address) {
            Port->FreePagesFromMdl(Allocation);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        RtlZeroMemory(Address, Aligned);
        Buffer = static_cast<UCHAR *>(Address);
        BufferMdl = Allocation;
        Bytes = Aligned;
        Period = Notifications ? Bytes / Notifications : 0;
        Played = Submitted = 0;
        PublishCursor(0);
        *Mdl = Allocation;
        *Size = Bytes;
        *Offset = MmGetMdlByteOffset(Allocation);
        *Cache = MmCached;
        return STATUS_SUCCESS;
    }

    void FreeBuffer()
    {
        if (!BufferMdl)
            return;
        Port->UnmapAllocatedPages(Buffer, BufferMdl);
        Port->FreePagesFromMdl(BufferMdl);
        BufferMdl = nullptr;
        Buffer = nullptr;
        Bytes = Period = 0;
        Played = Submitted = 0;
        PublishCursor(0);
    }

    void Stop()
    {
        if (State != KSSTATE_STOP)
            MtkHfpDetachStream(Peer, Direction, this);
        State = KSSTATE_STOP;
        Played = Submitted = 0;
        PublishCursor(0);
    }

    NTSTATUS UpdateTxPosition(PULONG Queued = nullptr)
    {
        auto Adapter = Peer->Adapter;
        ULONGLONG Frames = 0;
        ULONG Pending = 0;
        auto &Pcm = Adapter->Pcm;
        const auto Status = Pcm.GetTxProgress(Pcm.V1.Header.Context, Adapter->Token,
                                              &Frames, &Pending);
        if (!NT_SUCCESS(Status))
            return Status;
        if (Frames < TxBase || Frames - TxBase > (Submitted - TxBasePosition) / SampleBytes)
            return STATUS_DEVICE_DATA_ERROR;
        PublishCursor(TxBasePosition + (Frames - TxBase) * SampleBytes);
        if (Queued)
            *Queued = Pending;
        return STATUS_SUCCESS;
    }

    void SignalEvents()
    {
        for (const auto Event : Events) {
            if (Event)
                KeSetEvent(Event, IO_NO_INCREMENT, FALSE);
        }
    }

    void PublishCursor(ULONGLONG Next)
    {
        KIRQL Irql;
        KeAcquireSpinLock(&CursorLock, &Irql);
        Position.PlayOffset = Bytes ? Next % Bytes : 0;
        Position.WriteOffset = (Direction == MTK_HFP_RENDER && Bytes)
            ? Submitted % Bytes : Position.PlayOffset;
        if (Period && Next > Played && Next / Period != Played / Period)
            SignalEvents();
        Played = Next;
        KeReleaseSpinLock(&CursorLock, Irql);
    }

    void CopyRing(int16_t *Samples, ULONGLONG Offset, ULONG Length, bool Capture)
    {
        const ULONG Start = static_cast<ULONG>(Offset % Bytes);
        const ULONG First = min(Length, Bytes - Start);
        auto Pcm = reinterpret_cast<UCHAR *>(Samples);
        if (Capture) {
            RtlCopyMemory(Buffer + Start, Pcm, First);
            RtlCopyMemory(Buffer, Pcm + First, Length - First);
        } else {
            RtlCopyMemory(Pcm, Buffer + Start, First);
            RtlCopyMemory(Pcm + First, Buffer, Length - First);
        }
    }

    MTK_HFP_HEADSET *const Peer;
    const ULONG Direction;
    PPORTWAVERTSTREAM const Port; // PortCls owns the lower-edge port through FreeAudioBuffer.
    volatile LONG References = 1;
    KSSTATE State = KSSTATE_STOP;
    PMDL BufferMdl = nullptr;
    UCHAR *Buffer = nullptr;
    ULONG Bytes = 0, Period = 0;
    ULONGLONG Played = 0, Submitted = 0, TxBase = 0, TxBasePosition = 0;
    KSPIN_LOCK CursorLock;
    KSAUDIO_POSITION Position{};
    PKEVENT Events[4]{};
};

bool MtkHfpIsRunning(const MtkHfpStream *Stream)
{
    return Stream && Stream->Running();
}

NTSTATUS MtkHfpPumpStream(MtkHfpStream *Stream)
{
    return Stream ? Stream->Pump() : STATUS_SUCCESS;
}

VOID MtkHfpRevokeStream(MtkHfpStream *Stream)
{
    if (Stream)
        Stream->Revoke();
}

namespace {
class HfpWave final : public IMiniportWaveRT {
public:
    HfpWave(MTK_HFP_HEADSET *Peer, ULONG Direction) : Peer(Peer), Direction(Direction)
    {
        MtkHfpHeadsetReference(Peer);
        Pcm.DataRange.FormatSize = sizeof(Pcm);
        Pcm.DataRange.SampleSize = SampleBytes;
        Pcm.DataRange.MajorFormat = KSDATAFORMAT_TYPE_AUDIO;
        Pcm.DataRange.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
        Pcm.DataRange.Specifier = KSDATAFORMAT_SPECIFIER_WAVEFORMATEX;
        Pcm.MaximumChannels = 1;
        Pcm.MinimumBitsPerSample = Pcm.MaximumBitsPerSample = 16;
        Pcm.MinimumSampleFrequency = Pcm.MaximumSampleFrequency = SampleRate;
        Bridge.FormatSize = sizeof(Bridge);
        Bridge.MajorFormat = KSDATAFORMAT_TYPE_AUDIO;
        Bridge.SubFormat = KSDATAFORMAT_SUBTYPE_ANALOG;
        Bridge.Specifier = KSDATAFORMAT_SPECIFIER_NONE;
        Ranges[0] = &Pcm.DataRange;
        Ranges[1] = &Bridge;

        auto &StreamPin = Pins[MTK_HFP_STREAM_PIN];
        auto &BridgePin = Pins[MTK_HFP_BRIDGE_PIN];
        StreamPin.MaxGlobalInstanceCount = StreamPin.MaxFilterInstanceCount = 1;
        StreamPin.KsPinDescriptor.DataRangesCount = 1;
        StreamPin.KsPinDescriptor.DataRanges = &Ranges[0];
        StreamPin.KsPinDescriptor.Communication = KSPIN_COMMUNICATION_SINK;
        StreamPin.KsPinDescriptor.Category = &KSCATEGORY_AUDIO;
        StreamPin.KsPinDescriptor.DataFlow = Direction == MTK_HFP_CAPTURE
            ? KSPIN_DATAFLOW_OUT : KSPIN_DATAFLOW_IN;
        BridgePin.KsPinDescriptor.DataRangesCount = 1;
        BridgePin.KsPinDescriptor.DataRanges = &Ranges[1];
        BridgePin.KsPinDescriptor.Communication = KSPIN_COMMUNICATION_NONE;
        BridgePin.KsPinDescriptor.Category = &KSCATEGORY_AUDIO;
        BridgePin.KsPinDescriptor.DataFlow = Direction == MTK_HFP_CAPTURE
            ? KSPIN_DATAFLOW_IN : KSPIN_DATAFLOW_OUT;
        Connection.FromNode = Connection.ToNode = PCFILTER_NODE;
        Connection.FromNodePin = Direction == MTK_HFP_CAPTURE ? MTK_HFP_BRIDGE_PIN : MTK_HFP_STREAM_PIN;
        Connection.ToNodePin = Direction == MTK_HFP_CAPTURE ? MTK_HFP_STREAM_PIN : MTK_HFP_BRIDGE_PIN;
        Categories[0] = KSCATEGORY_AUDIO;
        Categories[1] = Direction == MTK_HFP_CAPTURE ? KSCATEGORY_CAPTURE : KSCATEGORY_RENDER;
        Categories[2] = KSCATEGORY_REALTIME;
        Filter.PinSize = sizeof(Pins[0]);
        Filter.PinCount = RTL_NUMBER_OF(Pins);
        Filter.Pins = Pins;
        Filter.ConnectionCount = 1;
        Filter.Connections = &Connection;
        Filter.CategoryCount = RTL_NUMBER_OF(Categories);
        Filter.Categories = Categories;
    }

    static void *operator new(size_t, void *Memory) noexcept { return Memory; }

    STDMETHODIMP_(NTSTATUS) QueryInterface(REFIID Id, void **Out) override
    {
        if (!Out)
            return STATUS_INVALID_PARAMETER;
        *Out = nullptr;
        if (!EqualGuid(Id, IID_IUnknown) && !EqualGuid(Id, IID_IMiniport) &&
            !EqualGuid(Id, IID_IMiniportWaveRT))
            return STATUS_NOINTERFACE;
        *Out = static_cast<IMiniportWaveRT *>(this);
        AddRef();
        return STATUS_SUCCESS;
    }

    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&References); }

    STDMETHODIMP_(ULONG) Release() override
    {
        const auto Left = InterlockedDecrement(&References);
        if (Left == 0) {
            auto Keep = Peer;
            this->~HfpWave();
            ExFreePoolWithTag(this, MTK_HFP_TAG);
            MtkHfpHeadsetDereference(Keep);
        }
        return Left;
    }

    STDMETHODIMP_(NTSTATUS) GetDescription(PPCFILTER_DESCRIPTOR *Out) override
    {
        if (!Out)
            return STATUS_INVALID_PARAMETER;
        *Out = &Filter;
        return STATUS_SUCCESS;
    }

    STDMETHODIMP_(NTSTATUS) DataRangeIntersection(ULONG Pin, PKSDATARANGE Client,
        PKSDATARANGE, ULONG OutputSize, PVOID Output, PULONG ResultSize) override
    {
        if (Pin != MTK_HFP_STREAM_PIN || !Client || !ResultSize ||
            Client->FormatSize < sizeof(KSDATARANGE))
            return STATUS_NO_MATCH;
        if (!AcceptsGuid(Client->MajorFormat, KSDATAFORMAT_TYPE_AUDIO) ||
            !AcceptsGuid(Client->SubFormat, KSDATAFORMAT_SUBTYPE_PCM) ||
            !AcceptsGuid(Client->Specifier, KSDATAFORMAT_SPECIFIER_WAVEFORMATEX))
            return STATUS_NO_MATCH;
        if (Client->FormatSize >= sizeof(KSDATARANGE_AUDIO)) {
            const auto Audio = reinterpret_cast<PKSDATARANGE_AUDIO>(Client);
            if (Audio->MaximumChannels < 1 || Audio->MinimumBitsPerSample > 16 ||
                Audio->MaximumBitsPerSample < 16 || Audio->MinimumSampleFrequency > SampleRate ||
                Audio->MaximumSampleFrequency < SampleRate)
                return STATUS_NO_MATCH;
        }
        *ResultSize = sizeof(KSDATAFORMAT_WAVEFORMATEX);
        if (OutputSize == 0)
            return STATUS_BUFFER_OVERFLOW;
        if (!Output || OutputSize < *ResultSize)
            return STATUS_BUFFER_TOO_SMALL;
        SetPcmFormat(static_cast<KSDATAFORMAT_WAVEFORMATEX *>(Output));
        return STATUS_SUCCESS;
    }

    STDMETHODIMP_(NTSTATUS) Init(PUNKNOWN, PRESOURCELIST, PPORTWAVERT) override
    {
        return STATUS_SUCCESS;
    }

    STDMETHODIMP_(NTSTATUS) GetDeviceDescription(PDEVICE_DESCRIPTION Out) override
    {
        if (!Out)
            return STATUS_INVALID_PARAMETER;
        RtlZeroMemory(Out, sizeof(*Out));
        Out->Version = DEVICE_DESCRIPTION_VERSION;
        Out->Master = TRUE;
        Out->ScatterGather = TRUE;
        Out->Dma32BitAddresses = TRUE;
        Out->InterfaceType = InterfaceTypeUndefined;
        Out->MaximumLength = MaximumBuffer;
        return STATUS_SUCCESS;
    }

    STDMETHODIMP_(NTSTATUS) NewStream(PMINIPORTWAVERTSTREAM *Out, PPORTWAVERTSTREAM Port,
        ULONG Pin, BOOLEAN Capture, PKSDATAFORMAT Format) override
    {
        PAGED_CODE();
        if (!Out || !Port)
            return STATUS_INVALID_PARAMETER;
        *Out = nullptr;
        if (Pin != MTK_HFP_STREAM_PIN || (Capture != FALSE) != (Direction == MTK_HFP_CAPTURE)
            || !IsPcmFormat(Format))
            return STATUS_NO_MATCH;
        if (!ReadAcquire(&Peer->Published) || ReadAcquire(&Peer->Adapter->Stopping))
            return STATUS_DEVICE_NOT_CONNECTED;
        auto Memory = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(MtkHfpStream), MTK_HFP_TAG);
        if (!Memory)
            return STATUS_INSUFFICIENT_RESOURCES;
        *Out = new(Memory) MtkHfpStream(Peer, Direction, Port);
        return STATUS_SUCCESS;
    }

private:
    ~HfpWave() = default;
    MTK_HFP_HEADSET *const Peer;
    const ULONG Direction;
    volatile LONG References = 1;
    KSDATARANGE_AUDIO Pcm{};
    KSDATARANGE Bridge{};
    PKSDATARANGE Ranges[2]{};
    PCPIN_DESCRIPTOR Pins[2]{};
    PCCONNECTION_DESCRIPTOR Connection{};
    GUID Categories[3]{};
    PCFILTER_DESCRIPTOR Filter{};
};
}

NTSTATUS MtkHfpCreateWave(MTK_HFP_HEADSET *Peer, ULONG Direction, PMINIPORTWAVERT *Out)
{
    *Out = nullptr;
    auto Memory = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(HfpWave), MTK_HFP_TAG);
    if (!Memory)
        return STATUS_INSUFFICIENT_RESOURCES;
    *Out = new(Memory) HfpWave(Peer, Direction);
    return STATUS_SUCCESS;
}
