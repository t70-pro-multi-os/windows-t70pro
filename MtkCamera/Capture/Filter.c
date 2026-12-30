/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* MtkCamera.sys KS objects: one filter with a capture pin
 * (PINNAME_VIDEO_CAPTURE) and a still pin (PINNAME_VIDEO_STILL), NV12 and
 * YUY2 at every size the engine derives from the slot's streaming mode,
 * each offered as KS_VIDEOINFOHEADER and KS_VIDEOINFOHEADER2.
 *
 * Pins follow the AVStream clone pattern: Process, which AVStream
 * serialises, clones each leading-edge frame into a small per-pin queue
 * and advances; the frame worker takes clones from the queue, fills them
 * and deletes them, which completes the frames. The worker never waits on
 * an AVStream mutex, so state changes that do cannot deadlock with it. */
#include "Capture.h"

/* The headers' STATIC_ GUID lists are flat; give them the GUID's braces. */
#define CAPTURE_GUID_FIELDS(L, W1, W2, B1, B2, B3, B4, B5, B6, B7, B8) {L, W1, W2, {B1, B2, B3, B4, B5, B6, B7, B8}}
#define CAPTURE_APPLY(Macro, Arguments) Macro Arguments
#define CAPTURE_GUID(List) CAPTURE_APPLY(CAPTURE_GUID_FIELDS, (List))

static const GUID CaptureVideoType = CAPTURE_GUID(STATIC_KSDATAFORMAT_TYPE_VIDEO);
static const GUID CaptureVideoInfo = CAPTURE_GUID(STATIC_KSDATAFORMAT_SPECIFIER_VIDEOINFO);
static const GUID CaptureVideoInfo2 = CAPTURE_GUID(STATIC_KSDATAFORMAT_SPECIFIER_VIDEOINFO2);
static const GUID CaptureNv12 = {0x3231564E, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};
static const GUID CaptureYuy2 = {0x32595559, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};
static const GUID CapturePinCapture = CAPTURE_GUID(STATIC_PINNAME_VIDEO_CAPTURE);
static const GUID CapturePinStill = CAPTURE_GUID(STATIC_PINNAME_VIDEO_STILL);
static const GUID CaptureCategories[] = {
    CAPTURE_GUID(STATIC_KSCATEGORY_CAPTURE), CAPTURE_GUID(STATIC_KSCATEGORY_VIDEO), CAPTURE_GUID(STATIC_KSCATEGORY_VIDEO_CAMERA)
};
static const GUID CaptureVideoControl = CAPTURE_GUID(STATIC_PROPSETID_VIDCAP_VIDEOCONTROL);
static const GUID CaptureCameraControl = CAPTURE_GUID(STATIC_PROPSETID_VIDCAP_CAMERACONTROL);
static const GUID CaptureExtendedControl = CAPTURE_GUID(STATIC_KSPROPERTYSETID_ExtendedCameraControl);

typedef struct {
    const GUID *Subtype;
    MTK_ISP_PIXEL_FORMAT Format;
    DWORD FourCc;
    WORD Bits;
} CAPTURE_PIXEL;

static const CAPTURE_PIXEL CapturePixels[] = {
    {&CaptureNv12, MtkIspNv12, 0x3231564E, 12},
    {&CaptureYuy2, MtkIspYuy2, 0x32595559, 16},
};

typedef struct {
    KSCAMERA_EXTENDEDPROP_HEADER Header;
    KSCAMERA_EXTENDEDPROP_VALUE Value;
} CAPTURE_EXTENDED;

#define CAPTURE_STILL_CAPS (KS_VideoControlFlag_ExternalTriggerEnable | KS_VideoControlFlag_Trigger)

static const GUID CaptureNonPaged = CAPTURE_GUID(STATIC_KSMEMORY_TYPE_KERNEL_NONPAGED);
static const GUID CaptureDontCare = CAPTURE_GUID(STATIC_KS_TYPE_DONT_CARE);

static CAPTURE_DEVICE *CaptureFromIrp(PIRP Irp)
{
    PKSFILTER Filter = KsGetFilterFromIrp(Irp);
    return Filter ? CaptureDevice(KsFilterGetDevice(Filter)) : NULL;
}

/* ---- Formats ------------------------------------------------------------ */

static ULONG CaptureBitRate(ULONG Bytes, ULONGLONG Interval)
{
    ULONGLONG Bits;
    if (!Interval) return 0;
    Bits = (ULONGLONG)Bytes * 8u * 10000000u / Interval;
    return Bits > MAXLONG ? (ULONG)MAXLONG : (ULONG)Bits;
}

static void CaptureFillBitmap(KS_BITMAPINFOHEADER *Bmi, const MTK_CAPTURE_SIZE *Size, const CAPTURE_PIXEL *Pixel)
{
    Bmi->biSize = sizeof(*Bmi);
    Bmi->biWidth = (LONG)Size->Width;
    Bmi->biHeight = (LONG)Size->Height;
    Bmi->biPlanes = 1;
    Bmi->biBitCount = Pixel->Bits;
    Bmi->biCompression = Pixel->FourCc;
    Bmi->biSizeImage = MtkCaptureImageBytes(Pixel->Format, Size->Width, Size->Height);
}

static void CaptureFillRange(KSDATARANGE *Range, ULONG FormatSize, ULONG SampleSize, const GUID *Subtype,
    const GUID *Specifier)
{
    Range->FormatSize = FormatSize;
    Range->Flags = 0;
    Range->SampleSize = SampleSize;
    Range->Reserved = 0;
    Range->MajorFormat = CaptureVideoType;
    Range->SubFormat = *Subtype;
    Range->Specifier = *Specifier;
}

static void CaptureFillCaps(KS_VIDEO_STREAM_CONFIG_CAPS *Caps, const GUID *Specifier, const MTK_CAPTURE_SIZE *Size,
    ULONG Bytes, ULONGLONG Interval, BOOLEAN Rotated)
{
    Caps->guid = *Specifier;
    Caps->VideoStandard = KS_AnalogVideo_None;
    Caps->InputSize.cx = (LONG)(Rotated ? Size->CropHeight : Size->CropWidth);
    Caps->InputSize.cy = (LONG)(Rotated ? Size->CropWidth : Size->CropHeight);
    Caps->MinCroppingSize.cx = Caps->MaxCroppingSize.cx = (LONG)Size->Width;
    Caps->MinCroppingSize.cy = Caps->MaxCroppingSize.cy = (LONG)Size->Height;
    Caps->MinOutputSize.cx = Caps->MaxOutputSize.cx = (LONG)Size->Width;
    Caps->MinOutputSize.cy = Caps->MaxOutputSize.cy = (LONG)Size->Height;
    Caps->MinFrameInterval = (LONGLONG)Interval;
    Caps->MaxFrameInterval = (LONGLONG)(Interval * MTK_CAPTURE_SLOWEST_DIVIDER);
    Caps->MinBitsPerSecond = (LONG)CaptureBitRate(Bytes, Interval * MTK_CAPTURE_SLOWEST_DIVIDER);
    Caps->MaxBitsPerSecond = (LONG)CaptureBitRate(Bytes, Interval);
}

static void CaptureFillPins(CAPTURE_DEVICE *Dev);

static const KSFILTER_DISPATCH CaptureFilterDispatch;
static const KSAUTOMATION_TABLE CaptureFilterAutomation;
static const KSAUTOMATION_TABLE CaptureFilterAutomationFlash;

void CaptureBuildDescriptors(CAPTURE_DEVICE *Dev)
{
    const MTK_CAPTURE_ENGINE *E = Dev->Engine;
    ULONGLONG Interval = Dev->Sensor.FrameInterval;
    ULONG N = 0;
    KSFILTER_DESCRIPTOR *F = &Dev->FilterDescriptor;

    for (ULONG X = 0; X < RTL_NUMBER_OF(CapturePixels); ++X) {
        for (ULONG I = 0; I < E->SizeCount && N < CAPTURE_RANGES_PER_SPECIFIER; ++I, ++N) {
            const MTK_CAPTURE_SIZE *S = &E->Sizes[I];
            const CAPTURE_PIXEL *P = &CapturePixels[X];
            ULONG Bytes = MtkCaptureImageBytes(P->Format, S->Width, S->Height);
            KS_DATARANGE_VIDEO *V = &Dev->Ranges[N];
            KS_DATARANGE_VIDEO2 *V2 = &Dev->Ranges2[N];

            RtlZeroMemory(V, sizeof(*V));
            CaptureFillRange(&V->DataRange, sizeof(*V), Bytes, P->Subtype, &CaptureVideoInfo);
            V->bFixedSizeSamples = TRUE;
            V->bTemporalCompression = FALSE;
            CaptureFillCaps(&V->ConfigCaps, &CaptureVideoInfo, S, Bytes, Interval,
                            Dev->Sensor.Rotation != MtkIspRotationNone);
            V->VideoInfoHeader.dwBitRate = CaptureBitRate(Bytes, Interval);
            V->VideoInfoHeader.AvgTimePerFrame = (REFERENCE_TIME)Interval;
            CaptureFillBitmap(&V->VideoInfoHeader.bmiHeader, S, P);

            RtlZeroMemory(V2, sizeof(*V2));
            CaptureFillRange(&V2->DataRange, sizeof(*V2), Bytes, P->Subtype, &CaptureVideoInfo2);
            V2->bFixedSizeSamples = TRUE;
            V2->bTemporalCompression = FALSE;
            CaptureFillCaps(&V2->ConfigCaps, &CaptureVideoInfo2, S, Bytes, Interval,
                            Dev->Sensor.Rotation != MtkIspRotationNone);
            V2->VideoInfoHeader.dwBitRate = CaptureBitRate(Bytes, Interval);
            V2->VideoInfoHeader.AvgTimePerFrame = (REFERENCE_TIME)Interval;
            V2->VideoInfoHeader.dwPictAspectRatioX = S->Wide ? 16u : 4u;
            V2->VideoInfoHeader.dwPictAspectRatioY = S->Wide ? 9u : 3u;
            CaptureFillBitmap(&V2->VideoInfoHeader.bmiHeader, S, P);
        }
    }
    /* VIDEOINFOHEADER first, as usbvideo lists them. */
    for (ULONG I = 0; I < N; ++I) {
        Dev->RangeList[I] = &Dev->Ranges[I].DataRange;
        Dev->RangeList[N + I] = &Dev->Ranges2[I].DataRange;
    }
    Dev->RangeCount = 2u * N;
    CaptureFillPins(Dev);

    RtlZeroMemory(F, sizeof(*F));
    F->Dispatch = &CaptureFilterDispatch;
    F->AutomationTable = Dev->Sensor.HasFlash ? &CaptureFilterAutomationFlash : &CaptureFilterAutomation;
    F->Version = KSFILTER_DESCRIPTOR_VERSION;
    F->PinDescriptorsCount = MTK_CAPTURE_PINS;
    F->PinDescriptorSize = sizeof(KSPIN_DESCRIPTOR_EX);
    F->PinDescriptors = Dev->PinDescriptors;
    F->CategoriesCount = RTL_NUMBER_OF(CaptureCategories);
    F->Categories = CaptureCategories;
    F->NodeDescriptorSize = sizeof(KSNODE_DESCRIPTOR);
}

static BOOLEAN CaptureSizeListed(const CAPTURE_DEVICE *Dev, ULONG Width, ULONG Height)
{
    for (ULONG I = 0; I < Dev->Engine->SizeCount; ++I)
        if (Dev->Engine->Sizes[I].Width == Width && Dev->Engine->Sizes[I].Height == Height) return TRUE;
    return FALSE;
}

/* A connection format: video, NV12 or YUY2, VIDEOINFOHEADER(2) at a listed
 * size. With rcTarget set, the image is rcTarget at the origin and biWidth
 * gives the row pitch in pixels; otherwise the image is biWidth by
 * |biHeight| (YUV is top-down either way). */
static NTSTATUS CaptureParseFormat(const CAPTURE_DEVICE *Dev, const KSDATAFORMAT *Format, CAPTURE_FORMAT *Out)
{
    const CAPTURE_PIXEL *Pixel = NULL;
    const KS_BITMAPINFOHEADER *Bmi;
    RECT Target;
    LONGLONG Average;
    ULONG Header, Width, Height, Stride = 0;

    if (!Format || Format->FormatSize < sizeof(KSDATAFORMAT) || !Dev->EngineReady) return STATUS_INVALID_PARAMETER;
    if (!IsEqualGUID(&Format->MajorFormat, &CaptureVideoType)) return STATUS_NO_MATCH;
    for (ULONG X = 0; X < RTL_NUMBER_OF(CapturePixels); ++X)
        if (IsEqualGUID(&Format->SubFormat, CapturePixels[X].Subtype)) Pixel = &CapturePixels[X];
    if (!Pixel) return STATUS_NO_MATCH;
    if (IsEqualGUID(&Format->Specifier, &CaptureVideoInfo)) {
        const KS_DATAFORMAT_VIDEOINFOHEADER *F = (const KS_DATAFORMAT_VIDEOINFOHEADER *)Format;
        if (Format->FormatSize < sizeof(*F)) return STATUS_INVALID_PARAMETER;
        Bmi = &F->VideoInfoHeader.bmiHeader;
        Target = F->VideoInfoHeader.rcTarget;
        Average = F->VideoInfoHeader.AvgTimePerFrame;
        Header = FIELD_OFFSET(KS_VIDEOINFOHEADER, bmiHeader);
    } else if (IsEqualGUID(&Format->Specifier, &CaptureVideoInfo2)) {
        const KS_DATAFORMAT_VIDEOINFOHEADER2 *F = (const KS_DATAFORMAT_VIDEOINFOHEADER2 *)Format;
        if (Format->FormatSize < sizeof(*F)) return STATUS_INVALID_PARAMETER;
        if (F->VideoInfoHeader2.dwInterlaceFlags) return STATUS_INVALID_PARAMETER;
        Bmi = &F->VideoInfoHeader2.bmiHeader;
        Target = F->VideoInfoHeader2.rcTarget;
        Average = F->VideoInfoHeader2.AvgTimePerFrame;
        Header = FIELD_OFFSET(KS_VIDEOINFOHEADER2, bmiHeader);
    } else {
        return STATUS_NO_MATCH;
    }
    if (Bmi->biSize < sizeof(KS_BITMAPINFOHEADER) || Bmi->biSize > Format->FormatSize - sizeof(KSDATAFORMAT) - Header)
        return STATUS_INVALID_PARAMETER;
    if (Bmi->biCompression != Pixel->FourCc || Bmi->biBitCount != Pixel->Bits) return STATUS_INVALID_PARAMETER;
    if (Bmi->biWidth <= 0 || Bmi->biWidth > 0x8000 || Bmi->biHeight == 0 || Bmi->biHeight < -0x8000 ||
        Bmi->biHeight > 0x8000)
        return STATUS_INVALID_PARAMETER;
    Height = (ULONG)(Bmi->biHeight < 0 ? -Bmi->biHeight : Bmi->biHeight);
    if (Target.right > Target.left && Target.bottom > Target.top) {
        if (Target.left || Target.top || Target.right > Bmi->biWidth || (ULONG)Target.bottom != Height)
            return STATUS_INVALID_PARAMETER;
        Width = (ULONG)Target.right;
        Stride = (ULONG)Bmi->biWidth;
    } else {
        Width = (ULONG)Bmi->biWidth;
    }
    if (!CaptureSizeListed(Dev, Width, Height)) return STATUS_NO_MATCH;
    if (MtkCaptureLayout(Pixel->Format, Width, Height, Stride, &Out->Layout) != MtkCaptureOk)
        return STATUS_INVALID_PARAMETER;
    if (Bmi->biSizeImage && Bmi->biSizeImage < Out->Layout.Bytes) return STATUS_INVALID_PARAMETER;
    if (Average < 0) return STATUS_INVALID_PARAMETER;
    Out->Interval = Average ? (ULONGLONG)Average : Dev->Sensor.FrameInterval;
    if (!MtkCaptureIntervalValid(&Dev->Sensor, Out->Interval)) return STATUS_INVALID_PARAMETER;
    Out->Format = Pixel->Format;
    Out->Width = Width;
    Out->Height = Height;
    Out->StrideWidth = Stride;
    return STATUS_SUCCESS;
}

/* The descriptor range as a format. A full caller range in the same
 * specifier must ask for the same size and may pick a frame interval in
 * range; a bare or wildcard range gets the default. */
static NTSTATUS CaptureIntersect(PVOID Context, PIRP Irp, PKSP_PIN PinInstance, PKSDATARANGE CallerRange,
    PKSDATARANGE OurRange, ULONG BufferSize, PVOID Data, PULONG DataSize)
{
    PKSFILTER Filter = Context ? (PKSFILTER)Context : KsGetFilterFromIrp(Irp);
    CAPTURE_DEVICE *Dev;
    BOOLEAN Two = IsEqualGUID(&OurRange->Specifier, &CaptureVideoInfo2);
    const KS_DATARANGE_VIDEO *Ours = (const KS_DATARANGE_VIDEO *)OurRange;
    const KS_DATARANGE_VIDEO2 *Ours2 = (const KS_DATARANGE_VIDEO2 *)OurRange;
    const KS_BITMAPINFOHEADER *OurBmi = Two ? &Ours2->VideoInfoHeader.bmiHeader : &Ours->VideoInfoHeader.bmiHeader;
    ULONGLONG Interval;
    ULONG Size = sizeof(KSDATAFORMAT) + (Two ? sizeof(KS_VIDEOINFOHEADER2) : sizeof(KS_VIDEOINFOHEADER));
    KSDATAFORMAT *Format = Data;

    UNREFERENCED_PARAMETER(PinInstance);
    if (!Filter) return STATUS_INVALID_PARAMETER;
    Dev = CaptureDevice(KsFilterGetDevice(Filter));
    Interval = (ULONGLONG)(Two ? Ours2->VideoInfoHeader.AvgTimePerFrame : Ours->VideoInfoHeader.AvgTimePerFrame);
    if (IsEqualGUID(&CallerRange->Specifier, &OurRange->Specifier) &&
        CallerRange->FormatSize >= (Two ? sizeof(KS_DATARANGE_VIDEO2) : sizeof(KS_DATARANGE_VIDEO))) {
        const KS_BITMAPINFOHEADER *Bmi;
        LONGLONG Average;
        if (Two) {
            const KS_DATARANGE_VIDEO2 *Caller = (const KS_DATARANGE_VIDEO2 *)CallerRange;
            Bmi = &Caller->VideoInfoHeader.bmiHeader;
            Average = Caller->VideoInfoHeader.AvgTimePerFrame;
        } else {
            const KS_DATARANGE_VIDEO *Caller = (const KS_DATARANGE_VIDEO *)CallerRange;
            Bmi = &Caller->VideoInfoHeader.bmiHeader;
            Average = Caller->VideoInfoHeader.AvgTimePerFrame;
        }
        if (Bmi->biWidth != OurBmi->biWidth || (Bmi->biHeight != OurBmi->biHeight && Bmi->biHeight != -OurBmi->biHeight))
            return STATUS_NO_MATCH;
        if (Average > 0 && MtkCaptureIntervalValid(&Dev->Sensor, (uint64_t)Average)) Interval = (ULONGLONG)Average;
    }
    if (!BufferSize) {
        *DataSize = Size;
        return STATUS_BUFFER_OVERFLOW;
    }
    if (BufferSize < Size) return STATUS_BUFFER_TOO_SMALL;
    RtlCopyMemory(Format, OurRange, sizeof(KSDATAFORMAT));
    Format->FormatSize = Size;
    Format->Flags = 0;
    Format->SampleSize = OurBmi->biSizeImage;
    Format->Reserved = 0;
    if (Two) {
        KS_VIDEOINFOHEADER2 *Header = (KS_VIDEOINFOHEADER2 *)(Format + 1);
        *Header = Ours2->VideoInfoHeader;
        Header->AvgTimePerFrame = (REFERENCE_TIME)Interval;
        Header->dwBitRate = CaptureBitRate(OurBmi->biSizeImage, Interval);
    } else {
        KS_VIDEOINFOHEADER *Header = (KS_VIDEOINFOHEADER *)(Format + 1);
        *Header = Ours->VideoInfoHeader;
        Header->AvgTimePerFrame = (REFERENCE_TIME)Interval;
        Header->dwBitRate = CaptureBitRate(OurBmi->biSizeImage, Interval);
    }
    *DataSize = Size;
    return STATUS_SUCCESS;
}

/* ---- Pin queues ----------------------------------------------------------- */

static void CapturePush(CAPTURE_PIN *P, PKSSTREAM_POINTER Clone)
{
    KIRQL Irql;
    KeAcquireSpinLock(&P->QueueLock, &Irql);
    P->Queue[(P->Head + P->Count) % CAPTURE_QUEUE_DEPTH] = Clone;
    P->Count++;
    KeReleaseSpinLock(&P->QueueLock, Irql);
}

/* Oldest clone; Kick when Process stopped for want of room. */
static PKSSTREAM_POINTER CapturePop(CAPTURE_PIN *P, BOOLEAN *Kick)
{
    PKSSTREAM_POINTER Clone = NULL;
    KIRQL Irql;
    *Kick = FALSE;
    KeAcquireSpinLock(&P->QueueLock, &Irql);
    if (P->Count) {
        Clone = P->Queue[P->Head];
        P->Queue[P->Head] = NULL;
        P->Head = (P->Head + 1u) % CAPTURE_QUEUE_DEPTH;
        P->Count--;
        *Kick = P->Starved;
        P->Starved = FALSE;
    }
    KeReleaseSpinLock(&P->QueueLock, Irql);
    return Clone;
}

static void CaptureFinishEmpty(PKSSTREAM_POINTER Clone)
{
    Clone->StreamHeader->DataUsed = 0;
    KsStreamPointerDelete(Clone);
}

/* Give every held frame back empty (Lock held). */
static void CaptureDrain(CAPTURE_PIN *P)
{
    PKSSTREAM_POINTER Clone;
    BOOLEAN Kick;
    KIRQL Irql;
    while ((Clone = CapturePop(P, &Kick)) != NULL) CaptureFinishEmpty(Clone);
    KeAcquireSpinLock(&P->QueueLock, &Irql);
    P->Starved = FALSE;
    KeReleaseSpinLock(&P->QueueLock, Irql);
}

static PUCHAR CaptureMap(PKSSTREAM_POINTER Clone, ULONG *Bytes)
{
    PMDL Mdl = KsStreamPointerGetMdl(Clone);
    ULONG Extent = Clone->StreamHeader->FrameExtent;
    if (Mdl) {
        ULONG Count = MmGetMdlByteCount(Mdl);
        *Bytes = Count < Extent ? Count : Extent;
        return MmGetSystemAddressForMdlSafe(Mdl, (MM_PAGE_PRIORITY)(NormalPagePriority | MdlMappingNoExecute));
    }
    *Bytes = Clone->OffsetOut.Remaining;
    return Clone->OffsetOut.Data;
}

MTK_CAPTURE_STATUS CapturePinTake(CAPTURE_DEVICE *Dev, ULONG Pin, MTK_CAPTURE_BUFFER *Buffer)
{
    CAPTURE_PIN *P = &Dev->Pins[Pin];
    for (;;) {
        BOOLEAN Kick;
        PKSSTREAM_POINTER Clone = CapturePop(P, &Kick);
        PUCHAR Data;
        ULONG Bytes = 0;
        if (Kick && P->Pin) KsPinAttemptProcessing(P->Pin, TRUE);
        if (!Clone) return MtkCaptureEmpty;
        Data = CaptureMap(Clone, &Bytes);
        if (Data && Bytes) {
            Buffer->Data = Data;
            Buffer->Bytes = Bytes;
            Buffer->Token = Clone;
            return MtkCaptureOk;
        }
        CaptureFinishEmpty(Clone);
    }
}

void CapturePinComplete(CAPTURE_DEVICE *Dev, ULONG Pin, MTK_CAPTURE_BUFFER *Buffer, const MTK_CAPTURE_SAMPLE *Sample)
{
    PKSSTREAM_POINTER Clone = Buffer->Token;
    PKSSTREAM_HEADER Header = Clone->StreamHeader;
    PIKSREFERENCECLOCK Clock = Dev->Pins[Pin].Clock;
    LONGLONG Time = Sample->Time;
    if (Clock) Time = MtkCaptureClockTime(Clock->lpVtbl->GetTime(Clock), CaptureNow(Dev), Sample->Time);
    Header->DataUsed = Sample->Bytes;
    Header->Duration = (LONGLONG)Sample->Duration;
    Header->PresentationTime.Time = Time;
    Header->PresentationTime.Numerator = 1;
    Header->PresentationTime.Denominator = 1;
    Header->OptionsFlags |= KSSTREAM_HEADER_OPTIONSF_TIMEVALID | KSSTREAM_HEADER_OPTIONSF_DURATIONVALID;
    if (Header->Size >= sizeof(KSSTREAM_HEADER) + sizeof(KS_FRAME_INFO)) {
        KS_FRAME_INFO *Info = (KS_FRAME_INFO *)(Header + 1);
        Info->ExtendedHeaderSize = sizeof(KS_FRAME_INFO);
        Info->dwFrameFlags = KS_VIDEO_FLAG_FRAME;
        Info->PictureNumber = (LONGLONG)Sample->PictureNumber;
        Info->DropCount = (LONGLONG)Sample->DropCount;
    }
    KsStreamPointerDelete(Clone);
}

/* ---- Pin dispatch --------------------------------------------------------- */

static NTSTATUS CapturePinProcess(PKSPIN Pin)
{
    CAPTURE_DEVICE *Dev = CaptureDevice(KsPinGetDevice(Pin));
    CAPTURE_PIN *P = &Dev->Pins[Pin->Id];
    NTSTATUS Status = STATUS_SUCCESS;
    PKSSTREAM_POINTER Leading = KsPinGetLeadingEdgeStreamPointer(Pin, KSSTREAM_POINTER_STATE_LOCKED);

    while (Leading) {
        PKSSTREAM_POINTER Clone;
        BOOLEAN Full;
        KIRQL Irql;
        if (Leading->StreamHeader->FrameExtent) {
            KeAcquireSpinLock(&P->QueueLock, &Irql);
            Full = P->Count >= CAPTURE_QUEUE_DEPTH;
            if (Full) P->Starved = TRUE;
            KeReleaseSpinLock(&P->QueueLock, Irql);
            /* The worker kicks processing again when it frees a slot. */
            if (Full) {
                Status = STATUS_PENDING;
                break;
            }
            Status = KsStreamPointerClone(Leading, NULL, 0, &Clone);
            if (!NT_SUCCESS(Status)) {
                KeAcquireSpinLock(&P->QueueLock, &Irql);
                P->Starved = TRUE;
                KeReleaseSpinLock(&P->QueueLock, Irql);
                Status = STATUS_PENDING;
                break;
            }
            CapturePush(P, Clone);
        } else {
            Leading->StreamHeader->DataUsed = 0;
        }
        Status = KsStreamPointerAdvance(Leading);
        /* STATUS_DEVICE_NOT_READY: past the last frame and unlocked. */
        if (!NT_SUCCESS(Status)) Leading = NULL;
    }
    if (Leading) KsStreamPointerUnlock(Leading, FALSE);
    return Status == STATUS_DEVICE_NOT_READY ? STATUS_SUCCESS : Status;
}

static NTSTATUS CaptureSetFraming(PKSPIN Pin, ULONG Bytes)
{
    KSALLOCATOR_FRAMING_EX *Framing;
    NTSTATUS Status = KsEdit(Pin, &Pin->Descriptor, CAPTURE_TAG);
    if (!NT_SUCCESS(Status)) return Status;
    Status = KsEdit(Pin, &((KSPIN_DESCRIPTOR_EX *)Pin->Descriptor)->AllocatorFraming, CAPTURE_TAG);
    if (!NT_SUCCESS(Status)) return Status;
    Framing = (KSALLOCATOR_FRAMING_EX *)Pin->Descriptor->AllocatorFraming;
    Framing->FramingItem[0].Frames = 2;
    Framing->FramingItem[0].PhysicalRange.MinFrameSize = Bytes;
    Framing->FramingItem[0].PhysicalRange.MaxFrameSize = Bytes;
    Framing->FramingItem[0].PhysicalRange.Stepping = 0;
    Framing->FramingItem[0].FramingRange.Range.MinFrameSize = Bytes;
    Framing->FramingItem[0].FramingRange.Range.MaxFrameSize = Bytes;
    Framing->FramingItem[0].FramingRange.Range.Stepping = 0;
    return STATUS_SUCCESS;
}

static NTSTATUS CapturePinCreate(PKSPIN Pin, PIRP Irp)
{
    CAPTURE_DEVICE *Dev = CaptureDevice(KsPinGetDevice(Pin));
    CAPTURE_FORMAT F;
    CAPTURE_PIN *P;
    NTSTATUS Status;
    UNREFERENCED_PARAMETER(Irp);
    if (Pin->Id >= MTK_CAPTURE_PINS) return STATUS_INVALID_PARAMETER;
    P = &Dev->Pins[Pin->Id];
    Status = CaptureParseFormat(Dev, Pin->ConnectionFormat, &F);
    if (!NT_SUCCESS(Status)) return Status;
    Status = CaptureSetFraming(Pin, F.Layout.Bytes);
    if (!NT_SUCCESS(Status)) return Status;
    Pin->StreamHeaderSize = sizeof(KSSTREAM_HEADER) + sizeof(KS_FRAME_INFO);
    CaptureLock(Dev);
    if (P->Pin) {
        /* One capture and one still stream per camera, across filters. */
        Status = STATUS_DEVICE_BUSY;
    } else {
        Status = CaptureNtStatus(MtkCaptureSetFormat(Dev->Engine, Pin->Id, F.Format, F.Width, F.Height,
            F.StrideWidth, F.Interval));
        if (NT_SUCCESS(Status)) {
            P->Pin = Pin;
            P->Clock = NULL;
            P->Mode = 0;
        }
    }
    CaptureUnlock(Dev);
    return Status;
}

static NTSTATUS CapturePinClose(PKSPIN Pin, PIRP Irp)
{
    CAPTURE_DEVICE *Dev = CaptureDevice(KsPinGetDevice(Pin));
    CAPTURE_PIN *P = &Dev->Pins[Pin->Id];
    PIKSREFERENCECLOCK Clock = NULL;
    UNREFERENCED_PARAMETER(Irp);
    CaptureLock(Dev);
    if (P->Pin == Pin) {
        (void)MtkCaptureSetState(Dev->Engine, Pin->Id, MtkCaptureStop);
        CaptureDrain(P);
        Clock = P->Clock;
        P->Clock = NULL;
        P->Pin = NULL;
        P->Mode = 0;
    }
    CaptureUnlock(Dev);
    if (Clock) Clock->lpVtbl->Release(Clock);
    return STATUS_SUCCESS;
}

/* Called with OldFormat NULL when the pin is created (validate only) and
 * again for a later format change, which the engine takes while stopped. */
static NTSTATUS CapturePinSetDataFormat(PKSPIN Pin, PKSDATAFORMAT OldFormat, PKSMULTIPLE_ITEM OldAttributeList,
    const KSDATARANGE *DataRange, const KSATTRIBUTE_LIST *AttributeRange)
{
    CAPTURE_DEVICE *Dev = CaptureDevice(KsPinGetDevice(Pin));
    CAPTURE_FORMAT F;
    NTSTATUS Status;
    UNREFERENCED_PARAMETER(OldAttributeList);
    UNREFERENCED_PARAMETER(DataRange);
    UNREFERENCED_PARAMETER(AttributeRange);
    if (Pin->Id >= MTK_CAPTURE_PINS) return STATUS_INVALID_PARAMETER;
    Status = CaptureParseFormat(Dev, Pin->ConnectionFormat, &F);
    if (!NT_SUCCESS(Status) || !OldFormat) return Status;
    CaptureLock(Dev);
    if (Dev->Pins[Pin->Id].Pin != Pin) Status = STATUS_INVALID_DEVICE_STATE;
    else
        Status = CaptureNtStatus(MtkCaptureSetFormat(Dev->Engine, Pin->Id, F.Format, F.Width, F.Height,
            F.StrideWidth, F.Interval));
    CaptureUnlock(Dev);
    return NT_SUCCESS(Status) ? CaptureSetFraming(Pin, F.Layout.Bytes) : Status;
}

/* The engine opens and starts the hub client when the first pin leaves
 * STOP and stops it when the last pin returns there. Held frames go back
 * empty whenever a pin leaves RUN. */
static NTSTATUS CapturePinSetDeviceState(PKSPIN Pin, KSSTATE To, KSSTATE From)
{
    CAPTURE_DEVICE *Dev = CaptureDevice(KsPinGetDevice(Pin));
    CAPTURE_PIN *P = &Dev->Pins[Pin->Id];
    PIKSREFERENCECLOCK Clock = NULL, Old = NULL;
    NTSTATUS Status;
    if (From == KSSTATE_STOP && To != KSSTATE_STOP && !NT_SUCCESS(KsPinGetReferenceClockInterface(Pin, &Clock)))
        Clock = NULL;
    CaptureLock(Dev);
    if (P->Pin != Pin) {
        Status = To == KSSTATE_STOP ? STATUS_SUCCESS : STATUS_INVALID_DEVICE_STATE;
    } else {
        Status = CaptureNtStatus(MtkCaptureSetState(Dev->Engine, Pin->Id, (MTK_CAPTURE_PIN_STATE)To));
        if (NT_SUCCESS(Status)) {
            if (To != KSSTATE_RUN) CaptureDrain(P);
            if (To == KSSTATE_STOP) {
                Old = P->Clock;
                P->Clock = NULL;
            } else if (Clock) {
                Old = P->Clock;
                P->Clock = Clock;
                Clock = NULL;
            }
        }
    }
    CaptureUnlock(Dev);
    if (Clock) Clock->lpVtbl->Release(Clock);
    if (Old) Old->lpVtbl->Release(Old);
    if (NT_SUCCESS(Status) && To == KSSTATE_RUN) KsPinAttemptProcessing(Pin, TRUE);
    return Status;
}

static void CapturePinReset(PKSPIN Pin)
{
    CAPTURE_DEVICE *Dev = CaptureDevice(KsPinGetDevice(Pin));
    CAPTURE_PIN *P = &Dev->Pins[Pin->Id];
    CaptureLock(Dev);
    if (P->Pin == Pin) CaptureDrain(P);
    CaptureUnlock(Dev);
}

static const KSPIN_DISPATCH CapturePinDispatch = {
    CapturePinCreate,          /* Create */
    CapturePinClose,           /* Close */
    CapturePinProcess,         /* Process */
    CapturePinReset,           /* Reset */
    CapturePinSetDataFormat,   /* SetDataFormat */
    CapturePinSetDeviceState,  /* SetDeviceState */
    NULL,                      /* Connect */
    NULL,                      /* Disconnect */
    NULL,                      /* Clock */
    NULL                       /* Allocator */
};

/* Framing as DECLARE_SIMPLE_FRAMING_EX would give it: preferences only, so
 * the client may allocate frames as it likes. Each pin edits its own copy
 * to the frame size of its format. */
static void CaptureFillFraming(KSALLOCATOR_FRAMING_EX *Framing)
{
    KS_FRAMING_ITEM *Item = &Framing->FramingItem[0];
    RtlZeroMemory(Framing, sizeof(*Framing));
    Framing->CountItems = 1;
    Framing->OutputCompression.RatioNumerator = 1;
    Framing->OutputCompression.RatioDenominator = 1;
    Item->MemoryType = CaptureNonPaged;
    Item->BusType = CaptureDontCare;
    Item->Flags = KSALLOCATOR_REQUIREMENTF_SYSTEM_MEMORY | KSALLOCATOR_REQUIREMENTF_PREFERENCES_ONLY;
    Item->Frames = 2;
    Item->PhysicalRange.MaxFrameSize = (ULONG)-1;
    Item->PhysicalRange.Stepping = 1;
    Item->FramingRange.Range.Stepping = 1;
}

static void CaptureFillPins(CAPTURE_DEVICE *Dev)
{
    CaptureFillFraming(&Dev->Framing);
    for (ULONG I = 0; I < MTK_CAPTURE_PINS; ++I) {
        KSPIN_DESCRIPTOR_EX *D = &Dev->PinDescriptors[I];
        RtlZeroMemory(D, sizeof(*D));
        D->Dispatch = &CapturePinDispatch;
        D->PinDescriptor.DataRangesCount = Dev->RangeCount;
        D->PinDescriptor.DataRanges = Dev->RangeList;
        D->PinDescriptor.DataFlow = KSPIN_DATAFLOW_OUT;
        D->PinDescriptor.Communication = KSPIN_COMMUNICATION_BOTH;
        D->PinDescriptor.Category = I == MTK_CAPTURE_PIN_STILL ? &CapturePinStill : &CapturePinCapture;
        D->PinDescriptor.Name = D->PinDescriptor.Category;
        D->Flags = KSPIN_FLAG_PROCESS_IN_RUN_STATE_ONLY;
        D->InstancesPossible = 1;
        D->InstancesNecessary = I == MTK_CAPTURE_PIN_VIDEO ? 1u : 0u;
        D->AllocatorFraming = &Dev->Framing;
        D->IntersectHandler = CaptureIntersect;
    }
}

/* ---- Filter dispatch ------------------------------------------------------ */

static NTSTATUS CaptureFilterCreate(PKSFILTER Filter, PIRP Irp)
{
    CAPTURE_DEVICE *Dev = CaptureDevice(KsFilterGetDevice(Filter));
    NTSTATUS Status = STATUS_SUCCESS;
    UNREFERENCED_PARAMETER(Irp);
    CaptureLock(Dev);
    if (!Dev->EngineReady) Status = STATUS_DEVICE_NOT_CONNECTED;
    else Dev->Filters++;
    CaptureUnlock(Dev);
    return Status;
}

static NTSTATUS CaptureFilterClose(PKSFILTER Filter, PIRP Irp)
{
    CAPTURE_DEVICE *Dev = CaptureDevice(KsFilterGetDevice(Filter));
    UNREFERENCED_PARAMETER(Irp);
    CaptureLock(Dev);
    /* The last client gone: close the hub client, forget flash and torch. */
    if (Dev->Filters && --Dev->Filters == 0) MtkCaptureRelease(Dev->Engine);
    CaptureUnlock(Dev);
    return STATUS_SUCCESS;
}

static const KSFILTER_DISPATCH CaptureFilterDispatch = {
    CaptureFilterCreate, CaptureFilterClose, NULL, NULL
};

/* ---- PROPSETID_VIDCAP_VIDEOCONTROL (StreamIndex is the pin id) ---------- */

static NTSTATUS CaptureGetCaps(PIRP Irp, PKSIDENTIFIER Request, PVOID Data)
{
    const KSPROPERTY_VIDEOCONTROL_CAPS_S *In = (const KSPROPERTY_VIDEOCONTROL_CAPS_S *)Request;
    KSPROPERTY_VIDEOCONTROL_CAPS_S *Out = Data;
    if (In->StreamIndex >= MTK_CAPTURE_PINS) return STATUS_INVALID_PARAMETER;
    Out->Property = In->Property;
    Out->StreamIndex = In->StreamIndex;
    Out->VideoControlCaps = In->StreamIndex == MTK_CAPTURE_PIN_STILL ? CAPTURE_STILL_CAPS : 0u;
    Irp->IoStatus.Information = sizeof(*Out);
    return STATUS_SUCCESS;
}

static NTSTATUS CaptureGetMode(PIRP Irp, PKSIDENTIFIER Request, PVOID Data)
{
    const KSPROPERTY_VIDEOCONTROL_MODE_S *In = (const KSPROPERTY_VIDEOCONTROL_MODE_S *)Request;
    KSPROPERTY_VIDEOCONTROL_MODE_S *Out = Data;
    CAPTURE_DEVICE *Dev = CaptureFromIrp(Irp);
    if (!Dev || In->StreamIndex >= MTK_CAPTURE_PINS) return STATUS_INVALID_PARAMETER;
    Out->Property = In->Property;
    Out->StreamIndex = In->StreamIndex;
    Out->Mode = Dev->Pins[In->StreamIndex].Mode;
    Irp->IoStatus.Information = sizeof(*Out);
    return STATUS_SUCCESS;
}

/* Trigger latches one still for the still pin; ExternalTriggerEnable is
 * remembered (there is no hardware button). */
static NTSTATUS CaptureSetMode(PIRP Irp, PKSIDENTIFIER Request, PVOID Data)
{
    const KSPROPERTY_VIDEOCONTROL_MODE_S *In = (const KSPROPERTY_VIDEOCONTROL_MODE_S *)Request;
    const KSPROPERTY_VIDEOCONTROL_MODE_S *Value = Data;
    CAPTURE_DEVICE *Dev = CaptureFromIrp(Irp);
    LONG Mode = Value->Mode;
    NTSTATUS Status = STATUS_SUCCESS;
    if (!Dev || In->StreamIndex >= MTK_CAPTURE_PINS) return STATUS_INVALID_PARAMETER;
    if (In->StreamIndex != MTK_CAPTURE_PIN_STILL) return Mode ? STATUS_INVALID_PARAMETER : STATUS_SUCCESS;
    if (Mode & ~(LONG)CAPTURE_STILL_CAPS) return STATUS_INVALID_PARAMETER;
    CaptureLock(Dev);
    if (Mode & KS_VideoControlFlag_Trigger) {
        Status = Dev->Pins[MTK_CAPTURE_PIN_STILL].Pin ? CaptureNtStatus(MtkCaptureTrigger(Dev->Engine))
                                                     : STATUS_INVALID_DEVICE_STATE;
    }
    if (NT_SUCCESS(Status)) Dev->Pins[MTK_CAPTURE_PIN_STILL].Mode = Mode & KS_VideoControlFlag_ExternalTriggerEnable;
    CaptureUnlock(Dev);
    return Status;
}

static NTSTATUS CaptureGetFrameRates(PIRP Irp, PKSIDENTIFIER Request, PVOID Data)
{
    const KSPROPERTY_VIDEOCONTROL_FRAME_RATES_S *In = (const KSPROPERTY_VIDEOCONTROL_FRAME_RATES_S *)Request;
    CAPTURE_DEVICE *Dev = CaptureFromIrp(Irp);
    ULONG Size = sizeof(KSMULTIPLE_ITEM) + CAPTURE_FRAME_RATES * sizeof(LONGLONG);
    ULONG Length = IoGetCurrentIrpStackLocation(Irp)->Parameters.DeviceIoControl.OutputBufferLength;
    const KS_BITMAPINFOHEADER *Bmi;
    KSMULTIPLE_ITEM *Item = Data;
    LONGLONG *Intervals;
    if (!Dev || In->StreamIndex >= MTK_CAPTURE_PINS || In->RangeIndex >= Dev->RangeCount)
        return STATUS_INVALID_PARAMETER;
    Bmi = In->RangeIndex < Dev->RangeCount / 2u
              ? &Dev->Ranges[In->RangeIndex].VideoInfoHeader.bmiHeader
              : &Dev->Ranges2[In->RangeIndex - Dev->RangeCount / 2u].VideoInfoHeader.bmiHeader;
    if (In->Dimensions.cx != Bmi->biWidth ||
        (In->Dimensions.cy != Bmi->biHeight && In->Dimensions.cy != -Bmi->biHeight))
        return STATUS_INVALID_PARAMETER;
    if (!Length) {
        Irp->IoStatus.Information = Size;
        return STATUS_BUFFER_OVERFLOW;
    }
    if (Length < Size) return STATUS_BUFFER_TOO_SMALL;
    Item->Size = Size;
    Item->Count = CAPTURE_FRAME_RATES;
    Intervals = (LONGLONG *)(Item + 1);
    for (ULONG I = 0; I < CAPTURE_FRAME_RATES; ++I)
        Intervals[I] = (LONGLONG)Dev->Sensor.FrameInterval << I;
    Irp->IoStatus.Information = Size;
    return STATUS_SUCCESS;
}

/* Explicit client roll is applied on top of the board's mount correction.
 * Windows Camera can use the platform orientation sensor and the ACPI panel
 * information with the default zero roll. */
static const KSPROPERTY_STEPPING_LONG CaptureRollRange = {
    .SteppingDelta = 90,
    .Bounds = {.SignedMinimum = -180, .SignedMaximum = 180}
};
static const LONG CaptureRollDefault = 0;
static const KSPROPERTY_MEMBERSLIST CaptureRollMembers[] = {
    {{KSPROPERTY_MEMBER_STEPPEDRANGES, sizeof(CaptureRollRange), 1, 0}, &CaptureRollRange},
    {{KSPROPERTY_MEMBER_VALUES, sizeof(CaptureRollDefault), 1, KSPROPERTY_MEMBER_FLAG_DEFAULT}, &CaptureRollDefault}
};
static const KSPROPERTY_VALUES CaptureRollValues = {
    .PropTypeSet = {.Set = CAPTURE_GUID(STATIC_KSPROPTYPESETID_General), .Id = VT_I4},
    .MembersListCount = SIZEOF_ARRAY(CaptureRollMembers),
    .MembersList = CaptureRollMembers
};

static NTSTATUS CaptureGetRoll(PIRP Irp, PKSIDENTIFIER Request, PVOID Data)
{
    CAPTURE_DEVICE *Dev = CaptureFromIrp(Irp);
    KSPROPERTY_CAMERACONTROL_S *Out = Data;
    if (!Dev || !Dev->Engine) return STATUS_INVALID_DEVICE_STATE;
    CaptureLock(Dev);
    LONG Angle = Dev->Engine->Roll;
    CaptureUnlock(Dev);
    *Out = (KSPROPERTY_CAMERACONTROL_S){
        .Property = *Request, .Value = Angle,
        .Flags = KSPROPERTY_CAMERACONTROL_FLAGS_MANUAL,
        .Capabilities = KSPROPERTY_CAMERACONTROL_FLAGS_MANUAL
    };
    Irp->IoStatus.Information = sizeof(*Out);
    return STATUS_SUCCESS;
}

static NTSTATUS CaptureSetRoll(PIRP Irp, PKSIDENTIFIER Request, PVOID Data)
{
    CAPTURE_DEVICE *Dev = CaptureFromIrp(Irp);
    const KSPROPERTY_CAMERACONTROL_S *In = Data;
    UNREFERENCED_PARAMETER(Request);
    if (!Dev || !Dev->Engine) return STATUS_INVALID_DEVICE_STATE;
    if (In->Flags & ~KSPROPERTY_CAMERACONTROL_FLAGS_MANUAL) return STATUS_INVALID_PARAMETER;
    CaptureLock(Dev);
    NTSTATUS Status = CaptureNtStatus(MtkCaptureSetRoll(Dev->Engine, In->Value));
    CaptureUnlock(Dev);
    return Status;
}

/* ---- KSPROPERTYSETID_ExtendedCameraControl (filter scope) --------------- */

static ULONGLONG CaptureFlashFlags(MTK_CAPTURE_FLASH_MODE Mode)
{
    return Mode == MtkCaptureFlashOn ? KSCAMERA_EXTENDEDPROP_FLASH_ON
         : Mode == MtkCaptureFlashAuto ? KSCAMERA_EXTENDEDPROP_FLASH_AUTO
                                       : KSCAMERA_EXTENDEDPROP_FLASH_OFF;
}

static void CaptureFillExtended(CAPTURE_EXTENDED *Out, ULONGLONG Capability, ULONGLONG Flags)
{
    RtlZeroMemory(Out, sizeof(*Out));
    Out->Header.Version = 1;
    Out->Header.PinId = KSCAMERA_EXTENDEDPROP_FILTERSCOPE;
    Out->Header.Size = sizeof(*Out);
    Out->Header.Result = 0;
    Out->Header.Capability = Capability;
    Out->Header.Flags = Flags;
    Out->Value.Value.ul = 100;  /* one brightness: full power */
}

static NTSTATUS CaptureCheckExtended(const CAPTURE_EXTENDED *In)
{
    if (In->Header.Version != 1 || In->Header.PinId != KSCAMERA_EXTENDEDPROP_FILTERSCOPE ||
        In->Header.Size < sizeof(*In))
        return STATUS_INVALID_PARAMETER;
    return STATUS_SUCCESS;
}

static NTSTATUS CaptureGetFlash(PIRP Irp, PKSIDENTIFIER Request, PVOID Data)
{
    CAPTURE_DEVICE *Dev = CaptureFromIrp(Irp);
    MTK_CAPTURE_FLASH_MODE Mode;
    UNREFERENCED_PARAMETER(Request);
    if (!Dev) return STATUS_INVALID_PARAMETER;
    CaptureLock(Dev);
    Mode = Dev->Engine->FlashMode;
    CaptureUnlock(Dev);
    CaptureFillExtended(Data, KSCAMERA_EXTENDEDPROP_FLASH_ON | KSCAMERA_EXTENDEDPROP_FLASH_AUTO,
        CaptureFlashFlags(Mode));
    Irp->IoStatus.Information = sizeof(CAPTURE_EXTENDED);
    return STATUS_SUCCESS;
}

static NTSTATUS CaptureSetFlash(PIRP Irp, PKSIDENTIFIER Request, PVOID Data)
{
    CAPTURE_DEVICE *Dev = CaptureFromIrp(Irp);
    const CAPTURE_EXTENDED *In = Data;
    MTK_CAPTURE_FLASH_MODE Mode;
    NTSTATUS Status;
    UNREFERENCED_PARAMETER(Request);
    if (!Dev) return STATUS_INVALID_PARAMETER;
    Status = CaptureCheckExtended(In);
    if (!NT_SUCCESS(Status)) return Status;
    if (In->Header.Flags == KSCAMERA_EXTENDEDPROP_FLASH_OFF) Mode = MtkCaptureFlashOff;
    else if (In->Header.Flags == KSCAMERA_EXTENDEDPROP_FLASH_ON) Mode = MtkCaptureFlashOn;
    else if (In->Header.Flags == KSCAMERA_EXTENDEDPROP_FLASH_AUTO) Mode = MtkCaptureFlashAuto;
    else return STATUS_INVALID_PARAMETER;
    CaptureLock(Dev);
    Status = CaptureNtStatus(MtkCaptureSetFlashMode(Dev->Engine, Mode));
    CaptureUnlock(Dev);
    return Status;
}

static NTSTATUS CaptureGetTorch(PIRP Irp, PKSIDENTIFIER Request, PVOID Data)
{
    CAPTURE_DEVICE *Dev = CaptureFromIrp(Irp);
    UCHAR Torch;
    UNREFERENCED_PARAMETER(Request);
    if (!Dev) return STATUS_INVALID_PARAMETER;
    CaptureLock(Dev);
    Torch = Dev->Engine->Torch;
    CaptureUnlock(Dev);
    CaptureFillExtended(Data, KSCAMERA_EXTENDEDPROP_VIDEOTORCH_ON,
        Torch ? KSCAMERA_EXTENDEDPROP_VIDEOTORCH_ON : KSCAMERA_EXTENDEDPROP_VIDEOTORCH_OFF);
    Irp->IoStatus.Information = sizeof(CAPTURE_EXTENDED);
    return STATUS_SUCCESS;
}

static NTSTATUS CaptureSetTorch(PIRP Irp, PKSIDENTIFIER Request, PVOID Data)
{
    CAPTURE_DEVICE *Dev = CaptureFromIrp(Irp);
    const CAPTURE_EXTENDED *In = Data;
    NTSTATUS Status;
    UNREFERENCED_PARAMETER(Request);
    if (!Dev) return STATUS_INVALID_PARAMETER;
    Status = CaptureCheckExtended(In);
    if (!NT_SUCCESS(Status)) return Status;
    if (In->Header.Flags != KSCAMERA_EXTENDEDPROP_VIDEOTORCH_OFF &&
        In->Header.Flags != KSCAMERA_EXTENDEDPROP_VIDEOTORCH_ON)
        return STATUS_INVALID_PARAMETER;
    CaptureLock(Dev);
    Status = CaptureNtStatus(MtkCaptureSetTorch(Dev->Engine, In->Header.Flags ? 1u : 0u));
    CaptureUnlock(Dev);
    return Status;
}

/* DEFINE_KSPROPERTY_ITEM without the casts, naming the union members. */
#define CAPTURE_PROPERTY(Id, Get, PropertySize, DataSize, Set) \
    {.PropertyId = (Id), .GetPropertyHandler = (Get), .MinProperty = (PropertySize), .MinData = (DataSize), \
     .SetPropertyHandler = (Set)}

static const KSPROPERTY_ITEM CaptureVideoControlItems[] = {
    CAPTURE_PROPERTY(KSPROPERTY_VIDEOCONTROL_CAPS, CaptureGetCaps, sizeof(KSPROPERTY_VIDEOCONTROL_CAPS_S),
        sizeof(KSPROPERTY_VIDEOCONTROL_CAPS_S), NULL),
    CAPTURE_PROPERTY(KSPROPERTY_VIDEOCONTROL_FRAME_RATES, CaptureGetFrameRates,
        sizeof(KSPROPERTY_VIDEOCONTROL_FRAME_RATES_S), 0, NULL),
    CAPTURE_PROPERTY(KSPROPERTY_VIDEOCONTROL_MODE, CaptureGetMode, sizeof(KSPROPERTY_VIDEOCONTROL_MODE_S),
        sizeof(KSPROPERTY_VIDEOCONTROL_MODE_S), CaptureSetMode),
};

static const KSPROPERTY_ITEM CaptureCameraControlItems[] = {
    {.PropertyId = KSPROPERTY_CAMERACONTROL_ROLL, .GetPropertyHandler = CaptureGetRoll,
     .MinProperty = sizeof(KSPROPERTY), .MinData = sizeof(KSPROPERTY_CAMERACONTROL_S),
     .SetPropertyHandler = CaptureSetRoll, .Values = &CaptureRollValues},
};

static const KSPROPERTY_ITEM CaptureExtendedItems[] = {
    CAPTURE_PROPERTY(KSPROPERTY_CAMERACONTROL_EXTENDED_TORCHMODE, CaptureGetTorch, sizeof(KSPROPERTY),
        sizeof(CAPTURE_EXTENDED), CaptureSetTorch),
    CAPTURE_PROPERTY(KSPROPERTY_CAMERACONTROL_EXTENDED_FLASHMODE, CaptureGetFlash, sizeof(KSPROPERTY),
        sizeof(CAPTURE_EXTENDED), CaptureSetFlash),
};

static const KSPROPERTY_SET CapturePropertySets[] = {
    DEFINE_KSPROPERTY_SET(&CaptureVideoControl, SIZEOF_ARRAY(CaptureVideoControlItems), CaptureVideoControlItems,
        0, NULL),
    DEFINE_KSPROPERTY_SET(&CaptureCameraControl, SIZEOF_ARRAY(CaptureCameraControlItems), CaptureCameraControlItems,
        0, NULL),
    DEFINE_KSPROPERTY_SET(&CaptureExtendedControl, SIZEOF_ARRAY(CaptureExtendedItems), CaptureExtendedItems,
        0, NULL),
};

/* Flash and torch exist only on a slot the LED serves. */
static const KSAUTOMATION_TABLE CaptureFilterAutomation = {
    2, sizeof(KSPROPERTY_ITEM), CapturePropertySets,
    DEFINE_KSAUTOMATION_METHODS_NULL,
    DEFINE_KSAUTOMATION_EVENTS_NULL
};

static const KSAUTOMATION_TABLE CaptureFilterAutomationFlash = {
    DEFINE_KSAUTOMATION_PROPERTIES(CapturePropertySets),
    DEFINE_KSAUTOMATION_METHODS_NULL,
    DEFINE_KSAUTOMATION_EVENTS_NULL
};
