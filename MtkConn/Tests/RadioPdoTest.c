// SPDX-License-Identifier: BSD-2-Clause-Patent
/* Compile the production PDO request, cancellation and completion paths. */
#include <assert.h>
#include <stdio.h>
#include <ntifs.h>
#include "../../MtkBtif/Tests/include/wdf.h"

#define FILE_DEVICE_UNKNOWN 0x22U
#define FILE_WRITE_DATA 2U
#define METHOD_BUFFERED 0U
#define METHOD_OUT_DIRECT 2U
#define CTL_CODE(Type, Function, Method, Access) (((Type) << 16) | ((Access) << 14) | ((Function) << 2) | (Method))
#define STATUS_SHARING_VIOLATION ((NTSTATUS)0xc0000043)
#define STATUS_INVALID_HANDLE ((NTSTATUS)0xc0000008)
#define STATUS_CONNECTION_RESET ((NTSTATUS)0xc000020d)
#define STATUS_DATA_OVERRUN ((NTSTATUS)0xc000003c)
#define STATUS_FILE_CLOSED ((NTSTATUS)0xc0000128)

typedef void *WDFFILEOBJECT;
typedef VOID EVT_WDF_DEVICE_FILE_CREATE(WDFDEVICE, WDFREQUEST, WDFFILEOBJECT);
typedef VOID EVT_WDF_FILE_CLEANUP(WDFFILEOBJECT);
typedef VOID EVT_WDF_OBJECT_CONTEXT_CLEANUP(WDFOBJECT);
typedef VOID EVT_WDF_WORKITEM(WDFWORKITEM);
typedef struct { EVT_WDF_WORKITEM *Run; BOOLEAN AutomaticSerialization; } WDF_WORKITEM_CONFIG;
typedef struct { EVT_WDF_DEVICE_FILE_CREATE *Open; EVT_WDF_FILE_CLEANUP *Cleanup; } WDF_FILEOBJECT_CONFIG;
#define WDF_FILEOBJECT_CONFIG_INIT(Config, Open, Close, Cleanup) (*(Config) = (WDF_FILEOBJECT_CONFIG){Open, Cleanup})
#define WDF_WORKITEM_CONFIG_INIT(Config, Run) (*(Config) = (WDF_WORKITEM_CONFIG){Run, TRUE})
VOID WdfDeviceInitSetFileObjectConfig(PWDFDEVICE_INIT, WDF_FILEOBJECT_CONFIG *, WDF_OBJECT_ATTRIBUTES *);
NTSTATUS WdfWorkItemCreate(WDF_WORKITEM_CONFIG *, WDF_OBJECT_ATTRIBUTES *, WDFWORKITEM *);
VOID WdfWorkItemEnqueue(WDFWORKITEM);
ULONG WdfIoQueueGetState(WDFQUEUE, ULONG *, ULONG *);
WDFFILEOBJECT WdfRequestGetFileObject(WDFREQUEST);
BOOLEAN WdfRequestIsCanceled(WDFREQUEST);
WDFDEVICE WdfFileObjectGetDevice(WDFFILEOBJECT);
ULONGLONG KeQueryInterruptTimePrecise(PULONGLONG);

#include "../RadioPdo.c"

typedef struct { RADIO_FILE Context; RADIO_CHILD *Child; } MOCK_FILE;
typedef struct {
    MOCK_FILE *File;
    union { MTK_RADIO_INFO Info; UCHAR Bytes[2048]; } Buffer;
    size_t In, Out, Returned;
    NTSTATUS Status;
    BOOLEAN Completed, Canceled;
} MOCK_REQUEST;
typedef struct { RADIO_CHILD *Child; MOCK_REQUEST *Pending; } MOCK_QUEUE;

static MTK_CONN_RADIO_CHANNELS Channels;
static MTK_CONN_RADIO_PDOS Pdos;
static RADIO_CHILD Child;
static RADIO_WORK Work;
static MOCK_QUEUE Default, Read, Events;
static MOCK_FILE Owner, Other;
static ULONG Lock;
static MTK_CONN_BOOTSTRAP Hardware = {.Adie = 0x6635U};
static UCHAR GpsMemory[MTK_CONN_EMI_SIZE];
static BOOLEAN FailPrep;
static ULONG LnaCalls;
static ULONG SuspendCalls;
static BOOLEAN FailSuspend;

NTSTATUS MtkConnPrepareRadioFunction(MTK_CONN_BOOTSTRAP *Given, ULONG Function)
{
    assert(Lock && Given == &Hardware && !(Given->RadioUsers & (1U << Function)));
    if (FailPrep) return STATUS_IO_DEVICE_ERROR;
    Given->RadioUsers |= 1U << Function;
    Given->RadioSuspended &= ~(1U << Function);
    return STATUS_SUCCESS;
}

NTSTATUS MtkConnReleaseRadioFunction(MTK_CONN_BOOTSTRAP *Given, ULONG Function)
{
    assert(Lock && Given == &Hardware && (Given->RadioUsers & (1U << Function)));
    Given->RadioUsers &= ~(1U << Function);
    Given->RadioSuspended &= ~(1U << Function);
    return STATUS_SUCCESS;
}

NTSTATUS MtkConnSuspendRadioFunction(MTK_CONN_BOOTSTRAP *Given, ULONG Function, BOOLEAN Suspend)
{
    assert(Lock && Given == &Hardware &&
           (Function == MTK_RADIO_FUNCTION_GPS || Function == MTK_RADIO_FUNCTION_GPS_L5) &&
           (Given->RadioUsers & (1U << Function)));
    ++SuspendCalls;
    if (FailSuspend) return STATUS_IO_DEVICE_ERROR;
    if (Suspend) Given->RadioSuspended |= 1U << Function;
    else Given->RadioSuspended &= ~(1U << Function);
    return STATUS_SUCCESS;
}

NTSTATUS MtkConnSetGpsLna(MTK_CONN_BOOTSTRAP *Given, ULONG Function, BOOLEAN On)
{
    assert(Lock && Given == &Hardware && Function == MTK_CONN_RADIO_GPS_L5 && On);
    ++LnaCalls;
    return STATUS_SUCCESS;
}
static ULONGLONG Now;
static BOOLEAN Delayed, NoAck;

PVOID TestWdfContext(WDFOBJECT Object) { return Object; }
VOID RtlCopyMemory(PVOID To, const void *From, SIZE_T Bytes) { memcpy(To, From, Bytes); }
WDFDEVICE WdfIoQueueGetDevice(WDFQUEUE Queue) { return ((MOCK_QUEUE *)Queue)->Child; }
WDFDEVICE WdfFileObjectGetDevice(WDFFILEOBJECT File) { return ((MOCK_FILE *)File)->Child; }
WDFFILEOBJECT WdfRequestGetFileObject(WDFREQUEST Request) { return ((MOCK_REQUEST *)Request)->File; }
BOOLEAN WdfRequestIsCanceled(WDFREQUEST Request) { return ((MOCK_REQUEST *)Request)->Canceled; }
VOID WdfWaitLockAcquire(WDFWAITLOCK Given, const LARGE_INTEGER *Timeout)
{ assert(Given == &Lock && !Lock && !Timeout); Lock = 1; }
VOID WdfWaitLockRelease(WDFWAITLOCK Given) { assert(Given == &Lock && Lock); Lock = 0; }
NTSTATUS WdfRequestRetrieveInputBuffer(WDFREQUEST Object, size_t Min, PVOID *Buffer, size_t *Len)
{
    MOCK_REQUEST *Request = Object;
    if (Request->In < Min) return STATUS_BUFFER_TOO_SMALL;
    *Buffer = Request->Buffer.Bytes;
    if (Len) *Len = Request->In;
    return STATUS_SUCCESS;
}
NTSTATUS WdfRequestRetrieveOutputBuffer(WDFREQUEST Object, size_t Min, PVOID *Buffer, size_t *Len)
{
    MOCK_REQUEST *Request = Object;
    if (Request->Out < Min) return STATUS_BUFFER_TOO_SMALL;
    *Buffer = Request->Buffer.Bytes;
    if (Len) *Len = Request->Out;
    return STATUS_SUCCESS;
}
NTSTATUS WdfRequestForwardToIoQueue(WDFREQUEST Request, WDFQUEUE Object)
{
    MOCK_QUEUE *Queue = Object;
    assert(!Queue->Pending && Lock);
    Queue->Pending = Request;
    return STATUS_SUCCESS;
}
NTSTATUS WdfIoQueueRetrieveNextRequest(WDFQUEUE Object, WDFREQUEST *Request)
{
    MOCK_QUEUE *Queue = Object;
    assert(Lock);
    if (!Queue->Pending) return STATUS_NO_MORE_ENTRIES;
    *Request = Queue->Pending;
    Queue->Pending = NULL;
    return STATUS_SUCCESS;
}
ULONG WdfIoQueueGetState(WDFQUEUE Object, ULONG *Queued, ULONG *Driver)
{
    assert(Lock && !Driver);
    *Queued = ((MOCK_QUEUE *)Object)->Pending != NULL;
    return 0;
}
VOID WdfRequestCompleteWithInformation(WDFREQUEST Object, NTSTATUS Status, ULONG_PTR Bytes)
{
    MOCK_REQUEST *Request = Object;
    assert(!Lock && !Request->Completed && Bytes <= Request->Out);
    Request->Completed = TRUE;
    Request->Status = Status;
    Request->Returned = Bytes;
}
VOID WdfRequestComplete(WDFREQUEST Object, NTSTATUS Status) { WdfRequestCompleteWithInformation(Object, Status, 0); }
VOID WdfWorkItemEnqueue(WDFWORKITEM Worker) { assert(Worker == &Work && Lock); }
ULONGLONG KeQueryInterruptTimePrecise(PULONGLONG Counter) { *Counter = 0; return Now; }
NTSTATUS KeDelayExecutionThread(int Mode, BOOLEAN Alertable, const LARGE_INTEGER *Delay)
{
    assert(!Lock && Mode == KernelMode && !Alertable && Delay->QuadPart < 0);
    Now += (ULONGLONG)-Delay->QuadPart;
    Delayed = TRUE;
    return STATUS_SUCCESS;
}

static VOID Wake(PVOID Context)
{
    assert(Context == &Channels && Lock);
    if (NoAck) return;
    MTK_RADIO_TX_VIEW View;
    if (!MtkRadioNextTx(&Channels, &View)) return;
    assert(MtkRadioTxPosted(&Channels, View.Ticket));
    if (View.Operation != MtkRadioData) {
        assert(Hardware.RadioUsers & (1U << View.Function));
        assert(MtkRadioControlReply(&Channels, View.Ticket, true));
        if (View.Operation == MtkRadioFunctionOff)
            assert(MtkConnReleaseRadioFunction(&Hardware, View.Function) == STATUS_SUCCESS);
    }
}
static MTK_CONN_BTIF_RADIO_WAKE *Notify = Wake;
static PVOID WakeContext = &Channels;

static void Io(MOCK_REQUEST *Request, MOCK_FILE *File, ULONG Code, const void *Data, size_t In, size_t Out)
{
    assert(!Lock);
    *Request = (MOCK_REQUEST){.File = File, .In = In, .Out = Out};
    if (In) memcpy(Request->Buffer.Bytes, Data, In);
    RadioIoctl(&Default, Request, Out, In, Code);
}

static void Complete(const MOCK_REQUEST *Request, NTSTATUS Status, size_t Returned)
{ assert(Request->Completed && Request->Status == Status && Request->Returned == Returned); }

int main(void)
{
    Pdos = (MTK_CONN_RADIO_PDOS){.Channels = &Channels, .Lock = &Lock, .Hardware = &Hardware,
                                .Wake = &Notify, .WakeContext = &WakeContext, .Worker = &Work,
                                .Children = {&Child, NULL}};
    Work.Pdos = &Pdos;
    Child = (RADIO_CHILD){.Pdos = &Pdos, .Functions = 1U << MTK_RADIO_FUNCTION_FM, .Waits = &Events};
    Child.Reads[0].Queue = &Read;
    Read.Child = Events.Child = Default.Child = Owner.Child = Other.Child = &Child;

    MOCK_REQUEST Req, Pending, Event;
    const MTK_RADIO_OPEN_PARAM Open = {sizeof(Open), MTK_RADIO_IO_VERSION, MTK_RADIO_FUNCTION_FM, 0};
    RadioFileCreate(&Child, &((MOCK_REQUEST){0}), &Owner);
    Io(&Req, &Owner, IOCTL_MTK_RADIO_QUERY_INFO, NULL, 0, sizeof(MTK_RADIO_INFO));
    Complete(&Req, STATUS_SUCCESS, sizeof(MTK_RADIO_INFO));
    assert(Req.Buffer.Info.Generation == 0 && Req.Buffer.Info.State == MTK_RADIO_STATE_RESETTING &&
           Req.Buffer.Info.Functions == 0);

    ULONG EventSize = sizeof(MTK_RADIO_EVENT);
    Io(&Event, &Owner, IOCTL_MTK_RADIO_WAIT_EVENT, &EventSize, sizeof(EventSize), EventSize);
    assert(Events.Pending == &Event && !Event.Completed);
    WdfWaitLockAcquire(Pdos.Lock, NULL);
    assert(MtkRadioStart(&Channels, 0) == MtkRadioOk);
    MtkConnSignalRadioPdos(&Pdos, MTK_RADIO_EVENT_RESET_END);
    WdfWaitLockRelease(Pdos.Lock);
    RadioServiceIo(&Work);
    Complete(&Event, STATUS_SUCCESS, EventSize);
    MTK_RADIO_EVENT Started;
    memcpy(&Started, Event.Buffer.Bytes, sizeof(Started));
    assert(Started.Type == MTK_RADIO_EVENT_RESET_END && Started.Generation == 1 && Started.Sequence == 1);

    RadioFileCreate(&Child, &((MOCK_REQUEST){0}), &Other);
    Io(&Req, &Other, IOCTL_MTK_RADIO_QUERY_INFO, NULL, 0, sizeof(MTK_RADIO_INFO));
    Complete(&Req, STATUS_SUCCESS, sizeof(MTK_RADIO_INFO));
    assert(Req.Buffer.Info.State == MTK_RADIO_STATE_READY && Req.Buffer.Info.Generation == 1 &&
           Req.Buffer.Info.Functions == 0 && Req.Buffer.Info.AdieId == Hardware.Adie);
    Io(&Event, &Other, IOCTL_MTK_RADIO_WAIT_EVENT, &EventSize, sizeof(EventSize), EventSize);
    assert(Events.Pending == &Event && !Event.Completed);
    Events.Pending = NULL;
    WdfRequestComplete(&Event, STATUS_CANCELLED);
    Io(&Req, &Owner, IOCTL_MTK_RADIO_OPEN, &Open, sizeof(Open), sizeof(MTK_RADIO_SESSION));
    Complete(&Req, STATUS_DEVICE_NOT_READY, 0);

    MtkRadioStop(&Channels);
    assert(MtkRadioStart(&Channels, (1U << MTK_RADIO_FUNCTION_FM) | (1U << MTK_RADIO_FUNCTION_GPS)) == MtkRadioOk);
    Io(&Req, &Owner, IOCTL_MTK_RADIO_OPEN, &Open, sizeof(Open), sizeof(MTK_RADIO_SESSION) - 1);
    Complete(&Req, STATUS_INVALID_PARAMETER, 0);
    MTK_RADIO_OPEN_PARAM Wrong = Open;
    Wrong.Function = MTK_RADIO_FUNCTION_GPS;
    Io(&Req, &Owner, IOCTL_MTK_RADIO_OPEN, &Wrong, sizeof(Wrong), sizeof(MTK_RADIO_SESSION));
    Complete(&Req, STATUS_INVALID_PARAMETER, 0);
    Io(&Req, &Owner, IOCTL_MTK_RADIO_OPEN, &Open, sizeof(Open), sizeof(MTK_RADIO_SESSION));
    Complete(&Req, STATUS_SUCCESS, sizeof(MTK_RADIO_SESSION));
    MTK_RADIO_SESSION Session;
    memcpy(&Session, Req.Buffer.Bytes, sizeof(Session));
    assert(Session.Handle.Session && Session.MaxWrite == MTK_RADIO_V1_MAX_WRITE);
    Io(&Req, &Other, IOCTL_MTK_RADIO_CLOSE, &Session.Handle, sizeof(Session.Handle), 0);
    Complete(&Req, STATUS_INVALID_HANDLE, 0);

    Io(&Pending, &Owner, IOCTL_MTK_RADIO_READ, &Session.Handle, sizeof(Session.Handle), 3);
    assert(!Pending.Completed && Read.Pending == &Pending);
    Io(&Req, &Owner, IOCTL_MTK_RADIO_READ, &Session.Handle, sizeof(Session.Handle), 3);
    Complete(&Req, STATUS_DEVICE_BUSY, 0);
    // Framework removes a canceled manual-queue request before completing it.
    Read.Pending = NULL;
    WdfRequestComplete(&Pending, STATUS_CANCELLED);
    Complete(&Pending, STATUS_CANCELLED, 0);
    Io(&Pending, &Owner, IOCTL_MTK_RADIO_READ, &Session.Handle, sizeof(Session.Handle), 3);
    assert(!Pending.Completed && Read.Pending == &Pending);
    const UCHAR Rx[] = {1, 0, 2, 3};
    MtkRadioReceive(&Channels, 1, Rx, sizeof(Rx));
    RadioServiceIo(&Work);
    Complete(&Pending, STATUS_SUCCESS, 3);
    assert(!memcmp(Pending.Buffer.Bytes, Rx, 3));
    Io(&Req, &Owner, IOCTL_MTK_RADIO_READ, &Session.Handle, sizeof(Session.Handle), 3);
    Complete(&Req, STATUS_SUCCESS, 1);
    assert(Req.Buffer.Bytes[0] == Rx[3]);

    MTK_RADIO_WRITE_HEADER Write = {Session.Handle, 1, 0};
    UCHAR Payload[sizeof(Write) + 1];
    memcpy(Payload, &Write, sizeof(Write));
    Payload[sizeof(Write)] = 0xaa;
    Io(&Req, &Owner, IOCTL_MTK_RADIO_WRITE, Payload, sizeof(Payload), sizeof(ULONG));
    Complete(&Req, STATUS_SUCCESS, sizeof(ULONG));
    assert(Req.Buffer.Bytes[0] == 1);
    NoAck = TRUE;
    Io(&Req, &Owner, IOCTL_MTK_RADIO_WRITE, Payload, sizeof(Payload), sizeof(ULONG));
    Complete(&Req, STATUS_DEVICE_BUSY, 0);
    assert(Delayed && Channels.Lanes[0].Job == MtkRadioIdle);
    NoAck = FALSE;

    Io(&Event, &Owner, IOCTL_MTK_RADIO_WAIT_EVENT, &EventSize, sizeof(EventSize), EventSize);
    assert(Events.Pending == &Event && !Event.Completed);
    Io(&Pending, &Owner, IOCTL_MTK_RADIO_READ, &Session.Handle, sizeof(Session.Handle), 3);
    assert(Read.Pending == &Pending);
    WdfWaitLockAcquire(Pdos.Lock, NULL);
    MtkRadioStop(&Channels);
    MtkConnSignalRadioPdos(&Pdos, MTK_RADIO_EVENT_STOPPING);
    WdfWaitLockRelease(Pdos.Lock);
    RadioServiceIo(&Work);
    Complete(&Event, STATUS_SUCCESS, EventSize);
    MTK_RADIO_EVENT Stopped;
    memcpy(&Stopped, Event.Buffer.Bytes, sizeof(Stopped));
    assert(Stopped.Type == MTK_RADIO_EVENT_STOPPING && Stopped.Generation == Session.Handle.Generation);
    Complete(&Pending, STATUS_CONNECTION_RESET, 0);
    Io(&Req, &Owner, IOCTL_MTK_RADIO_CLOSE, &Session.Handle, sizeof(Session.Handle), 0);
    Complete(&Req, STATUS_SUCCESS, 0);
    Hardware.RadioUsers = 0; // parent stopped the hardware after reset
    const ULONG GpsFunctions = (1U << MTK_RADIO_FUNCTION_GPS) | (1U << MTK_RADIO_FUNCTION_GPS_L5);
    Child.Functions = GpsFunctions;
    assert(MtkRadioStart(&Channels, GpsFunctions) == MtkRadioOk);
    Io(&Req, &Owner, IOCTL_MTK_RADIO_EMI_INIT, NULL, 0, sizeof(MTK_RADIO_EMI_INFO));
    Complete(&Req, STATUS_DEVICE_NOT_READY, 0);
    Hardware.GpsEmiProtected = TRUE;
    Hardware.EmiBase = 0x7f000000U;
    Hardware.Emi = GpsMemory;
    Io(&Req, &Owner, IOCTL_MTK_RADIO_EMI_INIT, NULL, 0, sizeof(MTK_RADIO_EMI_INFO));
    Complete(&Req, STATUS_SUCCESS, sizeof(MTK_RADIO_EMI_INFO));
    MTK_RADIO_EMI_INFO EmiInfo;
    memcpy(&EmiInfo, Req.Buffer.Bytes, sizeof(EmiInfo));
    assert(EmiInfo.AdcCaptureAddress == 0x7f400000U && EmiInfo.WindowBytes == MTK_CONN_GPS_EMI_BYTES);
    FailPrep = TRUE;
    Io(&Req, &Owner, IOCTL_MTK_RADIO_OPEN, &Wrong, sizeof(Wrong), sizeof(MTK_RADIO_SESSION));
    Complete(&Req, STATUS_IO_DEVICE_ERROR, 0);
    assert(!Hardware.RadioUsers && Channels.Lanes[1].Phase == MtkRadioFree);
    FailPrep = FALSE;
    NoAck = TRUE;
    Io(&Req, &Owner, IOCTL_MTK_RADIO_OPEN, &Wrong, sizeof(Wrong), sizeof(MTK_RADIO_SESSION));
    Complete(&Req, STATUS_IO_TIMEOUT, 0);
    assert(!Hardware.RadioUsers && Channels.Lanes[1].Phase == MtkRadioFree);
    NoAck = FALSE;
    Io(&Req, &Owner, IOCTL_MTK_RADIO_OPEN, &Wrong, sizeof(Wrong), sizeof(MTK_RADIO_SESSION));
    Complete(&Req, STATUS_SUCCESS, sizeof(MTK_RADIO_SESSION));
    memcpy(&Session, Req.Buffer.Bytes, sizeof(Session));
    MTK_RADIO_EMI_READ_PARAM EmiRead = {Session.Handle, MTK_RADIO_EMI_READ_MAX - 1, 1};
    GpsMemory[MTK_CONN_GPS_EMI_OFFSET + EmiRead.Offset] = 0xa5;
    Io(&Req, &Other, IOCTL_MTK_RADIO_EMI_READ, &EmiRead, sizeof(EmiRead), 1);
    Complete(&Req, STATUS_INVALID_HANDLE, 0);
    Io(&Req, &Owner, IOCTL_MTK_RADIO_EMI_READ, &EmiRead, sizeof(EmiRead), 1);
    Complete(&Req, STATUS_SUCCESS, 1);
    assert(Req.Buffer.Bytes[0] == 0xa5);
    ++EmiRead.Length;
    Io(&Req, &Owner, IOCTL_MTK_RADIO_EMI_READ, &EmiRead, sizeof(EmiRead), 2);
    Complete(&Req, STATUS_INVALID_PARAMETER, 0);
    MTK_RADIO_SUSPEND_PARAM Suspend = {Session.Handle, 1, 0};
    Io(&Req, &Other, IOCTL_MTK_RADIO_SET_SUSPEND, &Suspend, sizeof(Suspend), 0);
    Complete(&Req, STATUS_INVALID_HANDLE, 0);
    Io(&Req, &Owner, IOCTL_MTK_RADIO_SET_SUSPEND, &Suspend, sizeof(Suspend) - 1, 0);
    Complete(&Req, STATUS_INVALID_PARAMETER, 0);
    Suspend.Suspend = 2;
    Io(&Req, &Owner, IOCTL_MTK_RADIO_SET_SUSPEND, &Suspend, sizeof(Suspend), 0);
    Complete(&Req, STATUS_INVALID_PARAMETER, 0);
    Suspend.Suspend = 1;
    Suspend.Reserved = 1;
    Io(&Req, &Owner, IOCTL_MTK_RADIO_SET_SUSPEND, &Suspend, sizeof(Suspend), 0);
    Complete(&Req, STATUS_INVALID_PARAMETER, 0);
    Suspend.Reserved = 0;
    FailSuspend = TRUE;
    Io(&Req, &Owner, IOCTL_MTK_RADIO_SET_SUSPEND, &Suspend, sizeof(Suspend), 0);
    Complete(&Req, STATUS_IO_DEVICE_ERROR, 0);
    assert(!Hardware.RadioSuspended);
    FailSuspend = FALSE;
    Io(&Req, &Owner, IOCTL_MTK_RADIO_SET_SUSPEND, &Suspend, sizeof(Suspend), 0);
    Complete(&Req, STATUS_SUCCESS, 0);
    assert(Hardware.RadioSuspended == 1U << MTK_RADIO_FUNCTION_GPS);
    Suspend.Suspend = 0;
    Io(&Req, &Owner, IOCTL_MTK_RADIO_SET_SUSPEND, &Suspend, sizeof(Suspend), 0);
    Complete(&Req, STATUS_SUCCESS, 0);
    assert(!Hardware.RadioSuspended && SuspendCalls == 3);
    Io(&Req, &Owner, IOCTL_MTK_RADIO_CLOSE, &Session.Handle, sizeof(Session.Handle), 0);
    Complete(&Req, STATUS_SUCCESS, 0);
    Wrong.Function = MTK_RADIO_FUNCTION_GPS_L5;
    Io(&Req, &Owner, IOCTL_MTK_RADIO_OPEN, &Wrong, sizeof(Wrong), sizeof(MTK_RADIO_SESSION));
    Complete(&Req, STATUS_SUCCESS, sizeof(MTK_RADIO_SESSION));
    memcpy(&Session, Req.Buffer.Bytes, sizeof(Session));
    MTK_RADIO_LNA_PARAM Lna = {Session.Handle, 1, 0};
    Io(&Req, &Owner, IOCTL_MTK_RADIO_SET_LNA, &Lna, sizeof(Lna), 0);
    Complete(&Req, STATUS_SUCCESS, 0);
    assert(LnaCalls == 1);
    Suspend = (MTK_RADIO_SUSPEND_PARAM){Session.Handle, 1, 0};
    Io(&Req, &Owner, IOCTL_MTK_RADIO_SET_SUSPEND, &Suspend, sizeof(Suspend), 0);
    Complete(&Req, STATUS_SUCCESS, 0);
    assert(Hardware.RadioSuspended == 1U << MTK_RADIO_FUNCTION_GPS_L5 && SuspendCalls == 4);
    RadioFileCleanup(&Owner);
    assert(!Hardware.RadioUsers && !Hardware.RadioSuspended);
    RadioPdoCleanup(&Child);
    assert(!Pdos.Children[0]);
    RadioServiceIo(&Work);
    puts("CONN radio PDO: first attach, event subscription, ABI lengths, sessions, cancel and STOPPING passed");
    return 0;
}
