/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "../RadioChannels.h"
#include <Library/MtkStpFull.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

static MTK_CONN_RADIO_CHANNELS Bus;
static int FmFile, GpsFile, SecondFile;
static const uint32_t Supported = (1U << MTK_CONN_RADIO_FM) | (1U << MTK_CONN_RADIO_GPS);

static MTK_RADIO_TX_VIEW Next(unsigned Function, MTK_RADIO_OPERATION Operation, uint64_t Ticket)
{
    MTK_RADIO_TX_VIEW View;
    assert(MtkRadioNextTx(&Bus, &View) && View.Function == Function &&
           View.Operation == Operation && View.Ticket == Ticket);
    return View;
}

static MTK_CONN_RADIO_HANDLE Open(int *File, unsigned Function)
{
    MTK_CONN_RADIO_HANDLE Opened;
    uint64_t Ticket;
    assert(MtkRadioBeginOpen(&Bus, File, Function, &Opened, &Ticket) == MtkRadioPending);
    Next(Function, MtkRadioFunctionOn, Ticket);
    assert(MtkRadioTxPosted(&Bus, Ticket));
    assert(MtkRadioGetResult(&Bus, File, &Opened, Ticket) == MtkRadioPending);
    assert(MtkRadioControlReply(&Bus, Ticket, true));
    assert(MtkRadioGetResult(&Bus, File, &Opened, Ticket) == MtkRadioOk);
    return Opened;
}

static void Close(int *File, const MTK_CONN_RADIO_HANDLE *Handle)
{
    uint64_t Ticket;
    assert(MtkRadioBeginClose(&Bus, File, Handle, &Ticket) == MtkRadioPending);
    Next(Handle->Function, MtkRadioFunctionOff, Ticket);
    assert(MtkRadioTxPosted(&Bus, Ticket) && MtkRadioControlReply(&Bus, Ticket, true));
    assert(MtkRadioGetResult(&Bus, File, Handle, Ticket) == MtkRadioOk);
}

static void TestSessions(void)
{
    MTK_CONN_RADIO_HANDLE Tmp;
    uint64_t Ticket;
    size_t Bytes;
    uint8_t Value;
    assert(MtkRadioBeginOpen(&Bus, &FmFile, 1, &Tmp, &Ticket) == MtkRadioNotReady);
    assert(MtkRadioStart(&Bus, Supported) == MtkRadioOk);
    assert(MtkRadioBeginOpen(&Bus, &GpsFile, 6, &Tmp, &Ticket) == MtkRadioNotReady);
    MTK_CONN_RADIO_HANDLE Fm = Open(&FmFile, 1);
    assert(MtkRadioBeginOpen(&Bus, &SecondFile, 1, &Tmp, &Ticket) == MtkRadioSharingViolation);
    assert(MtkRadioBeginClose(&Bus, &GpsFile, &Fm, &Ticket) == MtkRadioInvalidHandle);
    assert(MtkRadioRead(&Bus, &SecondFile, &Fm, &Value, 1, &Bytes) == MtkRadioInvalidHandle);
    Close(&FmFile, &Fm);
    MTK_CONN_RADIO_HANDLE Reopened = Open(&FmFile, 1);
    assert(Reopened.Generation == Fm.Generation && Reopened.Session != Fm.Session);
    assert(MtkRadioBeginClose(&Bus, &FmFile, &Fm, &Ticket) == MtkRadioInvalidHandle);
    MtkRadioReceive(&Bus, 1, (const uint8_t[]){48}, 1);
    assert(MtkRadioRead(&Bus, &FmFile, &Reopened, &Value, 1, &Bytes) == MtkRadioOk && Bytes == 1 && Value == 48);

    MtkRadioStop(&Bus);
    assert(MtkRadioStart(&Bus, Supported) == MtkRadioOk);
    assert(MtkRadioRead(&Bus, &FmFile, &Reopened, &Value, 1, &Bytes) == MtkRadioReset);
    assert(MtkRadioBeginClose(&Bus, &FmFile, &Reopened, &Ticket) == MtkRadioOk && !Ticket);
    Fm = Open(&FmFile, 1);
    assert(Fm.Generation > Reopened.Generation);
    Close(&FmFile, &Fm);
}

static void TestQueue(void)
{
    MTK_CONN_RADIO_HANDLE Fm = Open(&FmFile, 1);
    MTK_CONN_RADIO_HANDLE Gps;
    uint64_t OpenTicket, FmTicket, GpsTicket, Retry;
    const uint8_t Data[] = {1, 2, 3};
    MTK_RADIO_TX_VIEW View;

    assert(MtkRadioBeginOpen(&Bus, &GpsFile, 2, &Gps, &OpenTicket) == MtkRadioPending);
    Next(2, MtkRadioFunctionOn, OpenTicket);
    assert(MtkRadioTxPosted(&Bus, OpenTicket));
    assert(MtkRadioBeginWrite(&Bus, &FmFile, &Fm, Data, sizeof(Data), &FmTicket) == MtkRadioPending);
    View = Next(1, MtkRadioData, FmTicket);
    assert(View.Bytes == sizeof(Data) && memcmp(View.Data, Data, View.Bytes) == 0);
    /* A second WMT write cannot start until the GPS reply is attached. */
    assert(!MtkRadioControlReply(&Bus, FmTicket, true));
    assert(MtkRadioTxPosted(&Bus, FmTicket) && !MtkRadioNextTx(&Bus, &View));
    assert(MtkRadioGetResult(&Bus, &FmFile, &Fm, FmTicket) == MtkRadioOk);
    assert(MtkRadioControlReply(&Bus, OpenTicket, true));
    assert(MtkRadioGetResult(&Bus, &GpsFile, &Gps, OpenTicket) == MtkRadioOk);

    assert(MtkRadioBeginWrite(&Bus, &FmFile, &Fm, Data, 1, &FmTicket) == MtkRadioPending);
    assert(MtkRadioBeginWrite(&Bus, &FmFile, &Fm, Data, 1, &Retry) == MtkRadioBusy);
    assert(MtkRadioBeginWrite(&Bus, &GpsFile, &Gps, Data + 1, 1, &GpsTicket) == MtkRadioPending);
    Next(2, MtkRadioData, GpsTicket);
    assert(MtkRadioTxPosted(&Bus, GpsTicket));
    Next(1, MtkRadioData, FmTicket);
    assert(MtkRadioCancel(&Bus, &FmFile, &Fm, FmTicket) == MtkRadioBusy);
    assert(!MtkRadioTxPosted(&Bus, FmTicket));
    assert(MtkRadioGetResult(&Bus, &GpsFile, &Gps, GpsTicket) == MtkRadioOk);

    assert(MtkRadioBeginClose(&Bus, &FmFile, &Fm, &FmTicket) == MtkRadioPending);
    Next(1, MtkRadioFunctionOff, FmTicket);
    assert(MtkRadioTxPosted(&Bus, FmTicket));
    assert(MtkRadioBeginClose(&Bus, &GpsFile, &Gps, &GpsTicket) == MtkRadioPending);
    assert(!MtkRadioNextTx(&Bus, &View));
    assert(MtkRadioCancel(&Bus, &FmFile, &Fm, FmTicket) == MtkRadioReset);
    assert(!Bus.Online && !MtkRadioControlReply(&Bus, FmTicket, true));
    assert(MtkRadioGetResult(&Bus, &GpsFile, &Gps, GpsTicket) == MtkRadioReset);
    assert(MtkRadioStart(&Bus, Supported) == MtkRadioOk);
}

static void TestReceive(void)
{
    MTK_CONN_RADIO_HANDLE Fm = Open(&FmFile, 1), Gps = Open(&GpsFile, 2);
    uint8_t Data[MTK_CONN_RADIO_RX_BYTES], Out[MTK_CONN_RADIO_RX_BYTES];
    for (size_t Index = 0; Index < sizeof(Data); ++Index)
        Data[Index] = (uint8_t)(Index % 251U);

    MtkRadioReceive(&Bus, 1, Data, sizeof(Data) - 2);
    size_t Bytes;
    assert(MtkRadioRead(&Bus, &FmFile, &Fm, Out, sizeof(Out) - 3, &Bytes) == MtkRadioOk &&
           Bytes == sizeof(Out) - 3 && !memcmp(Out, Data, Bytes));
    MtkRadioReceive(&Bus, 1, Data, 4);
    assert(MtkRadioRead(&Bus, &FmFile, &Fm, Out, sizeof(Out), &Bytes) == MtkRadioOk &&
           Bytes == 5 && Out[0] == Data[sizeof(Data) - 3] && !memcmp(Out + 1, Data, 4));

    MtkRadioReceive(&Bus, 1, Data, sizeof(Data));
    MtkRadioReceive(&Bus, 1, Data, 1);
    MtkRadioReceive(&Bus, 2, Data + 1, 2);
    assert(MtkRadioRead(&Bus, &FmFile, &Fm, Out, sizeof(Out), &Bytes) == MtkRadioOverrun && !Bytes);
    assert(MtkRadioRead(&Bus, &GpsFile, &Gps, Out, sizeof(Out), &Bytes) == MtkRadioOk &&
           Bytes == 2 && !memcmp(Out, Data + 1, 2));
    Close(&FmFile, &Fm);
    Close(&GpsFile, &Gps);
}

typedef struct { unsigned Bytes; uint8_t Data[64]; } WIRE;
static MTK_STP_STATUS WriteWire(void *Context, const unsigned char *Data, unsigned Count, unsigned *Written)
{
    WIRE *Wire = Context;
    assert(Count <= sizeof(Wire->Data));
    memcpy(Wire->Data, Data, Count);
    Wire->Bytes = *Written = Count;
    return MtkStpOk;
}

static void TestL5Wire(void)
{
    MTK_STP_FULL_LINK Host, Peer;
    WIRE HostWire = {0}, PeerWire = {0};
    assert(MtkStpFullInit(&Host, &HostWire, WriteWire) == MtkStpOk &&
           MtkStpFullInit(&Peer, &PeerWire, WriteWire) == MtkStpOk);
    const uint8_t Payload[] = {1, 3, 5};
    assert(MtkStpFullTransmit(&Peer, 6, Payload, sizeof(Payload), 1) == MtkStpInvalid);
    assert(MtkStpFullEnableGpsL5(&Peer) == MtkStpOk);
    assert(MtkStpFullTransmit(&Peer, 6, Payload, sizeof(Payload), 1) == MtkStpOk);
    MTK_STP_FRAME Frame;
    unsigned Used;
    assert(MtkStpFullReceive(&Host, PeerWire.Data, PeerWire.Bytes, &Used, &Frame) == MtkStpFaulted);
    assert(MtkStpFullInit(&Host, &HostWire, WriteWire) == MtkStpOk);
    assert(MtkStpFullEnableGpsL5(&Host) == MtkStpOk);
    assert(MtkStpFullReceive(&Host, PeerWire.Data, PeerWire.Bytes, &Used, &Frame) == MtkStpFrameReady);
    assert(Frame.Channel == 6 && Frame.Length == sizeof(Payload) && !memcmp(Frame.Data, Payload, Frame.Length));
    assert(MtkStpFullAccept(&Host) == MtkStpOk && MtkStpFullService(&Host, 1) == MtkStpOk);
    assert(MtkStpFullReceive(&Peer, HostWire.Data, HostWire.Bytes, &Used, &Frame) == MtkStpNeedMore &&
           Peer.TxLength == 0 && Peer.TxNext == 1);
    assert(MtkStpFullInit(&Peer, &PeerWire, WriteWire) == MtkStpOk);
    assert(MtkStpFullTransmit(&Peer, 6, Payload, sizeof(Payload), 2) == MtkStpInvalid);
}

int main(void)
{
    TestSessions();
    TestQueue();
    TestReceive();
    TestL5Wire();
    puts("CONN radio channels: file and session ownership, scheduling, RX bounds, reset, and L5 framing passed");
    return 0;
}
