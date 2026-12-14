/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "RadioChannels.h"
#include <string.h>

static const unsigned Functions[MTK_CONN_RADIO_COUNT] = {
    MTK_CONN_RADIO_FM, MTK_CONN_RADIO_GPS, MTK_CONN_RADIO_GPS_L5
};
#define RADIO_FUNCTION_MASK ((1U << MTK_CONN_RADIO_FM) | (1U << MTK_CONN_RADIO_GPS) | \
                             (1U << MTK_CONN_RADIO_GPS_L5))

static MTK_RADIO_CHANNEL *Channel(MTK_CONN_RADIO_CHANNELS *Bus, unsigned Function)
{
    for (unsigned Index = 0; Index < MTK_CONN_RADIO_COUNT; ++Index)
        if (Function == Functions[Index]) return &Bus->Lanes[Index];
    return NULL;
}

static MTK_RADIO_CHANNEL *Owned(MTK_CONN_RADIO_CHANNELS *Bus, const void *File,
                                const MTK_CONN_RADIO_HANDLE *Handle)
{
    if (!File || !Handle || !Handle->Session) return NULL;
    MTK_RADIO_CHANNEL *Lane = Channel(Bus, Handle->Function);
    return Lane && Lane->File == File && Lane->Handle.Session == Handle->Session ? Lane : NULL;
}

static bool Current(const MTK_CONN_RADIO_CHANNELS *Bus, const MTK_RADIO_CHANNEL *Lane)
{
    return Bus->Online && Lane->Handle.Generation == Bus->Generation;
}

static void Forget(MTK_RADIO_CHANNEL *Lane)
{
    /* Buffers are accessible only through their lengths, which are cleared. */
    Lane->File = NULL;
    Lane->Handle = (MTK_CONN_RADIO_HANDLE){0};
    Lane->Phase = MtkRadioFree;
    Lane->Job = MtkRadioIdle;
    Lane->RxRead = Lane->RxCount = Lane->TxBytes = 0;
    Lane->Overrun = false;
}

MTK_RADIO_RESULT MtkRadioStart(MTK_CONN_RADIO_CHANNELS *Bus, uint32_t Supported)
{
    if (!Bus || (Supported & ~RADIO_FUNCTION_MASK)) return MtkRadioInvalid;
    if (Bus->Online) return MtkRadioBusy;
    if (Bus->Generation == UINT64_MAX) return MtkRadioExhausted;
    ++Bus->Generation;
    Bus->Supported = Supported;
    Bus->NextLane = 0;
    Bus->Online = true;
    Bus->NeedsReset = false;
    return MtkRadioOk;
}

void MtkRadioStop(MTK_CONN_RADIO_CHANNELS *Bus)
{
    if (!Bus || !Bus->Online) return;
    Bus->NeedsReset = Bus->ControlTicket != 0;
    Bus->ControlTicket = 0;
    for (unsigned Index = 0; Index < MTK_CONN_RADIO_COUNT; ++Index) {
        MTK_RADIO_CHANNEL *Lane = &Bus->Lanes[Index];
        if (Current(Bus, Lane) && (Lane->Phase == MtkRadioOpen ||
            (Lane->Phase == MtkRadioClosing && (Lane->Job != MtkRadioDone || Lane->Result != MtkRadioOk))))
            Bus->NeedsReset = true;
        Lane->RxRead = Lane->RxCount = Lane->TxBytes = 0;
        Lane->Overrun = false;
        if (Lane->Job != MtkRadioIdle) {
            Lane->Job = MtkRadioDone;
            Lane->Result = MtkRadioReset;
        }
    }
    Bus->Online = false;
}

static void Queue(MTK_CONN_RADIO_CHANNELS *Bus, MTK_RADIO_CHANNEL *Lane,
                  MTK_RADIO_OPERATION Operation, uint64_t *Ticket)
{
    Lane->Ticket = *Ticket = ++Bus->LastTicket;
    Lane->Job = MtkRadioQueued;
    Lane->Operation = Operation;
}

MTK_RADIO_RESULT MtkRadioBeginOpen(MTK_CONN_RADIO_CHANNELS *Bus, const void *File,
                                  unsigned Function, MTK_CONN_RADIO_HANDLE *Handle,
                                  uint64_t *Ticket)
{
    if (!Bus || !File || !Handle || !Ticket) return MtkRadioInvalid;
    *Ticket = 0;
    *Handle = (MTK_CONN_RADIO_HANDLE){0};
    MTK_RADIO_CHANNEL *Lane = Channel(Bus, Function);
    if (!Lane) return MtkRadioInvalid;
    if (!Bus->Online || !(Bus->Supported & (1U << Function))) return MtkRadioNotReady;
    if (Lane->File) return MtkRadioSharingViolation;
    if (Bus->LastSession == UINT32_MAX || Bus->LastTicket == UINT64_MAX) return MtkRadioExhausted;
    Lane->File = File;
    Lane->Handle = (MTK_CONN_RADIO_HANDLE){Function, ++Bus->LastSession, Bus->Generation};
    *Handle = Lane->Handle;
    Lane->Phase = MtkRadioOpening;
    Queue(Bus, Lane, MtkRadioFunctionOn, Ticket);
    return MtkRadioPending;
}

MTK_RADIO_RESULT MtkRadioBeginClose(MTK_CONN_RADIO_CHANNELS *Bus, const void *File,
                                   const MTK_CONN_RADIO_HANDLE *Handle, uint64_t *Ticket)
{
    if (!Bus || !Ticket) return MtkRadioInvalid;
    *Ticket = 0;
    MTK_RADIO_CHANNEL *Lane = Owned(Bus, File, Handle);
    if (!Lane) return MtkRadioInvalidHandle;
    if (!Current(Bus, Lane)) {
        Forget(Lane);
        return MtkRadioOk;
    }
    if (Lane->Phase != MtkRadioOpen || Lane->Job != MtkRadioIdle) return MtkRadioBusy;
    if (Bus->LastTicket == UINT64_MAX) return MtkRadioExhausted;
    Lane->Phase = MtkRadioClosing;
    Queue(Bus, Lane, MtkRadioFunctionOff, Ticket);
    return MtkRadioPending;
}

static MTK_RADIO_RESULT CheckOpen(const MTK_CONN_RADIO_CHANNELS *Bus,
                                 const MTK_RADIO_CHANNEL *Lane,
                                 const MTK_CONN_RADIO_HANDLE *Handle)
{
    if (!Lane) return MtkRadioInvalidHandle;
    if (!Current(Bus, Lane) || Handle->Generation != Lane->Handle.Generation) return MtkRadioReset;
    if (Lane->Phase != MtkRadioOpen) return MtkRadioNotReady;
    return MtkRadioOk;
}

MTK_RADIO_RESULT MtkRadioBeginWrite(MTK_CONN_RADIO_CHANNELS *Bus, const void *File,
                                   const MTK_CONN_RADIO_HANDLE *Handle,
                                   const void *Data, size_t Bytes, uint64_t *Ticket)
{
    if (!Bus || !Ticket || !Data || !Bytes || Bytes > MTK_STP_TX_MAX) return MtkRadioInvalid;
    *Ticket = 0;
    MTK_RADIO_CHANNEL *Lane = Owned(Bus, File, Handle);
    MTK_RADIO_RESULT Status = CheckOpen(Bus, Lane, Handle);
    if (Status != MtkRadioOk) return Status;
    if (Lane->Overrun) return MtkRadioOverrun;
    if (Lane->Job != MtkRadioIdle) return MtkRadioBusy;
    if (Bus->LastTicket == UINT64_MAX) return MtkRadioExhausted;
    memcpy(Lane->Tx, Data, Bytes);
    Lane->TxBytes = Bytes;
    Queue(Bus, Lane, MtkRadioData, Ticket);
    return MtkRadioPending;
}

MTK_RADIO_RESULT MtkRadioGetResult(MTK_CONN_RADIO_CHANNELS *Bus, const void *File,
                                  const MTK_CONN_RADIO_HANDLE *Handle, uint64_t Ticket)
{
    MTK_RADIO_CHANNEL *Lane = Bus ? Owned(Bus, File, Handle) : NULL;
    if (!Lane || !Ticket || Lane->Ticket != Ticket || Lane->Job == MtkRadioIdle)
        return MtkRadioInvalidHandle;
    if (Lane->Job != MtkRadioDone) return MtkRadioPending;

    MTK_RADIO_RESULT Result = Lane->Result;
    Lane->Job = MtkRadioIdle;
    Lane->TxBytes = 0;
    if (Lane->Operation == MtkRadioFunctionOn && Result != MtkRadioOk)
        Forget(Lane);
    else if (Lane->Operation == MtkRadioFunctionOff && (Result == MtkRadioOk || Result == MtkRadioReset))
        Forget(Lane);
    else if (Lane->Operation == MtkRadioFunctionOff)
        Lane->Phase = MtkRadioOpen;
    return Result;
}

MTK_RADIO_RESULT MtkRadioCancel(MTK_CONN_RADIO_CHANNELS *Bus, const void *File,
                               const MTK_CONN_RADIO_HANDLE *Handle, uint64_t Ticket)
{
    MTK_RADIO_CHANNEL *Lane = Bus ? Owned(Bus, File, Handle) : NULL;
    if (!Lane || !Ticket || Lane->Ticket != Ticket || Lane->Job == MtkRadioIdle)
        return MtkRadioInvalidHandle;
    if (Lane->Job == MtkRadioDone) return MtkRadioGetResult(Bus, File, Handle, Ticket);
    if (Lane->Job == MtkRadioPosted) {
        MtkRadioStop(Bus);
        return MtkRadioGetResult(Bus, File, Handle, Ticket);
    }
    Lane->Job = MtkRadioIdle;
    Lane->TxBytes = 0;
    if (Lane->Operation == MtkRadioFunctionOn) Forget(Lane);
    else if (Lane->Operation == MtkRadioFunctionOff) Lane->Phase = MtkRadioOpen;
    return MtkRadioBusy;
}

bool MtkRadioNextTx(MTK_CONN_RADIO_CHANNELS *Bus, MTK_RADIO_TX_VIEW *View)
{
    if (!Bus || !Bus->Online || !View) return false;
    for (unsigned Offset = 0; Offset < MTK_CONN_RADIO_COUNT; ++Offset) {
        const unsigned Index = (Bus->NextLane + Offset) % MTK_CONN_RADIO_COUNT;
        const MTK_RADIO_CHANNEL *Lane = &Bus->Lanes[Index];
        if (Lane->Job != MtkRadioQueued || (Bus->ControlTicket && Lane->Operation != MtkRadioData))
            continue;
        *View = (MTK_RADIO_TX_VIEW){Lane->Ticket, Functions[Index], Lane->Operation,
                                    Lane->Operation == MtkRadioData ? Lane->Tx : NULL, Lane->TxBytes};
        return true;
    }
    return false;
}

bool MtkRadioTxPosted(MTK_CONN_RADIO_CHANNELS *Bus, uint64_t Ticket)
{
    if (!Bus || !Bus->Online || !Ticket) return false;
    for (unsigned Index = 0; Index < MTK_CONN_RADIO_COUNT; ++Index) {
        MTK_RADIO_CHANNEL *Lane = &Bus->Lanes[Index];
        if (Lane->Job != MtkRadioQueued || Lane->Ticket != Ticket) continue;
        if (Lane->Operation == MtkRadioData) {
            Lane->Job = MtkRadioDone;
            Lane->Result = MtkRadioOk;
        } else {
            if (Bus->ControlTicket) return false;
            Lane->Job = MtkRadioPosted;
            Bus->ControlTicket = Ticket;
        }
        Bus->NextLane = (Index + 1) % MTK_CONN_RADIO_COUNT;
        return true;
    }
    return false;
}

bool MtkRadioControlReply(MTK_CONN_RADIO_CHANNELS *Bus, uint64_t Ticket, bool Accepted)
{
    if (!Bus || !Bus->Online || !Ticket || Bus->ControlTicket != Ticket) return false;
    for (unsigned Index = 0; Index < MTK_CONN_RADIO_COUNT; ++Index) {
        MTK_RADIO_CHANNEL *Lane = &Bus->Lanes[Index];
        if (Lane->Job != MtkRadioPosted || Lane->Ticket != Ticket) continue;
        Bus->ControlTicket = 0;
        Lane->Job = MtkRadioDone;
        Lane->Result = Accepted ? MtkRadioOk : MtkRadioRejected;
        /* Stop deferring incoming data on the first valid function-on ACK.
         * The open is published after the caller takes the result. */
        if (Lane->Operation == MtkRadioFunctionOn && Accepted) Lane->Phase = MtkRadioOpen;
        return true;
    }
    return false;
}

void MtkRadioReceive(MTK_CONN_RADIO_CHANNELS *Bus, unsigned Function,
                     const uint8_t *Data, size_t Bytes)
{
    MTK_RADIO_CHANNEL *Lane = Bus && Bus->Online ? Channel(Bus, Function) : NULL;
    if (!Lane || !Current(Bus, Lane) || !Data || !Bytes || Lane->Phase != MtkRadioOpen || Lane->Overrun) return;
    if (Bytes > MTK_CONN_RADIO_RX_BYTES - Lane->RxCount) {
        /* Do not stall the shared STP window when one reader falls behind. */
        Lane->Overrun = true;
        Lane->RxCount = 0;
        return;
    }
    const size_t Write = (Lane->RxRead + Lane->RxCount) % MTK_CONN_RADIO_RX_BYTES;
    const size_t Tail = MTK_CONN_RADIO_RX_BYTES - Write;
    const size_t First = Bytes < Tail ? Bytes : Tail;
    memcpy(Lane->Rx + Write, Data, First);
    memcpy(Lane->Rx, Data + First, Bytes - First);
    Lane->RxCount += Bytes;
}

MTK_RADIO_RESULT MtkRadioSessionStatus(MTK_CONN_RADIO_CHANNELS *Bus, const void *File,
                                      const MTK_CONN_RADIO_HANDLE *Handle)
{
    return Bus ? CheckOpen(Bus, Owned(Bus, File, Handle), Handle) : MtkRadioInvalid;
}

MTK_RADIO_RESULT MtkRadioReadReady(MTK_CONN_RADIO_CHANNELS *Bus, const void *File,
                                  const MTK_CONN_RADIO_HANDLE *Handle)
{
    if (!Bus) return MtkRadioInvalid;
    const MTK_RADIO_CHANNEL *Lane = Owned(Bus, File, Handle);
    MTK_RADIO_RESULT Status = CheckOpen(Bus, Lane, Handle);
    if (Status != MtkRadioOk) return Status;
    if (Lane->Overrun) return MtkRadioOverrun;
    return Lane->RxCount ? MtkRadioOk : MtkRadioPending;
}

MTK_RADIO_RESULT MtkRadioRead(MTK_CONN_RADIO_CHANNELS *Bus, const void *File,
                             const MTK_CONN_RADIO_HANDLE *Handle,
                             void *Output, size_t Capacity, size_t *Bytes)
{
    if (!Bus || !Bytes || !Output || !Capacity) return MtkRadioInvalid;
    *Bytes = 0;
    MTK_RADIO_RESULT Status = MtkRadioReadReady(Bus, File, Handle);
    if (Status != MtkRadioOk) return Status;
    MTK_RADIO_CHANNEL *Lane = Channel(Bus, Handle->Function);
    const size_t Count = Capacity < Lane->RxCount ? Capacity : Lane->RxCount;
    const size_t Tail = MTK_CONN_RADIO_RX_BYTES - Lane->RxRead;
    const size_t First = Count < Tail ? Count : Tail;
    memcpy(Output, Lane->Rx + Lane->RxRead, First);
    memcpy((uint8_t *)Output + First, Lane->Rx, Count - First);
    Lane->RxRead = (Lane->RxRead + Count) % MTK_CONN_RADIO_RX_BYTES;
    Lane->RxCount -= Count;
    *Bytes = Count;
    return MtkRadioOk;
}
