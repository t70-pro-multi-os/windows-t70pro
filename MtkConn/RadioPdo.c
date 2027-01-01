// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <ntddk.h>
#include "RadioPdo.h"
#include "../Tools/T70Delay.h"

C_ASSERT(sizeof(MTK_CONN_RADIO_HANDLE) == sizeof(MTK_RADIO_HANDLE));
C_ASSERT(MTK_STP_TX_MAX == MTK_RADIO_V1_MAX_WRITE);
C_ASSERT(MTK_CONN_RADIO_RX_BYTES == MTK_RADIO_MAX_READ);
C_ASSERT(MTK_CONN_RADIO_GPS_L5 == MTK_RADIO_FUNCTION_GPS_L5);

typedef struct {
    WDFQUEUE Queue;
    WDFFILEOBJECT File;
    MTK_CONN_RADIO_HANDLE Handle;
} RADIO_READ_QUEUE;

typedef struct {
    MTK_CONN_RADIO_PDOS *Pdos;
    ULONG Functions;
    RADIO_READ_QUEUE Reads[MTK_CONN_RADIO_COUNT];
    WDFQUEUE Waits;
    ULONGLONG WaitSequence;
} RADIO_CHILD;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(RADIO_CHILD, RadioChild)

typedef struct {
    ULONGLONG Sequence;
    BOOLEAN Closing;
} RADIO_FILE;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(RADIO_FILE, RadioFile)

typedef struct { MTK_CONN_RADIO_PDOS *Pdos; } RADIO_WORK;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(RADIO_WORK, RadioWork)

EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL RadioIoctl;
EVT_WDF_DEVICE_FILE_CREATE RadioFileCreate;
EVT_WDF_FILE_CLEANUP RadioFileCleanup;
EVT_WDF_WORKITEM RadioServiceIo;
EVT_WDF_OBJECT_CONTEXT_CLEANUP RadioPdoCleanup;

static const ULONG Functions[MTK_CONN_RADIO_COUNT] = {
    MTK_RADIO_FUNCTION_FM, MTK_RADIO_FUNCTION_GPS, MTK_RADIO_FUNCTION_GPS_L5
};

static NTSTATUS RadioStatus(MTK_RADIO_RESULT Result)
{
    switch (Result) {
    case MtkRadioOk: return STATUS_SUCCESS;
    case MtkRadioPending: return STATUS_PENDING;
    case MtkRadioBusy: return STATUS_DEVICE_BUSY;
    case MtkRadioSharingViolation: return STATUS_SHARING_VIOLATION;
    case MtkRadioInvalid: return STATUS_INVALID_PARAMETER;
    case MtkRadioInvalidHandle: return STATUS_INVALID_HANDLE;
    case MtkRadioNotReady: return STATUS_DEVICE_NOT_READY;
    case MtkRadioReset: return STATUS_CONNECTION_RESET;
    case MtkRadioOverrun: return STATUS_DATA_OVERRUN;
    case MtkRadioRejected: return STATUS_DEVICE_DATA_ERROR;
    case MtkRadioExhausted: return STATUS_INSUFFICIENT_RESOURCES;
    }
    return STATUS_IO_DEVICE_ERROR;
}

VOID MtkConnSignalRadioPdos(MTK_CONN_RADIO_PDOS *Pdos, ULONG Event)
{
    if (Event && Pdos->Sequence != (ULONGLONG)-1) {
        ULONGLONG Sequence = ++Pdos->Sequence;
        Pdos->Events[(Sequence - 1) % MTK_CONN_RADIO_EVENTS] = (MTK_RADIO_EVENT){
            sizeof(MTK_RADIO_EVENT), Event, Pdos->Channels->Generation, Sequence};
    }
    if (Pdos->Worker) WdfWorkItemEnqueue(Pdos->Worker);
}

static VOID Kick(const MTK_CONN_RADIO_PDOS *Pdos)
{
    if (*Pdos->Wake) (*Pdos->Wake)(*Pdos->WakeContext);
}

static BOOLEAN GetEvent(MTK_CONN_RADIO_PDOS *Pdos, RADIO_FILE *File, MTK_RADIO_EVENT *Event)
{
    if (File->Sequence == Pdos->Sequence) return FALSE;
    ULONGLONG Next = File->Sequence + 1;
    if (Pdos->Sequence - File->Sequence > MTK_CONN_RADIO_EVENTS)
        Next = Pdos->Sequence - MTK_CONN_RADIO_EVENTS + 1;
    *Event = Pdos->Events[(Next - 1) % MTK_CONN_RADIO_EVENTS];
    File->Sequence = Next;
    return TRUE;
}

static ULONGLONG RadioNow(VOID)
{
    ULONGLONG Counter;
    return KeQueryInterruptTimePrecise(&Counter);
}

static void CancelJob(MTK_CONN_RADIO_PDOS *Pdos, WDFFILEOBJECT File,
                      const MTK_CONN_RADIO_HANDLE *Handle, uint64_t Ticket, BOOLEAN Opening)
{
    MTK_CONN_RADIO_CHANNELS *Channels = Pdos->Channels;
    BOOLEAN WasOnline = Channels->Online;
    MTK_RADIO_RESULT Result = MtkRadioCancel(Channels, File, Handle, Ticket);
    /* Busy here means a queued job was withdrawn before it reached firmware. */
    if (Opening && Result == MtkRadioBusy &&
        MtkConnReleaseRadioFunction(Pdos->Hardware, Handle->Function) != STATUS_SUCCESS)
        MtkRadioStop(Channels);
    if (WasOnline && !Channels->Online) MtkConnSignalRadioPdos(Pdos, MTK_RADIO_EVENT_RESET_FAIL);
}

/* Only OPEN/CLOSE/WRITE wait here. No radio or provider lock is held while
 * waiting, so BTIF can complete the shared transmit operation. */
static NTSTATUS WaitJob(MTK_CONN_RADIO_PDOS *Pdos, WDFFILEOBJECT File, WDFREQUEST Request,
    const MTK_CONN_RADIO_HANDLE *Handle, uint64_t Ticket, ULONG Timeout, BOOLEAN Opening)
{
    ULONGLONG Start = RadioNow();
    /* The firmware usually answers within a few milliseconds: look after 1, 2,
     * 4 and 8 ms, then every 10 ms. */
    LONGLONG Pause = 10000;
    for (;;) {
        WdfWaitLockAcquire(Pdos->Lock, NULL);
        MTK_RADIO_RESULT Result = MtkRadioGetResult(Pdos->Channels, File, Handle, Ticket);
        BOOLEAN Done = Result != MtkRadioPending;
        BOOLEAN Cancel = Request && WdfRequestIsCanceled(Request);
        BOOLEAN Expired = RadioNow() - Start >= (ULONGLONG)Timeout * 10000U;
        if (!Done && (Cancel || Expired)) CancelJob(Pdos, File, Handle, Ticket, Opening);
        WdfWaitLockRelease(Pdos->Lock);
        if (Done) return RadioStatus(Result);
        if (Cancel) return STATUS_CANCELLED;
        if (Expired) return Timeout == MTK_RADIO_WRITE_TIMEOUT_MS ? STATUS_DEVICE_BUSY : STATUS_IO_TIMEOUT;
        LARGE_INTEGER Delay = { .QuadPart = -Pause };
        (void)T70DelayThread(KernelMode, FALSE, &Delay);
        Pause = Pause < 50000 ? Pause * 2 : Pause < 80000 ? 80000 : 100000;
    }
}

static NTSTATUS ReadNow(RADIO_CHILD *Child, const RADIO_READ_QUEUE *Read, WDFREQUEST Request,
                         size_t *Bytes)
{
    PVOID Out;
    size_t Capacity;
    NTSTATUS Status = WdfRequestRetrieveOutputBuffer(Request, 1, &Out, &Capacity);
    if (Status != STATUS_SUCCESS) return Status;
    return RadioStatus(MtkRadioRead(Child->Pdos->Channels, Read->File, &Read->Handle, Out, Capacity, Bytes));
}

static BOOLEAN HasRequest(WDFQUEUE Queue)
{
    ULONG Queued = 0;
    (void)WdfIoQueueGetState(Queue, &Queued, NULL);
    return Queued != 0;
}

VOID RadioFileCreate(WDFDEVICE Device, WDFREQUEST Request, WDFFILEOBJECT File)
{
    MTK_CONN_RADIO_PDOS *Pdos = RadioChild(Device)->Pdos;
    WdfWaitLockAcquire(Pdos->Lock, NULL);
    RadioFile(File)->Sequence = Pdos->Sequence;
    WdfWaitLockRelease(Pdos->Lock);
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

VOID RadioFileCleanup(WDFFILEOBJECT File)
{
    MTK_CONN_RADIO_PDOS *Pdos = RadioChild(WdfFileObjectGetDevice(File))->Pdos;
    MTK_CONN_RADIO_CHANNELS *Channels = Pdos->Channels;
    WdfWaitLockAcquire(Pdos->Lock, NULL);
    RadioFile(File)->Closing = TRUE;
    for (ULONG I = 0; I < MTK_CONN_RADIO_COUNT; ++I) {
        MTK_RADIO_CHANNEL *Lane = &Channels->Lanes[I];
        if (Lane->File != File) continue;
        const MTK_CONN_RADIO_HANDLE Handle = Lane->Handle;
        if (Lane->Job != MtkRadioIdle)
            CancelJob(Pdos, File, &Handle, Lane->Ticket, Lane->Operation == MtkRadioFunctionOn);
        uint64_t Ticket;
        MTK_RADIO_RESULT Result = MtkRadioBeginClose(Channels, File, &Handle, &Ticket);
        if (Result == MtkRadioInvalidHandle || Result == MtkRadioOk) continue;
        if (Result == MtkRadioPending) {
            Kick(Pdos);
            WdfWaitLockRelease(Pdos->Lock);
            NTSTATUS Status = WaitJob(Pdos, File, NULL, &Handle, Ticket, MTK_RADIO_CLOSE_TIMEOUT_MS, FALSE);
            WdfWaitLockAcquire(Pdos->Lock, NULL);
            if (Status == STATUS_SUCCESS) continue;
        }
        MtkRadioStop(Channels);
        (void)MtkRadioBeginClose(Channels, File, &Handle, &Ticket);
        MtkConnSignalRadioPdos(Pdos, MTK_RADIO_EVENT_RESET_FAIL);
    }
    MtkConnSignalRadioPdos(Pdos, 0);
    WdfWaitLockRelease(Pdos->Lock);
}

static NTSTATUS RadioQuery(RADIO_CHILD *Child, MTK_RADIO_INFO *Out)
{
    MTK_CONN_RADIO_PDOS *Pdos = Child->Pdos;
    MTK_CONN_RADIO_CHANNELS *Channels = Pdos->Channels;
    *Out = (MTK_RADIO_INFO){
        .Size = sizeof(*Out), .Version = MTK_RADIO_IO_VERSION,
        .State = Channels->Online ? MTK_RADIO_STATE_READY :
                 Channels->NeedsReset ? MTK_RADIO_STATE_FAILED : MTK_RADIO_STATE_RESETTING,
        .Functions = Channels->Online ? (Child->Functions & Channels->Supported) : 0,
        .ChipId = 0x6789U, .AdieId = Pdos->Hardware->Adie,
        .GpsLnaPin = MAXULONG, .MaxWrite = MTK_RADIO_V1_MAX_WRITE, .MaxRead = MTK_RADIO_MAX_READ,
        .Generation = Channels->Generation};
    if (Out->Functions & (1UL << MTK_RADIO_FUNCTION_GPS)) {
        Out->GpsLnaPin = MTK_GPS_LNA_L1_PIN;
        Out->Flags = MTK_RADIO_INFO_CO_CLOCK;
        Out->CoClockFlag = 1; // stock WMT_SOC.cfg
    }
    return STATUS_SUCCESS;
}

VOID RadioIoctl(WDFQUEUE Queue, WDFREQUEST Request, size_t OutBytes, size_t InBytes, ULONG Code)
{
    RADIO_CHILD *Child = RadioChild(WdfIoQueueGetDevice(Queue));
    MTK_CONN_RADIO_PDOS *Pdos = Child->Pdos;
    WDFFILEOBJECT File = WdfRequestGetFileObject(Request);
    NTSTATUS Status = STATUS_INVALID_PARAMETER;
    size_t Returned = 0;

    if (!File) goto Complete;
    if (Code == IOCTL_MTK_RADIO_QUERY_INFO) {
        MTK_RADIO_INFO *Info;
        if (InBytes || OutBytes != sizeof(*Info)) goto Complete;
        Status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*Info), (PVOID *)&Info, NULL);
        if (Status != STATUS_SUCCESS) goto Complete;
        WdfWaitLockAcquire(Pdos->Lock, NULL);
        Status = RadioFile(File)->Closing ? STATUS_FILE_CLOSED : RadioQuery(Child, Info);
        WdfWaitLockRelease(Pdos->Lock);
        if (Status == STATUS_SUCCESS) Returned = sizeof(*Info);
        goto Complete;
    }

    if (Code == IOCTL_MTK_RADIO_EMI_INIT) {
        MTK_RADIO_EMI_INFO *Info;
        if (InBytes || OutBytes != sizeof(*Info) ||
            !(Child->Functions & (1UL << MTK_RADIO_FUNCTION_GPS))) goto Complete;
        Status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*Info), (PVOID *)&Info, NULL);
        if (Status != STATUS_SUCCESS) goto Complete;
        WdfWaitLockAcquire(Pdos->Lock, NULL);
        if (RadioFile(File)->Closing) {
            Status = STATUS_FILE_CLOSED;
        } else if (!Pdos->Channels->Online ||
                   !(Pdos->Channels->Supported & (1UL << MTK_RADIO_FUNCTION_GPS)) ||
                   !Pdos->Hardware->GpsEmiProtected || !Pdos->Hardware->Emi) {
            Status = STATUS_DEVICE_NOT_READY;
        } else {
            *Info = (MTK_RADIO_EMI_INFO){sizeof(*Info), 1,
                (ULONG)(Pdos->Hardware->EmiBase + MTK_CONN_GPS_EMI_OFFSET),
                (ULONG)MTK_CONN_GPS_EMI_BYTES};
            Returned = sizeof(*Info);
        }
        WdfWaitLockRelease(Pdos->Lock);
        goto Complete;
    }

    if (Code == IOCTL_MTK_RADIO_WAIT_EVENT) {
        ULONG *Size;
        MTK_RADIO_EVENT *Event;
        if (InBytes != sizeof(*Size) || OutBytes != sizeof(*Event)) goto Complete;
        if (WdfRequestRetrieveInputBuffer(Request, sizeof(*Size), (PVOID *)&Size, NULL) != STATUS_SUCCESS ||
            *Size != sizeof(*Event) ||
            WdfRequestRetrieveOutputBuffer(Request, sizeof(*Event), (PVOID *)&Event, NULL) != STATUS_SUCCESS)
            goto Complete;
        WdfWaitLockAcquire(Pdos->Lock, NULL);
        if (RadioFile(File)->Closing) {
            Status = STATUS_FILE_CLOSED;
        } else if (GetEvent(Pdos, RadioFile(File), Event)) {
            Status = STATUS_SUCCESS;
            Returned = sizeof(*Event);
        } else if (HasRequest(Child->Waits)) {
            Status = STATUS_DEVICE_BUSY;
        } else if ((Status = WdfRequestForwardToIoQueue(Request, Child->Waits)) == STATUS_SUCCESS) {
            Child->WaitSequence = RadioFile(File)->Sequence;
            WdfWaitLockRelease(Pdos->Lock);
            return;
        }
        WdfWaitLockRelease(Pdos->Lock);
        goto Complete;
    }

    MTK_CONN_RADIO_HANDLE Handle = {0};
    MTK_RADIO_OPEN_PARAM Open = {0};
    MTK_RADIO_WRITE_HEADER Write = {0};
    MTK_RADIO_LNA_PARAM Lna = {0};
    MTK_RADIO_SUSPEND_PARAM SuspendParam = {0};
    MTK_RADIO_EMI_READ_PARAM Emi = {0};
    PVOID In, Out = NULL;
    ULONG Timeout = 0;
    if (Code == IOCTL_MTK_RADIO_OPEN) {
        if (InBytes != sizeof(Open) || OutBytes != sizeof(MTK_RADIO_SESSION)) goto Complete;
        if (WdfRequestRetrieveInputBuffer(Request, sizeof(Open), &In, NULL) != STATUS_SUCCESS)
            goto Complete;
        RtlCopyMemory(&Open, In, sizeof(Open));
        if (Open.Size != sizeof(Open) || Open.Version != MTK_RADIO_IO_VERSION || Open.Reserved) goto Complete;
        Handle.Function = Open.Function;
        Timeout = MTK_RADIO_OPEN_TIMEOUT_MS;
    } else if (Code == IOCTL_MTK_RADIO_WRITE) {
        if (InBytes <= sizeof(Write) || OutBytes != sizeof(ULONG)) goto Complete;
        if (WdfRequestRetrieveInputBuffer(Request, InBytes, &In, NULL) != STATUS_SUCCESS) goto Complete;
        RtlCopyMemory(&Write, In, sizeof(Write));
        if (Write.Reserved || Write.Length != InBytes - sizeof(Write) || Write.Length > MTK_RADIO_V1_MAX_WRITE)
            goto Complete;
        RtlCopyMemory(&Handle, &Write.Handle, sizeof(Handle));
        Timeout = MTK_RADIO_WRITE_TIMEOUT_MS;
    } else if (Code == IOCTL_MTK_RADIO_CLOSE || Code == IOCTL_MTK_RADIO_READ) {
        if (InBytes != sizeof(Handle) || (Code == IOCTL_MTK_RADIO_READ ? !OutBytes : OutBytes != 0))
            goto Complete;
        if (WdfRequestRetrieveInputBuffer(Request, sizeof(Handle), &In, NULL) != STATUS_SUCCESS) goto Complete;
        RtlCopyMemory(&Handle, In, sizeof(Handle));
        Timeout = MTK_RADIO_CLOSE_TIMEOUT_MS;
    } else if (Code == IOCTL_MTK_RADIO_SET_LNA) {
        if (InBytes != sizeof(Lna) || OutBytes ||
            WdfRequestRetrieveInputBuffer(Request, sizeof(Lna), &In, NULL) != STATUS_SUCCESS)
            goto Complete;
        RtlCopyMemory(&Lna, In, sizeof(Lna));
        if (Lna.Reserved || Lna.On > 1 || Lna.Handle.Function != MTK_RADIO_FUNCTION_GPS_L5) goto Complete;
        RtlCopyMemory(&Handle, &Lna.Handle, sizeof(Handle));
    } else if (Code == IOCTL_MTK_RADIO_SET_SUSPEND) {
        if (InBytes != sizeof(SuspendParam) || OutBytes ||
            WdfRequestRetrieveInputBuffer(Request, sizeof(SuspendParam), &In, NULL) != STATUS_SUCCESS)
            goto Complete;
        RtlCopyMemory(&SuspendParam, In, sizeof(SuspendParam));
        if (SuspendParam.Reserved || SuspendParam.Suspend > 1 ||
            (SuspendParam.Handle.Function != MTK_RADIO_FUNCTION_GPS &&
             SuspendParam.Handle.Function != MTK_RADIO_FUNCTION_GPS_L5)) goto Complete;
        RtlCopyMemory(&Handle, &SuspendParam.Handle, sizeof(Handle));
    } else if (Code == IOCTL_MTK_RADIO_EMI_READ) {
        if (InBytes != sizeof(Emi) ||
            WdfRequestRetrieveInputBuffer(Request, sizeof(Emi), &In, NULL) != STATUS_SUCCESS)
            goto Complete;
        RtlCopyMemory(&Emi, In, sizeof(Emi));
        if (Emi.Handle.Function != MTK_RADIO_FUNCTION_GPS || !Emi.Length || OutBytes != Emi.Length ||
            Emi.Offset >= MTK_RADIO_EMI_READ_MAX || Emi.Length > MTK_RADIO_EMI_READ_MAX - Emi.Offset)
            goto Complete;
        RtlCopyMemory(&Handle, &Emi.Handle, sizeof(Handle));
    } else {
        Status = STATUS_NOT_SUPPORTED;
        goto Complete;
    }

    ULONG Index;
    for (Index = 0; Index < MTK_CONN_RADIO_COUNT; ++Index)
        if (Functions[Index] == Handle.Function) break;
    if (Index == MTK_CONN_RADIO_COUNT || !(Child->Functions & (1UL << Handle.Function))) goto Complete;
    if (OutBytes) {
        Status = WdfRequestRetrieveOutputBuffer(Request, OutBytes, &Out, NULL);
        if (Status != STATUS_SUCCESS) goto Complete;
    }

    uint64_t Ticket = 0;
    WdfWaitLockAcquire(Pdos->Lock, NULL);
    if (RadioFile(File)->Closing) {
        Status = STATUS_FILE_CLOSED;
    } else if (WdfRequestIsCanceled(Request)) {
        Status = STATUS_CANCELLED;
    } else if (Code == IOCTL_MTK_RADIO_READ) {
        RADIO_READ_QUEUE *Read = &Child->Reads[Index];
        if (HasRequest(Read->Queue)) {
            Status = STATUS_DEVICE_BUSY;
        } else {
            Read->File = File;
            Read->Handle = Handle;
            Status = ReadNow(Child, Read, Request, &Returned);
            if (Status == STATUS_PENDING &&
                (Status = WdfRequestForwardToIoQueue(Request, Read->Queue)) == STATUS_SUCCESS) {
                WdfWaitLockRelease(Pdos->Lock);
                return;
            }
        }
    } else if (Code == IOCTL_MTK_RADIO_SET_LNA || Code == IOCTL_MTK_RADIO_SET_SUSPEND ||
               Code == IOCTL_MTK_RADIO_EMI_READ) {
        Status = RadioStatus(MtkRadioSessionStatus(Pdos->Channels, File, &Handle));
        if (Status == STATUS_SUCCESS && Code == IOCTL_MTK_RADIO_SET_SUSPEND) {
            Status = MtkConnSuspendRadioFunction(Pdos->Hardware, Handle.Function,
                                                 SuspendParam.Suspend != 0);
        } else if (Status == STATUS_SUCCESS && Code == IOCTL_MTK_RADIO_SET_LNA) {
            Status = MtkConnSetGpsLna(Pdos->Hardware, Handle.Function, Lna.On != 0);
        } else if (Status == STATUS_SUCCESS) {
            if (!Pdos->Hardware->GpsEmiProtected || !Pdos->Hardware->Emi) {
                Status = STATUS_DEVICE_NOT_READY;
            } else {
                RtlCopyMemory(Out, Pdos->Hardware->Emi + MTK_CONN_GPS_EMI_OFFSET + Emi.Offset, Emi.Length);
                Returned = Emi.Length;
            }
        }
    } else {
        MTK_RADIO_RESULT Result;
        if (Code == IOCTL_MTK_RADIO_OPEN)
            Result = MtkRadioBeginOpen(Pdos->Channels, File, Open.Function, &Handle, &Ticket);
        else if (Code == IOCTL_MTK_RADIO_CLOSE)
            Result = MtkRadioBeginClose(Pdos->Channels, File, &Handle, &Ticket);
        else
            Result = MtkRadioBeginWrite(Pdos->Channels, File, &Handle, (const UCHAR *)In + sizeof(Write),
                                        Write.Length, &Ticket);
        Status = RadioStatus(Result);
        if (Result == MtkRadioPending) {
            if (Code == IOCTL_MTK_RADIO_OPEN)
                Status = MtkConnPrepareRadioFunction(Pdos->Hardware, Handle.Function);
            if (Status == STATUS_SUCCESS || Status == STATUS_PENDING) {
                Kick(Pdos);
            } else {
                // The OPEN never left this lock; board prepare already unwound it.
                (void)MtkRadioCancel(Pdos->Channels, File, &Handle, Ticket);
                Ticket = 0;
            }
        }
        if (Code == IOCTL_MTK_RADIO_CLOSE) MtkConnSignalRadioPdos(Pdos, 0);
    }
    WdfWaitLockRelease(Pdos->Lock);
    if (Ticket) Status = WaitJob(Pdos, File, Request, &Handle, Ticket, Timeout,
                                 Code == IOCTL_MTK_RADIO_OPEN);
    if (Status == STATUS_SUCCESS && Code == IOCTL_MTK_RADIO_OPEN) {
        MTK_RADIO_SESSION Reply = {0};
        RtlCopyMemory(&Reply.Handle, &Handle, sizeof(Handle));
        Reply.MaxRead = MTK_RADIO_MAX_READ;
        Reply.MaxWrite = MTK_RADIO_V1_MAX_WRITE;
        RtlCopyMemory(Out, &Reply, sizeof(Reply));
        Returned = sizeof(Reply);
    } else if (Status == STATUS_SUCCESS && Code == IOCTL_MTK_RADIO_WRITE) {
        RtlCopyMemory(Out, &Write.Length, sizeof(Write.Length));
        Returned = sizeof(Write.Length);
    }

Complete:
    WdfRequestCompleteWithInformation(Request, Status, Status == STATUS_SUCCESS ? Returned : 0);
}

VOID RadioServiceIo(WDFWORKITEM Item)
{
    MTK_CONN_RADIO_PDOS *Pdos = RadioWork(Item)->Pdos;
    for (ULONG I = 0; I < MTK_CONN_RADIO_PDO_COUNT; ++I) {
        for (ULONG J = 0; J < MTK_CONN_RADIO_COUNT; ++J) {
            WDFREQUEST Request = NULL;
            size_t Returned = 0;
            NTSTATUS Status = STATUS_CONNECTION_RESET;
            WdfWaitLockAcquire(Pdos->Lock, NULL);
            if (Pdos->Children[I]) {
                RADIO_CHILD *Child = RadioChild(Pdos->Children[I]);
                RADIO_READ_QUEUE *Read = &Child->Reads[J];
                if (Read->Queue && HasRequest(Read->Queue) &&
                    MtkRadioReadReady(Pdos->Channels, Read->File, &Read->Handle) != MtkRadioPending &&
                    WdfIoQueueRetrieveNextRequest(Read->Queue, &Request) == STATUS_SUCCESS)
                    Status = ReadNow(Child, Read, Request, &Returned);
            }
            WdfWaitLockRelease(Pdos->Lock);
            if (Request) WdfRequestCompleteWithInformation(Request, Status, Returned);
        }

        WDFREQUEST Request = NULL;
        NTSTATUS Status = STATUS_NO_MORE_ENTRIES;
        WdfWaitLockAcquire(Pdos->Lock, NULL);
        if (Pdos->Children[I]) {
            RADIO_CHILD *Child = RadioChild(Pdos->Children[I]);
            if (Child->WaitSequence != Pdos->Sequence &&
                WdfIoQueueRetrieveNextRequest(Child->Waits, &Request) == STATUS_SUCCESS) {
                MTK_RADIO_EVENT *Event;
                WDFFILEOBJECT File = WdfRequestGetFileObject(Request);
                Status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*Event), (PVOID *)&Event, NULL);
                if (Status == STATUS_SUCCESS && !GetEvent(Pdos, RadioFile(File), Event))
                    Status = STATUS_INVALID_DEVICE_STATE;
            }
        }
        WdfWaitLockRelease(Pdos->Lock);
        if (Request) WdfRequestCompleteWithInformation(Request, Status,
                                                       Status == STATUS_SUCCESS ? sizeof(MTK_RADIO_EVENT) : 0);
    }
}

VOID RadioPdoCleanup(WDFOBJECT Object)
{
    MTK_CONN_RADIO_PDOS *Pdos = RadioChild((WDFDEVICE)Object)->Pdos;
    if (!Pdos) return;
    WdfWaitLockAcquire(Pdos->Lock, NULL);
    for (ULONG I = 0; I < MTK_CONN_RADIO_PDO_COUNT; ++I)
        if (Pdos->Children[I] == (WDFDEVICE)Object) Pdos->Children[I] = NULL;
    WdfWaitLockRelease(Pdos->Lock);
}

static NTSTATUS CreateChild(WDFDEVICE Parent, MTK_CONN_RADIO_PDOS *Pdos, PCWSTR Hardware,
                             PCWSTR Instance, ULONG Mask, WDFDEVICE *ChildDevice)
{
    PWDFDEVICE_INIT Init = WdfPdoInitAllocate(Parent);
    if (!Init) return STATUS_INSUFFICIENT_RESOURCES;
    UNICODE_STRING Id, Compatible, InstanceId;
    RtlInitUnicodeString(&Id, Hardware);
    RtlInitUnicodeString(&Compatible, L"MTK\\MT6789_CONN_RADIO");
    RtlInitUnicodeString(&InstanceId, Instance);
    NTSTATUS Status = WdfPdoInitAssignDeviceID(Init, &Id);
    if (Status == STATUS_SUCCESS) Status = WdfPdoInitAddHardwareID(Init, &Id);
    if (Status == STATUS_SUCCESS) Status = WdfPdoInitAddCompatibleID(Init, &Compatible);
    if (Status == STATUS_SUCCESS) Status = WdfPdoInitAssignInstanceID(Init, &InstanceId);
    if (Status != STATUS_SUCCESS) {
        WdfDeviceInitFree(Init);
        return Status;
    }
    WDF_FILEOBJECT_CONFIG File;
    WDF_OBJECT_ATTRIBUTES Attributes;
    WDF_FILEOBJECT_CONFIG_INIT(&File, RadioFileCreate, NULL, RadioFileCleanup);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attributes, RADIO_FILE);
    WdfDeviceInitSetFileObjectConfig(Init, &File, &Attributes);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attributes, RADIO_CHILD);
    Attributes.EvtCleanupCallback = RadioPdoCleanup;
    Attributes.ExecutionLevel = WdfExecutionLevelPassive;
    Attributes.SynchronizationScope = WdfSynchronizationScopeNone;
    WDFDEVICE Child;
    Status = WdfDeviceCreate(&Init, &Attributes, &Child);
    if (Status != STATUS_SUCCESS) {
        if (Init) WdfDeviceInitFree(Init);
        return Status;
    }
    RADIO_CHILD *Context = RadioChild(Child);
    Context->Pdos = Pdos;
    Context->Functions = Mask;
    WDF_IO_QUEUE_CONFIG Queue;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&Queue, WdfIoQueueDispatchParallel);
    Queue.PowerManaged = WdfFalse;
    Queue.EvtIoDeviceControl = RadioIoctl;
    Status = WdfIoQueueCreate(Child, &Queue, WDF_NO_OBJECT_ATTRIBUTES, NULL);
    WDF_IO_QUEUE_CONFIG_INIT(&Queue, WdfIoQueueDispatchManual);
    Queue.PowerManaged = WdfFalse;
    if (Status == STATUS_SUCCESS)
        Status = WdfIoQueueCreate(Child, &Queue, WDF_NO_OBJECT_ATTRIBUTES, &Context->Waits);
    for (ULONG I = 0; Status == STATUS_SUCCESS && I < MTK_CONN_RADIO_COUNT; ++I)
        if (Mask & (1UL << Functions[I]))
            Status = WdfIoQueueCreate(Child, &Queue, WDF_NO_OBJECT_ATTRIBUTES, &Context->Reads[I].Queue);
    if (Status == STATUS_SUCCESS) Status = WdfFdoAddStaticChild(Parent, Child);
    if (Status == STATUS_SUCCESS) {
        WdfWaitLockAcquire(Pdos->Lock, NULL);
        *ChildDevice = Child;
        WdfWaitLockRelease(Pdos->Lock);
    } else {
        WdfObjectDelete(Child);
    }
    return Status;
}

NTSTATUS MtkConnCreateRadioPdos(WDFDEVICE Parent, MTK_CONN_RADIO_PDOS *Pdos)
{
    WDF_WORKITEM_CONFIG Config;
    WDF_WORKITEM_CONFIG_INIT(&Config, RadioServiceIo);
    Config.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES Attributes;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attributes, RADIO_WORK);
    Attributes.ParentObject = Parent;
    NTSTATUS Status = WdfWorkItemCreate(&Config, &Attributes, &Pdos->Worker);
    if (Status != STATUS_SUCCESS) return Status;
    RadioWork(Pdos->Worker)->Pdos = Pdos;
    Status = CreateChild(Parent, Pdos, L"MTK\\MT6789_FM", L"FM", 1U << MTK_RADIO_FUNCTION_FM,
                         &Pdos->Children[0]);
    if (Status == STATUS_SUCCESS)
        Status = CreateChild(Parent, Pdos, L"MTK\\MT6789_GNSS", L"GNSS",
                             (1U << MTK_RADIO_FUNCTION_GPS) | (1U << MTK_RADIO_FUNCTION_GPS_L5),
                             &Pdos->Children[1]);
    return Status;
}
