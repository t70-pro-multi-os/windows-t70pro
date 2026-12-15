// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_USB_ISOCHRONOUS_H
#define MTK_USB_ISOCHRONOUS_H

#include <ntddk.h>
#include <usb.h>
#include <stddef.h>

#define USB_ISO_FS_MAX_PACKETS 255U
#define USB_ISO_HS_MAX_PACKETS 1024U

typedef struct {
    ULONGLONG ExtendedFrame;
    ULONGLONG SampleTimeUs;
    BOOLEAN Valid;
} USB_ISO_FRAME_CLOCK;

typedef struct {
    ULONG StartFrame;
    ULONG NextPacket;
    ULONG TransferredBytes;
    ULONG ErrorCount;
    ULONG LateCount;
    BOOLEAN Finished;
} USB_ISO_REQUEST;

typedef struct {
    ULONG Frame;
    UCHAR Microframe;
} USB_ISO_SLOT;

// Reset this clock on loss of the hardware frame epoch (such as a bus reset).
// Between samples the MUSB frame counter must have been running. Use the
// monotonic host time to pick the nearest wrap across a long sampling gap.
// The returned ULONG is in the USB stack's 32-bit frame-number domain.
static inline ULONG UsbIsoSampleFrame(USB_ISO_FRAME_CLOCK *Clock, USHORT Raw11,
                                      ULONGLONG NowUs)
{
    const ULONG Mask = 0x7ffU, Half = 0x400U, Wrap = 0x800U;
    const ULONG Raw = (ULONG)Raw11 & Mask;

    if (!Clock->Valid) {
        Clock->ExtendedFrame = Raw;
        Clock->SampleTimeUs = NowUs;
        Clock->Valid = TRUE;
        return Raw;
    }
    if (NowUs < Clock->SampleTimeUs) return (ULONG)Clock->ExtendedFrame;

    const ULONGLONG Elapsed = (NowUs - Clock->SampleTimeUs) / 1000U;
    ULONGLONG Delta = (Raw - (ULONG)Clock->ExtendedFrame) & Mask;
    if (Delta > Elapsed && Delta - Elapsed >= Half) return (ULONG)Clock->ExtendedFrame;
    if (Elapsed >= Delta) Delta += ((Elapsed - Delta + Half - 1U) / Wrap) * Wrap;
    if (Delta > ~0ULL - Clock->ExtendedFrame) return (ULONG)Clock->ExtendedFrame;

    Clock->ExtendedFrame += Delta;
    Clock->SampleTimeUs = NowUs;
    return (ULONG)Clock->ExtendedFrame;
}

// The caller holds a kernel URB with readable storage through Hdr.Length.
// Compare the variable array extent before accessing any packet descriptor.
static inline BOOLEAN UsbIsoHasPacketArray(const struct _URB_ISOCH_TRANSFER *Iso)
{
    const SIZE_T Prefix = offsetof(struct _URB_ISOCH_TRANSFER, IsoPacket);
    if (!Iso || Iso->Hdr.Function != URB_FUNCTION_ISOCH_TRANSFER || Iso->Hdr.Length < Prefix)
        return FALSE;

    const ULONG Count = Iso->NumberOfPackets;
    // GET_ISO_URB_SIZE in the WDK can include spare descriptor storage.
    return Count && Count <= USB_ISO_HS_MAX_PACKETS &&
           Iso->Hdr.Length >= Prefix + (SIZE_T)Count * sizeof(USBD_ISO_PACKET_DESCRIPTOR);
}

// The last span ends at TransferBufferLength. Equal offsets describe a
// zero-byte packet. Keep the offsets and buffer length stable until Finish.
static inline BOOLEAN UsbIsoReadSpan(const struct _URB_ISOCH_TRANSFER *Iso, ULONG Index,
                                     PULONG Offset, PULONG Length)
{
    if (Index >= Iso->NumberOfPackets) return FALSE;
    const ULONG Start = Iso->IsoPacket[Index].Offset;
    const ULONG End = Index + 1U == Iso->NumberOfPackets ? Iso->TransferBufferLength
                                                       : Iso->IsoPacket[Index + 1U].Offset;
    if (Start > End || End > Iso->TransferBufferLength) return FALSE;

    *Offset = Start;
    *Length = End - Start;
    return TRUE;
}

static inline BOOLEAN UsbIsoPacketSpan(PURB Urb, ULONG Index, PULONG Offset, PULONG Length)
{
    return Urb && Offset && Length && UsbIsoHasPacketArray(&Urb->UrbIsochronousTransfer) &&
           UsbIsoReadSpan(&Urb->UrbIsochronousTransfer, Index, Offset, Length);
}

// MaxPacket is the effective bytes per service interval. MaxBuffer is the
// caller's verified backing-buffer limit. This helper never maps a buffer
// or inspects an MDL. Apply the separate speed/interval count check below.
static inline BOOLEAN UsbIsoValidateUrb(PURB Urb, UCHAR EndpointAddress,
                                        USHORT MaxPacket, ULONG MaxBuffer)
{
    const ULONG Flags = USBD_TRANSFER_DIRECTION_IN | USBD_SHORT_TRANSFER_OK |
                        USBD_START_ISO_TRANSFER_ASAP;
    if (!Urb || !MaxPacket || MaxPacket > 3072U ||
        !UsbIsoHasPacketArray(&Urb->UrbIsochronousTransfer)) return FALSE;

    const struct _URB_ISOCH_TRANSFER *Iso = &Urb->UrbIsochronousTransfer;
    const BOOLEAN Input = (Iso->TransferFlags & USBD_TRANSFER_DIRECTION_IN) != 0;
    if ((Iso->TransferFlags & ~Flags) || Input != ((EndpointAddress & 0x80U) != 0) ||
        Iso->TransferBufferLength > MaxBuffer || Iso->UrbLink ||
        (Iso->TransferBuffer && Iso->TransferBufferMDL) ||
        (Iso->TransferBufferLength && !Iso->TransferBuffer && !Iso->TransferBufferMDL))
        return FALSE;

    for (ULONG Index = 0; Index < Iso->NumberOfPackets; ++Index) {
        ULONG Offset, Length;
        if (!UsbIsoReadSpan(Iso, Index, &Offset, &Length) || Length > MaxPacket) return FALSE;
    }
    return TRUE;
}

// Decode an active USB 2.0 ISO endpoint descriptor. The three output
// locations are required and distinct. Windows URB interval and packet-count
// limits are checked separately by UsbIsoValidatePacketCount.
static inline BOOLEAN UsbIsoDecodePayload(USB_DEVICE_SPEED Speed, UCHAR Interval,
                                          USHORT wMaxPacketSize, PUSHORT TransactionBytes,
                                          PUCHAR Transactions, PUSHORT IntervalBytes)
{
    if (!TransactionBytes || !Transactions || !IntervalBytes || (wMaxPacketSize & 0xe000U))
        return FALSE;

    const USHORT Bytes = (USHORT)(wMaxPacketSize & 0x07ffU);
    const UCHAR Count = (UCHAR)(((wMaxPacketSize >> 11) & 3U) + 1U);
    if (!Bytes || Count > 3U) return FALSE;

    if (Speed == UsbFullSpeed) {
        if (Interval != 1U || Count != 1U || Bytes > 1023U) return FALSE;
    } else {
        if (Speed != UsbHighSpeed || !Interval || Interval > 16U || Bytes > 1024U)
            return FALSE;

        // USB 2.0 section 5.6.4 and Table 9-14: high-bandwidth ISO
        // runs every microframe, with minimum payloads of 513 or 683 bytes.
        if (Count > 1U && (Interval != 1U || Bytes < (Count == 2U ? 513U : 683U)))
            return FALSE;
    }

    *TransactionBytes = Bytes;
    *Transactions = Count;
    *IntervalBytes = (USHORT)(Bytes * Count);
    return TRUE;
}

// Windows treats full-speed ISO as one packet per frame. High-speed ISO
// accepts polling periods up to eight microframes (bInterval 1 through 4).
static inline UCHAR UsbIsoPacketsPerFrame(USB_DEVICE_SPEED Speed, UCHAR Interval)
{
    if (Speed == UsbFullSpeed) return 1;
    if (Speed != UsbHighSpeed || Interval < 1U || Interval > 4U) return 0;
    return (UCHAR)(8U >> (Interval - 1U));
}

static inline BOOLEAN UsbIsoValidatePacketCount(ULONG Count, USB_DEVICE_SPEED Speed, UCHAR Interval)
{
    const UCHAR PerFrame = UsbIsoPacketsPerFrame(Speed, Interval);
    const ULONG Limit = Speed == UsbFullSpeed ? USB_ISO_FS_MAX_PACKETS : USB_ISO_HS_MAX_PACKETS;
    return PerFrame && Count && Count <= Limit && (Count % PerFrame) == 0;
}

// Strict WDK start window, with unsigned subtraction across the ULONG wrap.
static inline BOOLEAN UsbIsoStartFrameInRange(ULONG CurrentFrame, ULONG StartFrame)
{
    return StartFrame - CurrentFrame < USBD_ISO_START_FRAME_RANGE ||
           CurrentFrame - StartFrame < USBD_ISO_START_FRAME_RANGE;
}

// NextAsapFrame is the next frame on this pipe, or NULL for a new run.
// Preserve a late continuation so that its late slots can be completed as
// late. Drop the continuation on pipe reset or after 1024 frames idle.
static inline USBD_STATUS UsbIsoPlanStartFrame(PURB Urb, ULONG CurrentFrame, ULONG FirstAsapFrame,
                                               const ULONG *NextAsapFrame, PULONG StartFrame)
{
    if (!Urb || !StartFrame || !UsbIsoHasPacketArray(&Urb->UrbIsochronousTransfer))
        return USBD_STATUS_INVALID_PARAMETER;

    const struct _URB_ISOCH_TRANSFER *Iso = &Urb->UrbIsochronousTransfer;
    if (Iso->TransferFlags & USBD_START_ISO_TRANSFER_ASAP) {
        *StartFrame = NextAsapFrame ? *NextAsapFrame : FirstAsapFrame;
        return USBD_STATUS_SUCCESS;
    }
    if (!UsbIsoStartFrameInRange(CurrentFrame, Iso->StartFrame)) return USBD_STATUS_BAD_START_FRAME;
    *StartFrame = Iso->StartFrame;
    return USBD_STATUS_SUCCESS;
}

// Valid layouts contain whole frames. The owner may use Microframe for
// controllers that can schedule finer than one millisecond.
static inline USB_ISO_SLOT UsbIsoPacketSlot(ULONG StartFrame, ULONG Index, UCHAR PacketsPerFrame)
{
    USB_ISO_SLOT Slot = {StartFrame, 0};
    if (PacketsPerFrame) {
        Slot.Frame += Index / PacketsPerFrame;
        Slot.Microframe = (UCHAR)((Index % PacketsPerFrame) * (8U / PacketsPerFrame));
    }
    return Slot;
}

// Use for nearby frame counters, including comparisons across ULONG wrap.
static inline BOOLEAN UsbIsoFrameBefore(ULONG Left, ULONG Right)
{
    const ULONG Ahead = Right - Left;
    return Ahead && Ahead < 0x80000000UL;
}

static inline void UsbIsoInitRequest(USB_ISO_REQUEST *Request, ULONG StartFrame)
{
    const USB_ISO_REQUEST Initial = {StartFrame, 0, 0, 0, 0, FALSE};
    *Request = Initial;
}

// The owner serializes completion and records packets in index order. A
// short IN packet succeeds regardless of USBD_SHORT_TRANSFER_OK. Failed
// packets contribute no bytes. Actual is the bus result, not the span.
static inline BOOLEAN UsbIsoRecordPacket(PURB Urb, USB_ISO_REQUEST *Request, ULONG Index,
                                         USBD_STATUS Status, ULONG Actual)
{
    ULONG Offset, Length;
    if (!Request || Request->Finished || Index != Request->NextPacket ||
        (Status != USBD_STATUS_SUCCESS && !USBD_ERROR(Status)) ||
        !UsbIsoPacketSpan(Urb, Index, &Offset, &Length))
        return FALSE;

    struct _URB_ISOCH_TRANSFER *Iso = &Urb->UrbIsochronousTransfer;
    const BOOLEAN Input = (Iso->TransferFlags & USBD_TRANSFER_DIRECTION_IN) != 0;
    if (Status == USBD_STATUS_SUCCESS && Actual > Length) Status = USBD_STATUS_DATA_OVERRUN;
    if (Status == USBD_STATUS_SUCCESS && !Input && Actual < Length) Status = USBD_STATUS_DATA_UNDERRUN;
    if (Status != USBD_STATUS_SUCCESS) {
        Actual = 0;
        ++Request->ErrorCount;
        if (Status == USBD_STATUS_ISO_NOT_ACCESSED_LATE) ++Request->LateCount;
    }
    Iso->IsoPacket[Index].Status = Status;
    Iso->IsoPacket[Index].Length = Input ? Actual : 0;
    Request->TransferredBytes += Actual;
    ++Request->NextPacket;
    return TRUE;
}

// Cancellation preserves completed packets and marks every unretired packet
// canceled. A normal completion is valid only after every packet is recorded.
static inline BOOLEAN UsbIsoFinishRequest(PURB Urb, USB_ISO_REQUEST *Request, BOOLEAN Cancelled)
{
    if (!Urb || !Request || Request->Finished || !UsbIsoHasPacketArray(&Urb->UrbIsochronousTransfer))
        return FALSE;

    struct _URB_ISOCH_TRANSFER *Iso = &Urb->UrbIsochronousTransfer;
    const ULONG Count = Iso->NumberOfPackets;
    if (Request->NextPacket > Count || (!Cancelled && Request->NextPacket != Count)) return FALSE;

    if (Cancelled) {
        while (Request->NextPacket < Count) {
            PUSBD_ISO_PACKET_DESCRIPTOR Packet = &Iso->IsoPacket[Request->NextPacket++];
            Packet->Length = 0;
            Packet->Status = USBD_STATUS_CANCELED;
            ++Request->ErrorCount;
        }
    }
    if (Iso->TransferFlags & USBD_START_ISO_TRANSFER_ASAP) Iso->StartFrame = Request->StartFrame;
    Iso->TransferBufferLength = Request->TransferredBytes;
    Iso->ErrorCount = Request->ErrorCount;
    if (Cancelled) Iso->Hdr.Status = USBD_STATUS_CANCELED;
    else if (Request->LateCount == Count) Iso->Hdr.Status = USBD_STATUS_ISO_NOT_ACCESSED_LATE;
    else if (Request->ErrorCount == Count) Iso->Hdr.Status = USBD_STATUS_ISOCH_REQUEST_FAILED;
    else Iso->Hdr.Status = USBD_STATUS_SUCCESS;
    Request->Finished = TRUE;
    return TRUE;
}

#endif
