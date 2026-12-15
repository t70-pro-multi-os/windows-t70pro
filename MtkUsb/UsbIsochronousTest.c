// SPDX-License-Identifier: BSD-2-Clause-Patent
// Standalone TestMain for the pinned WDK ARM64 harness.
#include <ntifs.h>
#include "UsbIsochronous.h"
#include <usbdlib.h>

_Static_assert(GET_ISO_URB_SIZE(1) >= offsetof(struct _URB_ISOCH_TRANSFER, IsoPacket) +
               sizeof(USBD_ISO_PACKET_DESCRIPTOR), "WDK minimum ISO URB extent");
_Static_assert(GET_ISO_URB_SIZE(1024) >= offsetof(struct _URB_ISOCH_TRANSFER, IsoPacket) +
               1024U * sizeof(USBD_ISO_PACKET_DESCRIPTOR), "WDK maximum ISO URB extent");

#define CHECK(Condition) do { if (!(Condition)) return __LINE__; } while (0)

static union {
    URB Align;
    UCHAR Bytes[GET_ISO_URB_SIZE(USB_ISO_HS_MAX_PACKETS)];
} UrbStore;

static UCHAR Data[64];

static PURB NewUrb(ULONG Packets, ULONG Bytes, ULONG Flags)
{
    for (SIZE_T Index = 0; Index < sizeof(UrbStore.Bytes); ++Index)
        ((volatile UCHAR *)UrbStore.Bytes)[Index] = 0;

    PURB Urb = &UrbStore.Align;
    Urb->UrbHeader.Length = (USHORT)GET_ISO_URB_SIZE(Packets);
    Urb->UrbHeader.Function = URB_FUNCTION_ISOCH_TRANSFER;
    Urb->UrbIsochronousTransfer.NumberOfPackets = Packets;
    Urb->UrbIsochronousTransfer.TransferBufferLength = Bytes;
    Urb->UrbIsochronousTransfer.TransferBuffer = Data;
    Urb->UrbIsochronousTransfer.TransferFlags = Flags;
    return Urb;
}

static PUSBD_ISO_PACKET_DESCRIPTOR Packet(PURB Urb, ULONG Index)
{
    return (PUSBD_ISO_PACKET_DESCRIPTOR)((PUCHAR)Urb +
        offsetof(struct _URB_ISOCH_TRANSFER, IsoPacket)) + Index;
}

static int TestDescriptorPayload(void)
{
    static const struct {
        USB_DEVICE_SPEED Speed;
        UCHAR Interval;
        USHORT MaxPacket;
        USHORT Bytes;
        UCHAR Count;
        USHORT Total;
    } Cases[] = {
        { UsbFullSpeed, 1, 1, 1, 1, 1 },
        { UsbFullSpeed, 1, 1023, 1023, 1, 1023 },
        { UsbFullSpeed, 1, 1024, 0, 0, 0 },
        { UsbFullSpeed, 0, 512, 0, 0, 0 },
        { UsbFullSpeed, 2, 512, 0, 0, 0 },
        { UsbFullSpeed, 1, 0, 0, 0, 0 },
        { UsbFullSpeed, 1, (1U << 11) | 513U, 0, 0, 0 },
        { UsbHighSpeed, 1, 1, 1, 1, 1 },
        { UsbHighSpeed, 4, 1024, 1024, 1, 1024 },
        { UsbHighSpeed, 16, 64, 64, 1, 64 },
        { UsbHighSpeed, 0, 1024, 0, 0, 0 },
        { UsbHighSpeed, 17, 1024, 0, 0, 0 },
        { UsbHighSpeed, 1, 0, 0, 0, 0 },
        { UsbHighSpeed, 1, 1025, 0, 0, 0 },
        { UsbHighSpeed, 1, (1U << 11) | 512U, 0, 0, 0 },
        { UsbHighSpeed, 1, (1U << 11) | 513U, 513, 2, 1026 },
        { UsbHighSpeed, 1, (1U << 11) | 1024U, 1024, 2, 2048 },
        { UsbHighSpeed, 2, (1U << 11) | 1024U, 0, 0, 0 },
        { UsbHighSpeed, 1, (2U << 11) | 682U, 0, 0, 0 },
        { UsbHighSpeed, 1, (2U << 11) | 683U, 683, 3, 2049 },
        { UsbHighSpeed, 1, (2U << 11) | 1024U, 1024, 3, 3072 },
        { UsbHighSpeed, 1, (2U << 11) | 1025U, 0, 0, 0 },
        { UsbHighSpeed, 4, (2U << 11) | 1024U, 0, 0, 0 },
        { UsbHighSpeed, 1, (3U << 11) | 1024U, 0, 0, 0 },
        { UsbHighSpeed, 1, (1U << 13) | 1024U, 0, 0, 0 },
        { UsbHighSpeed, 1, (1U << 14) | 1024U, 0, 0, 0 },
        { UsbHighSpeed, 1, (1U << 15) | 1024U, 0, 0, 0 },
        { UsbLowSpeed, 1, 8, 0, 0, 0 },
        { UsbSuperSpeed, 1, 1024, 0, 0, 0 },
    };
    for (SIZE_T Index = 0; Index < sizeof(Cases) / sizeof(Cases[0]); ++Index) {
        USHORT Bytes = 0xaaaa, Total = 0xbbbb;
        UCHAR Count = 0xcc;
        const BOOLEAN Valid = UsbIsoDecodePayload(Cases[Index].Speed, Cases[Index].Interval,
                                                   Cases[Index].MaxPacket, &Bytes, &Count, &Total);
        CHECK(Valid == (Cases[Index].Count != 0));
        if (Valid) {
            CHECK(Bytes == Cases[Index].Bytes && Count == Cases[Index].Count && Total == Cases[Index].Total);
        } else {
            CHECK(Bytes == 0xaaaa && Count == 0xcc && Total == 0xbbbb);
        }
    }

    USHORT Bytes = 0xaaaa, Total = 0xbbbb;
    UCHAR Count = 0xcc;
    CHECK(!UsbIsoDecodePayload(UsbHighSpeed, 1, 1024, NULL, &Count, &Total));
    CHECK(!UsbIsoDecodePayload(UsbHighSpeed, 1, 1024, &Bytes, NULL, &Total));
    CHECK(!UsbIsoDecodePayload(UsbHighSpeed, 1, 1024, &Bytes, &Count, NULL));
    CHECK(Bytes == 0xaaaa && Count == 0xcc && Total == 0xbbbb);
    return 0;
}

static int TestValidation(void)
{
    ULONG Offset, Length;
    PURB Urb = NewUrb(3, 13, USBD_TRANSFER_DIRECTION_IN | USBD_SHORT_TRANSFER_OK);
    struct _URB_ISOCH_TRANSFER *Iso = &Urb->UrbIsochronousTransfer;
    Packet(Urb, 0)->Offset = 1;
    Packet(Urb, 1)->Offset = 5;
    Packet(Urb, 2)->Offset = 5;
    Packet(Urb, 0)->Length = MAXULONG; // Only offsets are input.
    Packet(Urb, 0)->Status = USBD_STATUS_CANCELED;
    CHECK(UsbIsoValidateUrb(Urb, 0x82, 8, sizeof(Data)));
    CHECK(UsbIsoPacketSpan(Urb, 0, &Offset, &Length) && Offset == 1 && Length == 4);
    CHECK(UsbIsoPacketSpan(Urb, 1, &Offset, &Length) && Offset == 5 && Length == 0);
    CHECK(UsbIsoPacketSpan(Urb, 2, &Offset, &Length) && Offset == 5 && Length == 8);
    CHECK(!UsbIsoPacketSpan(Urb, 3, &Offset, &Length) && Offset == 5 && Length == 8);

    CHECK(!UsbIsoValidateUrb(Urb, 0x02, 8, sizeof(Data)));
    CHECK(!UsbIsoValidateUrb(Urb, 0x82, 7, sizeof(Data)));
    CHECK(!UsbIsoValidateUrb(Urb, 0x82, 8, 12));
    Iso->TransferFlags |= USBD_DEFAULT_PIPE_TRANSFER;
    CHECK(!UsbIsoValidateUrb(Urb, 0x82, 8, sizeof(Data)));
    Iso->TransferFlags &= ~USBD_DEFAULT_PIPE_TRANSFER;

    Packet(Urb, 2)->Offset = 4;
    CHECK(!UsbIsoValidateUrb(Urb, 0x82, 8, sizeof(Data)));
    Packet(Urb, 2)->Offset = 14;
    CHECK(!UsbIsoValidateUrb(Urb, 0x82, 8, sizeof(Data)));
    Packet(Urb, 2)->Offset = 5;
    Iso->TransferBufferMDL = (PMDL)Data;
    CHECK(!UsbIsoValidateUrb(Urb, 0x82, 8, sizeof(Data)));
    Iso->TransferBuffer = NULL;
    CHECK(UsbIsoValidateUrb(Urb, 0x82, 8, sizeof(Data)));
    Iso->TransferBufferMDL = NULL;
    CHECK(!UsbIsoValidateUrb(Urb, 0x82, 8, sizeof(Data)));

    Urb = NewUrb(1, 0, USBD_TRANSFER_DIRECTION_OUT);
    Iso = &Urb->UrbIsochronousTransfer;
    Iso->TransferBuffer = NULL;
    CHECK(UsbIsoValidateUrb(Urb, 0x01, 8, 0));
    CHECK(UsbIsoPacketSpan(Urb, 0, &Offset, &Length) && !Offset && !Length);
    Iso->UrbLink = Urb;
    CHECK(!UsbIsoValidateUrb(Urb, 0x01, 8, 0));
    Iso->UrbLink = NULL;

    const USHORT Minimum = (USHORT)(offsetof(struct _URB_ISOCH_TRANSFER, IsoPacket) +
                                     sizeof(USBD_ISO_PACKET_DESCRIPTOR));
    Urb->UrbHeader.Length = Minimum - 1U;
    CHECK(!UsbIsoValidateUrb(Urb, 0x01, 8, 0));
    CHECK(!UsbIsoPacketSpan(Urb, 0, &Offset, &Length));
    Urb->UrbHeader.Length = Minimum;
    CHECK(UsbIsoValidateUrb(Urb, 0x01, 8, 0));
    Iso->NumberOfPackets = 2;
    CHECK(!UsbIsoValidateUrb(Urb, 0x01, 8, 0));
    Urb->UrbHeader.Length = (USHORT)GET_ISO_URB_SIZE(2);
    CHECK(UsbIsoValidateUrb(Urb, 0x01, 8, 0));
    Urb->UrbHeader.Length = (USHORT)GET_ISO_URB_SIZE(1);
    Iso->NumberOfPackets = 0;
    CHECK(!UsbIsoValidateUrb(Urb, 0x01, 8, 0));
    Iso->NumberOfPackets = USB_ISO_HS_MAX_PACKETS + 1;
    CHECK(!UsbIsoValidateUrb(Urb, 0x01, 8, 0));
    Iso->NumberOfPackets = 1;
    Urb->UrbHeader.Function = URB_FUNCTION_BULK_OR_INTERRUPT_TRANSFER;
    CHECK(!UsbIsoValidateUrb(Urb, 0x01, 8, 0));

    CHECK(UsbIsoValidatePacketCount(255, UsbFullSpeed, 8));
    CHECK(!UsbIsoValidatePacketCount(256, UsbFullSpeed, 1));
    CHECK(!UsbIsoValidatePacketCount(1, UsbLowSpeed, 1));
    CHECK(!UsbIsoValidatePacketCount(0, UsbHighSpeed, 4));
    CHECK(UsbIsoValidatePacketCount(8, UsbHighSpeed, 1));
    CHECK(!UsbIsoValidatePacketCount(7, UsbHighSpeed, 1));
    CHECK(UsbIsoValidatePacketCount(4, UsbHighSpeed, 2));
    CHECK(!UsbIsoValidatePacketCount(6, UsbHighSpeed, 2));
    CHECK(UsbIsoValidatePacketCount(10, UsbHighSpeed, 3));
    CHECK(!UsbIsoValidatePacketCount(11, UsbHighSpeed, 3));
    CHECK(UsbIsoValidatePacketCount(3, UsbHighSpeed, 4));
    CHECK(!UsbIsoValidatePacketCount(8, UsbHighSpeed, 5));
    CHECK(UsbIsoValidatePacketCount(1024, UsbHighSpeed, 1));
    CHECK(!UsbIsoValidatePacketCount(1025, UsbHighSpeed, 4));
    Urb = NewUrb(1024, 0, 0);
    CHECK(UsbIsoValidateUrb(Urb, 0x01, 3072, 0));
    CHECK(UsbIsoPacketSpan(Urb, 1023, &Offset, &Length) && !Offset && !Length);

    return 0;
}

static int TestScheduling(void)
{
    USB_ISO_FRAME_CLOCK Clock = {0};
    CHECK(UsbIsoSampleFrame(&Clock, 2046, 100000) == 2046);
    CHECK(UsbIsoSampleFrame(&Clock, 2047, 101000) == 2047);
    CHECK(UsbIsoSampleFrame(&Clock, 0, 102000) == 2048);
    CHECK(UsbIsoSampleFrame(&Clock, 1, 103000) == 2049);
    CHECK(UsbIsoSampleFrame(&Clock, 2047, 103010) == 2049);
    CHECK(UsbIsoSampleFrame(&Clock, 2, 102999) == 2049);
    CHECK(UsbIsoSampleFrame(&Clock, 4, 4202000) == 6148);

    Clock.ExtendedFrame = 0xfffffffeULL;
    CHECK(UsbIsoSampleFrame(&Clock, 2047, 4203000) == MAXULONG);
    CHECK(UsbIsoSampleFrame(&Clock, 0, 4204000) == 0);
    CHECK(Clock.ExtendedFrame == 0x100000000ULL);

    ULONG Start = 99, Next = MAXULONG;
    PURB Urb = NewUrb(1, 1, USBD_START_ISO_TRANSFER_ASAP);
    CHECK(UsbIsoPlanStartFrame(Urb, MAXULONG, 2, NULL, &Start) == USBD_STATUS_SUCCESS && Start == 2);
    CHECK(UsbIsoPlanStartFrame(Urb, 0, 2, &Next, &Start) == USBD_STATUS_SUCCESS && Start == MAXULONG);
    CHECK(UsbIsoFrameBefore(Start, 0));
    CHECK(!UsbIsoFrameBefore(0, Start) && !UsbIsoFrameBefore(0, 0));
    const USB_ISO_SLOT Slot = UsbIsoPacketSlot(Start, 12, 8);
    CHECK(Slot.Frame == 0 && Slot.Microframe == 4);

    Urb->UrbIsochronousTransfer.TransferFlags = 0;
    Urb->UrbIsochronousTransfer.StartFrame = 1;
    CHECK(UsbIsoPlanStartFrame(Urb, MAXULONG, 0, NULL, &Start) == USBD_STATUS_SUCCESS && Start == 1);
    Urb->UrbIsochronousTransfer.StartFrame = MAXULONG - 1022U;
    CHECK(UsbIsoPlanStartFrame(Urb, 0, 0, NULL, &Start) == USBD_STATUS_SUCCESS);
    Urb->UrbIsochronousTransfer.StartFrame = MAXULONG - 1023U;
    CHECK(UsbIsoPlanStartFrame(Urb, 0, 0, NULL, &Start) == USBD_STATUS_BAD_START_FRAME &&
          Start == MAXULONG - 1022U);
    CHECK(UsbIsoStartFrameInRange(MAXULONG, 1022));
    CHECK(!UsbIsoStartFrameInRange(MAXULONG, 1023));
    return 0;
}

static int TestCompletion(void)
{
    USB_ISO_REQUEST Request;
    PURB Urb = NewUrb(3, 12, USBD_TRANSFER_DIRECTION_IN | USBD_START_ISO_TRANSFER_ASAP);
    struct _URB_ISOCH_TRANSFER *Iso = &Urb->UrbIsochronousTransfer;
    Packet(Urb, 1)->Offset = 4;
    Packet(Urb, 2)->Offset = 8;
    UsbIsoInitRequest(&Request, 7);
    CHECK(!UsbIsoRecordPacket(Urb, &Request, 1, USBD_STATUS_SUCCESS, 4));
    CHECK(!UsbIsoFinishRequest(Urb, &Request, FALSE));
    CHECK(UsbIsoRecordPacket(Urb, &Request, 0, USBD_STATUS_ISO_NOT_ACCESSED_LATE, 0));
    CHECK(UsbIsoRecordPacket(Urb, &Request, 1, USBD_STATUS_SUCCESS, 2));
    CHECK(UsbIsoRecordPacket(Urb, &Request, 2, USBD_STATUS_SUCCESS, 5));
    CHECK(UsbIsoFinishRequest(Urb, &Request, FALSE) && Request.Finished);
    CHECK(!UsbIsoFinishRequest(Urb, &Request, TRUE));
    CHECK(Iso->StartFrame == 7 && Iso->ErrorCount == 2 && Iso->TransferBufferLength == 2);
    CHECK(Iso->Hdr.Status == USBD_STATUS_SUCCESS);
    CHECK(!Packet(Urb, 0)->Length && Packet(Urb, 0)->Status == USBD_STATUS_ISO_NOT_ACCESSED_LATE);
    CHECK(Packet(Urb, 1)->Offset == 4 && Packet(Urb, 1)->Length == 2 &&
          Packet(Urb, 1)->Status == USBD_STATUS_SUCCESS);
    CHECK(!Packet(Urb, 2)->Length && Packet(Urb, 2)->Status == USBD_STATUS_DATA_OVERRUN);

    Urb = NewUrb(2, 8, USBD_TRANSFER_DIRECTION_IN);
    Iso = &Urb->UrbIsochronousTransfer;
    Packet(Urb, 1)->Offset = 4;
    UsbIsoInitRequest(&Request, 8);
    CHECK(UsbIsoRecordPacket(Urb, &Request, 0, USBD_STATUS_SUCCESS, 3));
    CHECK(UsbIsoFinishRequest(Urb, &Request, TRUE));
    CHECK(Iso->Hdr.Status == USBD_STATUS_CANCELED && Iso->ErrorCount == 1 &&
          Iso->TransferBufferLength == 3 && Packet(Urb, 0)->Length == 3 &&
          Packet(Urb, 1)->Status == USBD_STATUS_CANCELED && !Packet(Urb, 1)->Length);

    Urb = NewUrb(1, 8, USBD_TRANSFER_DIRECTION_OUT);
    Iso = &Urb->UrbIsochronousTransfer;
    Packet(Urb, 0)->Length = MAXULONG;
    UsbIsoInitRequest(&Request, 9);
    CHECK(UsbIsoRecordPacket(Urb, &Request, 0, USBD_STATUS_SUCCESS, 8));
    CHECK(UsbIsoFinishRequest(Urb, &Request, FALSE) && Iso->TransferBufferLength == 8 &&
          Iso->Hdr.Status == USBD_STATUS_SUCCESS && !Packet(Urb, 0)->Length);

    Urb = NewUrb(1, 8, USBD_TRANSFER_DIRECTION_OUT);
    Iso = &Urb->UrbIsochronousTransfer;
    UsbIsoInitRequest(&Request, 9);
    CHECK(UsbIsoRecordPacket(Urb, &Request, 0, USBD_STATUS_SUCCESS, 7));
    CHECK(UsbIsoFinishRequest(Urb, &Request, FALSE) && !Iso->TransferBufferLength &&
          Iso->Hdr.Status == USBD_STATUS_ISOCH_REQUEST_FAILED &&
          Packet(Urb, 0)->Status == USBD_STATUS_DATA_UNDERRUN);

    Urb = NewUrb(1, 8, USBD_TRANSFER_DIRECTION_IN);
    Iso = &Urb->UrbIsochronousTransfer;
    UsbIsoInitRequest(&Request, 9);
    CHECK(!UsbIsoRecordPacket(Urb, &Request, 0, USBD_STATUS_PENDING, 0));
    CHECK(UsbIsoRecordPacket(Urb, &Request, 0, USBD_STATUS_ISO_NOT_ACCESSED_LATE, 0));
    CHECK(UsbIsoFinishRequest(Urb, &Request, FALSE) &&
          Iso->Hdr.Status == USBD_STATUS_ISO_NOT_ACCESSED_LATE);
    return 0;
}

int TestMain(void)
{
    int Line = TestDescriptorPayload();
    if (Line) return Line;
    Line = TestValidation();
    if (Line) return Line;
    Line = TestScheduling();
    if (Line) return Line;
    return TestCompletion();
}
