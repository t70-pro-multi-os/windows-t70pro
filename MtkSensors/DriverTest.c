// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * Actual production UMDF2/SensorsCx callbacks of Driver.c in ARM64 machine
 * code, run in Unicorn by Windows/test-request.py. WDF, SensorsCx, the
 * registry, the clock and the SCP are modelled: the SCP model answers the
 * stock sensorhub frames on mailbox 2 (acknowledgements, READY, LIST, data
 * notifications) and records every control the driver sends.
 */
#define WIN32_NO_STATUS
#include <windows.h>
#undef WIN32_NO_STATUS
#include <ntstatus.h>
#include <wdf.h>
#include <sensorscx.h>
#include <sensorsutils.h>

ULONGLONG TestTick(void);
VOID TestSleep(DWORD Ms);
VOID TestFileTime(LPFILETIME Time);
VOID TestInterruptTime(PULONGLONG Time);
VOID TestUnbiasedTime(PULONGLONG Time);
BOOL TestFileTimeToSystemTime(const FILETIME *Time, LPSYSTEMTIME SystemTime);
BOOL TestSystemTimeToLocal(const TIME_ZONE_INFORMATION *Zone, const SYSTEMTIME *Utc, LPSYSTEMTIME Local);
LONG TestFlush(HKEY Key);
ULONG TestMarshalledSize(const PSENSOR_COLLECTION_LIST List);
NTSTATUS TestCopy(PSENSOR_COLLECTION_LIST Target, const PSENSOR_COLLECTION_LIST Source);
#define GetTickCount64 TestTick
#define Sleep TestSleep
#define GetSystemTimePreciseAsFileTime TestFileTime
#define QueryInterruptTimePrecise TestInterruptTime
#define QueryUnbiasedInterruptTimePrecise TestUnbiasedTime
#define FileTimeToSystemTime TestFileTimeToSystemTime
#define SystemTimeToTzSpecificLocalTime TestSystemTimeToLocal
#define RegFlushKey TestFlush
#define CollectionsListGetMarshalledSize TestMarshalledSize
#define CollectionsListCopyAndMarshall TestCopy
/* The emulated harness is deliberately import-free. */
static VOID TestDebugString(LPCSTR Text) { (void)Text; }
#define OutputDebugStringA TestDebugString
#include "Driver.c"
#undef OutputDebugStringA

static WDFFUNC Table[WdfFunctionTableNumEntries];
const WDFFUNC *WdfFunctions = Table;
PWDF_DRIVER_GLOBALS WdfDriverGlobals;
BOOLEAN WdfClientVersionHigherThanFramework;
ULONG WdfStructureCount;
WDF_STRUCT_INFO WdfStructures;
PSENSORSCX_EXPORTED_INTERFACES SensorscxFunctions[SensorscxFunctionTableNumEntries];
PSENSORSCX_DRIVER_GLOBALS SensorscxDriverGlobals;
__declspec(dllexport) unsigned MtkSensorsAssertionCount;

static unsigned Failure;
#define CHECK(X) do { MtkSensorsAssertionCount++; if (!(X) && !Failure) Failure = __LINE__; } while (0)

#pragma function(memcpy, memset)
/* Word loops where both ends allow it: the fake regions are megabytes. */
void *memcpy(void *To, const void *From, size_t N)
{
    volatile UCHAR *A = To; const volatile UCHAR *B = From;
    if (!(((ULONG_PTR)A | (ULONG_PTR)B) & 7)) {
        for (; N >= 8; N -= 8, A += 8, B += 8) *(volatile ULONGLONG *)A = *(const volatile ULONGLONG *)B;
    }
    while (N--) *A++ = *B++;
    return To;
}
void *memset(void *To, int Value, size_t N)
{
    volatile UCHAR *A = To;
    if (!((ULONG_PTR)A & 7)) {
        ULONGLONG W = (UCHAR)Value * 0x0101010101010101ULL;
        for (; N >= 8; N -= 8, A += 8) *(volatile ULONGLONG *)A = W;
    }
    while (N--) *A++ = (UCHAR)Value;
    return To;
}
void __cdecl __security_init_cookie(void) {}

#define DEV ((WDFDEVICE)(ULONG_PTR)0x1000)
#define LOCK ((WDFWAITLOCK)(ULONG_PTR)0x3000)
#define INTR ((WDFINTERRUPT)(ULONG_PTR)0x4000)
#define KEY ((WDFKEY)(ULONG_PTR)0x5000)
#define RAW ((WDFCMRESLIST)(ULONG_PTR)0x6000)
#define TRANSLATED ((WDFCMRESLIST)(ULONG_PTR)0x7000)
#define HKEY_FAKE ((HANDLE)(ULONG_PTR)0x5555)
#define RETRY_TIMER ((WDFTIMER)(ULONG_PTR)0x8000)
#define SERVICE_WORK ((WDFWORKITEM)(ULONG_PTR)0x8100)
static LONGLONG RetryDue;
static BOOLEAN WorkEnqueued;
static NTSTATUS MockTimerCreate(PWDF_DRIVER_GLOBALS G1, PWDF_TIMER_CONFIG Config,
                                PWDF_OBJECT_ATTRIBUTES A, WDFTIMER *Out)
{
    (void)G1;
    CHECK(A->ParentObject == DEV && A->ExecutionLevel == WdfExecutionLevelPassive);
    CHECK(Config->EvtTimerFunc == SnsRetry && !Config->Period && !Config->AutomaticSerialization);
    *Out = RETRY_TIMER;
    RetryDue = 0;
    return STATUS_SUCCESS;
}
static WDFOBJECT MockTimerParent(PWDF_DRIVER_GLOBALS G1, WDFTIMER Timer)
{
    (void)G1;
    CHECK(Timer == RETRY_TIMER);
    return DEV;
}
#define SENSOR_BASE 0x9000U
#define CFG_PHYS 0x10724000LL
#define MBOX_PHYS 0x107FD000LL
#define DATA_PHYS 0x7E2CA700LL
#define AUX_PHYS 0x7E76D800LL
#define G 9.80665f

static __declspec(align(16)) ULONG CfgMem[0x1000 / 4], MboxMem[0x110 / 4], DataMem[0x100000 / 4], AuxMem[0x13200 / 4];
static SNS_DEVICE DeviceContext;
static SNS_SENSOR_CONTEXT SensorContexts[MtkWinSensorCount];
static ULONGLONG Tick;
static unsigned Depth, Unmaps, Flushes, Closes, SpmClears, BadAccess;
static WDF_PNPPOWER_EVENT_CALLBACKS Pnp;
static WDF_POWER_POLICY_EVENT_CALLBACKS PowerPolicy;
static SENSOR_CONTROLLER_CONFIG Controller;
static unsigned InterruptCreates, IdleAssignments, IdleReferences;
static BOOLEAN IdleAssigned, CanWake;
static CM_PARTIAL_RESOURCE_DESCRIPTOR Res[6], RawRes[6];
static ULONG ResCount;

/* Registry. */
static UCHAR DiagStore[MTK_SENSORS_DIAG_BYTES];
static ULONG DiagWrites;
static UCHAR CalStore[MTK_HUB_TYPE_LIMIT][SNS_CAL_MAX];
static ULONG CalBytes[MTK_HUB_TYPE_LIMIT];

/* SensorsCx. */
static unsigned SensorCount, CreateFailAt, InitFailAt, DeletedSensorCount, Reports[MtkWinSensorCount];
static SENSOROBJECT Objects[MtkWinSensorCount];
static GUID CreatedType[MtkWinSensorCount];
static ULONG EnumCount[MtkWinSensorCount];
static SNS_DATA_LIST LastData[MtkWinSensorCount];
static BOOLEAN CaptureBatch;
static unsigned BatchCount;
static ULONGLONG BatchStamps[SNS_QUEUE + 12];
static float BatchX[ARRAYSIZE(BatchStamps)];

/* SCP model. */
static struct {
    ULONG Pending;
    UCHAR Notify[8][MTK_HUB_NOTIFY_BYTES];
    unsigned NotifyCount;
    UCHAR Ack[4][MTK_HUB_ACK_BYTES];
    unsigned AckCount;
    BOOLEAN Zts, LegacyList, WrongPrivateNames, OnlyUnsupported, PartialFirst, NoReady, EmptyList, StaleOnce, NoDeviceOrientation;
    BOOLEAN SplitList;
    unsigned DropReady, DropAcks;
    unsigned Flood;          /* unusable acknowledgements still to send, one per ms */
    int RefuseCommand, RefuseType; /* RefuseType -1: any hub type */
    signed char RefuseStatus;
    UCHAR LastSeq, LastType, LastCmd;
    ULONG Busy;
    unsigned Controls, Log[160], LogCount, ListRequests, Readies;
    UCHAR Payload[MTK_HUB_TYPE_LIMIT][16][56];
    UCHAR LastPayload[56];
    unsigned LastLength;
    unsigned Shares;
    ULONG ShareBase[MtkHubPayloadCount];
    BOOLEAN Enabled[MTK_HUB_TYPE_LIMIT];
    ULONGLONG Period[MTK_HUB_TYPE_LIMIT], Latency[MTK_HUB_TYPE_LIMIT];
    BOOLEAN NotifyOnFlush;
    UCHAR Config[MTK_HUB_TYPE_LIMIT][SNS_CAL_MAX];
    unsigned ConfigLength[MTK_HUB_TYPE_LIMIT];
    BOOLEAN Masked;
    ULONG DataWrite;
    LONGLONG ScpNs;
    UCHAR Sequence;
} Scp;

static BOOLEAN Near(float A, float B) { float D = A - B; return D < 0.0005f && D > -0.0005f; }
static void Put(UCHAR *P, ULONG V) { P[0] = (UCHAR)V; P[1] = (UCHAR)(V >> 8); P[2] = (UCHAR)(V >> 16); P[3] = (UCHAR)(V >> 24); }
static ULONG Get(const UCHAR *P) { return (ULONG)P[0] | ((ULONG)P[1] << 8) | ((ULONG)P[2] << 16) | ((ULONG)P[3] << 24); }

ULONGLONG TestTick(void) { return Tick; }
VOID TestSleep(DWORD Ms) { CHECK(Ms >= 1 && Ms <= 10); Tick += Ms; }
VOID TestFileTime(LPFILETIME T) { ULONGLONG V = 0x01DB000000000000ULL + Tick * 10000ULL; T->dwLowDateTime = (DWORD)V; T->dwHighDateTime = (DWORD)(V >> 32); }
VOID TestInterruptTime(PULONGLONG Time) { *Time = Tick * 10000ULL; }
VOID TestUnbiasedTime(PULONGLONG Time) { *Time = Tick * 9000ULL; }
NTSTATUS MtkSnsReadCounter(ULONGLONG *Counter)
{
    *Counter = UINT64_C(0x100000000) + Tick * 13000ULL;
    return STATUS_SUCCESS;
}
BOOL TestFileTimeToSystemTime(const FILETIME *Time, LPSYSTEMTIME SystemTime)
{
    (void)Time;
    *SystemTime = (SYSTEMTIME){2026, 12, 0, 20, 13, 10, 1, 0};
    return TRUE;
}
BOOL TestSystemTimeToLocal(const TIME_ZONE_INFORMATION *Zone, const SYSTEMTIME *Utc, LPSYSTEMTIME Local)
{
    (void)Zone;
    *Local = *Utc;
    Local->wHour += 9;
    return TRUE;
}
LONG TestFlush(HKEY Key) { CHECK(Key == (HKEY)HKEY_FAKE && Depth == 1); Flushes++; return 0; }
ULONG TestMarshalledSize(const PSENSOR_COLLECTION_LIST L) { return (ULONG)SNS_LIST_BYTES(L->Count); }
NTSTATUS TestCopy(PSENSOR_COLLECTION_LIST Target, const PSENSOR_COLLECTION_LIST Source)
{
    CHECK(Target->AllocatedSizeInBytes >= SNS_LIST_BYTES(Source->Count));
    memcpy(Target->List, Source->List, Source->Count * sizeof(SENSOR_VALUE_PAIR));
    Target->Count = Source->Count;
    return STATUS_SUCCESS;
}

// ---- SCP model ---------------------------------------------------------------

static void Header(UCHAR *F, UCHAR Seq, UCHAR Type, UCHAR Cmd, UCHAR Len) { F[0] = Seq; F[1] = Type; F[2] = Cmd; F[3] = Len; F[4] = MtkHubCrc8(F, 4); }

static void Load(void)
{
    if (!(Scp.Pending & (1U << MTK_HUB_PIN_NOTIFY_IN)) && Scp.NotifyCount) {
        for (unsigned W = 0; W < 7; ++W) MboxMem[MTK_HUB_PIN_NOTIFY_IN * 2 + W] = Get(Scp.Notify[0] + W * 4);
        for (unsigned I = 1; I < Scp.NotifyCount; ++I) memcpy(Scp.Notify[I - 1], Scp.Notify[I], MTK_HUB_NOTIFY_BYTES);
        Scp.NotifyCount--;
        Scp.Pending |= 1U << MTK_HUB_PIN_NOTIFY_IN;
    }
    if (!(Scp.Pending & (1U << MTK_HUB_PIN_ACK)) && Scp.AckCount) {
        MboxMem[MTK_HUB_PIN_ACK * 2] = Get(Scp.Ack[0]);
        MboxMem[MTK_HUB_PIN_ACK * 2 + 1] = Get(Scp.Ack[0] + 4);
        for (unsigned I = 1; I < Scp.AckCount; ++I) memcpy(Scp.Ack[I - 1], Scp.Ack[I], MTK_HUB_ACK_BYTES);
        Scp.AckCount--;
        Scp.Pending |= 1U << MTK_HUB_PIN_ACK;
    }
    if (!(Scp.Pending & (1U << MTK_HUB_PIN_ACK)) && Scp.Flood) {
        /* A steady stream for the last control, one frame per millisecond:
         * corrupt CRC, stale sequence and another command in turn. */
        UCHAR A[MTK_HUB_ACK_BYTES];
        memset(A, 0, sizeof(A));
        A[0] = Scp.Flood % 3 == 1 ? (UCHAR)(Scp.LastSeq - 1) : Scp.LastSeq;
        A[1] = Scp.LastType;
        A[2] = Scp.Flood % 3 == 2 ? (UCHAR)(Scp.LastCmd ^ 1) : Scp.LastCmd;
        A[4] = (UCHAR)(MtkHubCrc8(A, 4) ^ (Scp.Flood % 3 == 0 ? 0xFF : 0));
        MboxMem[MTK_HUB_PIN_ACK * 2] = Get(A);
        MboxMem[MTK_HUB_PIN_ACK * 2 + 1] = Get(A + 4);
        Scp.Flood--;
        Tick++;
        Scp.Pending |= 1U << MTK_HUB_PIN_ACK;
    }
}

static void QueueNotify(UCHAR Type, UCHAR Cmd, const LONG *Values)
{
    UCHAR *F;
    CHECK(Scp.NotifyCount < 8);
    if (Scp.NotifyCount >= 8) return;
    F = Scp.Notify[Scp.NotifyCount++];
    memset(F, 0, MTK_HUB_NOTIFY_BYTES);
    Header(F, Scp.Sequence++, Type, Cmd, 20);
    for (unsigned I = 0; Values && I < 5; ++I) Put(F + 8 + I * 4, (ULONG)Values[I]);
    Load();
}

static void QueueAck(UCHAR Seq, UCHAR Type, UCHAR Cmd, signed char Status)
{
    UCHAR *A = Scp.Ack[Scp.AckCount++];
    memset(A, 0, MTK_HUB_ACK_BYTES);
    A[0] = Seq; A[1] = Type; A[2] = Cmd; A[3] = (UCHAR)Status; A[4] = MtkHubCrc8(A, 4);
    Load();
}

static const struct { UCHAR Type; ULONG Gain; const char *Name, *Vendor; } ListEntries[] = {
    { 1, 1000, "qmi8658_acc", "qst" }, { 2, 100, "qmc6308", "qst" }, { 3, 1000, "orientation", "mtk" },
    { 4, 1000, "qmi8658_gyro", "qst" }, { 5, 1, "stk3x1x_als", "sensortek" }, { 8, 1, "stk3x1x_ps", "sensortek" },
    { 9, 1000, "gravity", "mtk" }, { 10, 1000, "linear", "mtk" }, { 11, 1000000, "rotvec", "mtk" },
    { 15, 1000000, "gamerotvec", "mtk" }, { 19, 1, "step_counter", "mtk" }, { 20, 1000000, "geomagrotvec", "mtk" },
    { MtkHubDeviceOrientation, 1, "devori", "mtk" }, { 35, 1000, "uncali_acc", "qst" },
    { 14, 100, "uncali_mag", "mtk" }, { 16, 1000, "uncali_gyro", "mtk" },
    { 17, 1, "significant", "mtk" }, { 18, 1, "step_detect", "mtk" },
    { 22, 1, "tilt", "mtk" }, { 23, 1, "wake", "mtk" },
    { 24, 1, "glance", "mtk" }, { 25, 1, "pickup", "mtk" },
    { 29, 1, "stationary", "mtk" }, { 30, 1, "motion", "mtk" },
    { 55, 1, "vc36658_rgb", "vishay" }, { 56, 100, "icm4263x_temp", "invensense" },
    { 57, 1, "sx9310", "semtech" }, { 6, 100, "bmp280", "bosch" },
    { 36, 1, "hinge_angle", "mtk" },
};

static void AnswerList(void)
{
    UCHAR *Ring = (UCHAR *)AuxMem + 0x10000;
    ULONG Bytes = 0;
    Scp.ListRequests++;
    for (unsigned I = 0; I < sizeof(ListEntries) / sizeof(ListEntries[0]); ++I) {
        if (Scp.LegacyList && I >= 20) continue;
        if (Scp.OnlyUnsupported && I != 0) continue;
        if (Scp.PartialFirst && Scp.ListRequests == 1 && I != 0) continue;
        if (Scp.SplitList && I % 2 != (Scp.ListRequests - 1) % 2) continue;
        if (Scp.NoDeviceOrientation && ListEntries[I].Type == MtkHubDeviceOrientation) continue;
        UCHAR *E = Ring + MTK_HUB_RING_HEADER + Bytes;
        memset(E, 0, MTK_HUB_LIST_ENTRY_BYTES);
        E[0] = Scp.OnlyUnsupported ? 34 : ListEntries[I].Type;
        Put(E + 4, Scp.EmptyList ? 0 : ListEntries[I].Gain);
        for (unsigned C = 0; C < 15 && ListEntries[I].Name[C]; ++C) E[8 + C] = (UCHAR)ListEntries[I].Name[C];
        for (unsigned C = 0; C < 15 && ListEntries[I].Vendor[C]; ++C) E[24 + C] = (UCHAR)ListEntries[I].Vendor[C];
        if (Scp.Zts && E[0] == 6) memcpy(E + 8, "zts8032", 8);
        if (Scp.WrongPrivateNames && E[0] >= 55 && E[0] <= 57) E[8] = '!';
        Bytes += MTK_HUB_LIST_ENTRY_BYTES;
    }
    Put(Ring + 4, Bytes);
    {
        LONG Values[5] = { (LONG)Bytes, 0, 0, 0, 0 };
        QueueNotify(0, MtkHubNotifyList, Values);
    }
}

static void Notify(LONG Write);

static void Control(void)
{
    UCHAR F[MTK_HUB_CONTROL_MAX];
    UCHAR Type, Cmd, Len;
    for (unsigned W = 0; W < 16; ++W) Put(F + W * 4, MboxMem[W]);
    Type = F[1]; Cmd = F[2]; Len = F[3];
    CHECK(F[4] == MtkHubCrc8(F, 4) && Len <= 56 && Type < MTK_HUB_TYPE_LIMIT);
    Scp.Controls++;
    if (Scp.LogCount < 160) Scp.Log[Scp.LogCount++] = ((unsigned)Type << 8) | Cmd;
    memcpy(Scp.LastPayload, F + 8, 56);
    Scp.LastLength = Len;
    Scp.LastSeq = F[0]; Scp.LastType = Type; Scp.LastCmd = Cmd;
    if (Scp.DropAcks) { Scp.DropAcks--; Load(); return; }
    if (Scp.RefuseCommand == Cmd && (Scp.RefuseType < 0 || Scp.RefuseType == Type)) {
        QueueAck(F[0], Type, Cmd, Scp.RefuseStatus);
        return;
    }
    switch (Cmd) {
    case MtkHubShareMemory:
        for (unsigned I = 0; I < F[8] && I < 4; ++I) Scp.ShareBase[F[9 + I * 8]] = Get(F + 13 + I * 8);
        Scp.Shares++;
        break;
    case MtkHubEnable:
        CHECK(Len == 16);
        Scp.Enabled[Type] = TRUE;
        Scp.Period[Type] = Get(F + 8) | ((ULONGLONG)Get(F + 12) << 32);
        Scp.Latency[Type] = Get(F + 16) | ((ULONGLONG)Get(F + 20) << 32);
        break;
    case MtkHubFlush:
        CHECK(Len == 0 && Scp.Enabled[Type]);
        if (Scp.NotifyOnFlush) {
            Scp.NotifyOnFlush = FALSE;
            Notify((LONG)Scp.DataWrite);
        }
        break;
    case MtkHubDisable: Scp.Enabled[Type] = FALSE; break;
    case MtkHubConfig: memcpy(Scp.Config[Type], F + 8, Len); Scp.ConfigLength[Type] = Len; break;
    case MtkHubMaskNotify: Scp.Masked = TRUE; break;
    case MtkHubUnmaskNotify: Scp.Masked = FALSE; break;
    default: break;
    }
    if (Scp.StaleOnce) { Scp.StaleOnce = FALSE; QueueAck((UCHAR)(F[0] - 1), Type, Cmd, 0); }
    QueueAck(F[0], Type, Cmd, 0);
}

static void Doorbell(ULONG Bits)
{
    if (Bits & (1U << MTK_HUB_PIN_CONTROL)) Control();
    if (Bits & (1U << MTK_HUB_PIN_NOTIFY_OUT)) {
        UCHAR F[MTK_HUB_NOTIFY_BYTES];
        for (unsigned W = 0; W < 7; ++W) Put(F + W * 4, MboxMem[MTK_HUB_PIN_NOTIFY_OUT * 2 + W]);
        CHECK(F[4] == MtkHubCrc8(F, 4) && F[1] == 0);
        if (F[2] == MtkHubNotifyReady) { Scp.Readies++; if (!Scp.NoReady && Scp.Readies > Scp.DropReady) QueueNotify(0, MtkHubNotifyReady, NULL); }
        else if (F[2] == MtkHubNotifyList) AnswerList();
        else CHECK(0);
    }
}

/* One data item into the data ring and its DATA notification. */
static void Item(UCHAR Type, UCHAR Action, UCHAR Accuracy, LONGLONG Ts, LONG V0, LONG V1, LONG V2)
{
    UCHAR Raw[MTK_HUB_ITEM_BYTES];
    const ULONG Buffer = ((0x100000U - 16U) / 36U) * 36U;
    memset(Raw, 0, sizeof(Raw));
    Raw[0] = Type; Raw[1] = Action; Raw[2] = Accuracy;
    Put(Raw + 4, (ULONG)Ts); Put(Raw + 8, (ULONG)((ULONGLONG)Ts >> 32));
    Put(Raw + 12, (ULONG)V0); Put(Raw + 16, (ULONG)V1); Put(Raw + 20, (ULONG)V2);
    for (unsigned W = 0; W < 9; ++W) DataMem[(16U + Scp.DataWrite) / 4U + W] = Get(Raw + W * 4);
    Scp.DataWrite = (Scp.DataWrite + 36U) % Buffer;
}

static void Notify(LONG Write)
{
    LONG Values[5] = { Write, (LONG)(ULONG)Scp.ScpNs, (LONG)(ULONG)((ULONGLONG)Scp.ScpNs >> 32), 0, 0 };
    QueueNotify(0, MtkHubNotifyData, Values);
}

static void RunService(void)
{
    for (unsigned Round = 0; WorkEnqueued && Round < 8; ++Round) {
        WorkEnqueued = FALSE;
        SnsServiceWork(SERVICE_WORK);
    }
    CHECK(!WorkEnqueued);
}

static void Fire(void)
{
    (VOID)SnsIsr(INTR, 0);
    RunService();
}

static NTSTATUS EnterD0(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Previous)
{
    NTSTATUS Status = Pnp.EvtDeviceD0Entry(Device, Previous);
    if (NT_SUCCESS(Status)) Status = Pnp.EvtDeviceD0EntryPostInterruptsEnabled(Device, Previous);
    RunService();
    return Status;
}

// ---- WDF mocks ---------------------------------------------------------------

static ULONG *Region(PVOID Address, ULONG *Limit)
{
    ULONG_PTR A = (ULONG_PTR)Address;
    if (A >= (ULONG_PTR)CfgMem && A < (ULONG_PTR)CfgMem + sizeof(CfgMem)) { *Limit = sizeof(CfgMem); return CfgMem; }
    if (A >= (ULONG_PTR)MboxMem && A < (ULONG_PTR)MboxMem + sizeof(MboxMem)) { *Limit = sizeof(MboxMem); return MboxMem; }
    if (A >= (ULONG_PTR)DataMem && A < (ULONG_PTR)DataMem + sizeof(DataMem)) { *Limit = sizeof(DataMem); return DataMem; }
    if (A >= (ULONG_PTR)AuxMem && A < (ULONG_PTR)AuxMem + sizeof(AuxMem)) { *Limit = sizeof(AuxMem); return AuxMem; }
    return NULL;
}

static SIZE_T MockRead(PWDF_DRIVER_GLOBALS Gl, WDFDEVICE D, WDF_DEVICE_HWACCESS_TARGET_TYPE Type,
                       WDF_DEVICE_HWACCESS_TARGET_SIZE Size, PVOID Target, PVOID Buffer, ULONG Count)
{
    ULONG Limit, *Base = Region(Target, &Limit);
    (void)Gl;
    if (D != DEV || Type != WdfDeviceHwAccessTargetTypeRegister || Size != WdfDeviceHwAccessTargetSizeUlong ||
        Buffer || Count || !Base || ((ULONG_PTR)Target & 3) || (ULONG_PTR)Target + 4 > (ULONG_PTR)Base + Limit) {
        BadAccess++;
        return 0;
    }
    if (Target == &MboxMem[MTK_HUB_MBOX_CLR / 4]) return Scp.Pending;
    if (Target == &MboxMem[MTK_HUB_MBOX_SET / 4]) return Scp.Busy;
    return *(ULONG *)Target;
}

static VOID MockWrite(PWDF_DRIVER_GLOBALS Gl, WDFDEVICE D, WDF_DEVICE_HWACCESS_TARGET_TYPE Type,
                      WDF_DEVICE_HWACCESS_TARGET_SIZE Size, PVOID Target, ULONG_PTR Value, PVOID Buffer, ULONG Count)
{
    ULONG Limit, *Base = Region(Target, &Limit);
    (void)Gl;
    if (D != DEV || Type != WdfDeviceHwAccessTargetTypeRegister || Size != WdfDeviceHwAccessTargetSizeUlong ||
        Buffer || Count || !Base || ((ULONG_PTR)Target & 3) || (ULONG_PTR)Target + 4 > (ULONG_PTR)Base + Limit) {
        BadAccess++;
        return;
    }
    if (Target == &CfgMem[MTK_HUB_CFG_SPM_CLEAR / 4]) { CHECK(Value == 1); SpmClears++; return; }
    if (Target == &MboxMem[MTK_HUB_MBOX_SET / 4]) { CHECK(Depth == 1); Doorbell((ULONG)Value); return; }
    if (Target == &MboxMem[MTK_HUB_MBOX_CLR / 4]) { Scp.Pending &= ~(ULONG)Value; Load(); return; }
    *(ULONG *)Target = (ULONG)Value;
}

static PVOID MockContext(PWDF_DRIVER_GLOBALS Gl, WDFOBJECT O, PCWDF_OBJECT_CONTEXT_TYPE_INFO I)
{
    (void)Gl;
    if (O == (WDFOBJECT)DEV) { CHECK(I == WDF_GET_CONTEXT_TYPE_INFO(SNS_DEVICE)); return &DeviceContext; }
    if ((ULONG_PTR)O >= SENSOR_BASE && (ULONG_PTR)O < SENSOR_BASE + MtkWinSensorCount * 0x10U) {
        CHECK(I == WDF_GET_CONTEXT_TYPE_INFO(SNS_SENSOR_CONTEXT));
        return &SensorContexts[((ULONG_PTR)O - SENSOR_BASE) / 0x10U];
    }
    CHECK(0);
    return NULL;
}
static BOOLEAN MockTimerStart(PWDF_DRIVER_GLOBALS Gl, WDFTIMER Timer, LONGLONG Due)
{
    (void)Gl;
    CHECK(Timer == RETRY_TIMER && Depth == 1 && Due < 0 && DeviceContext.InD0);
    BOOLEAN Pending = RetryDue != 0;
    RetryDue = Due;
    return Pending;
}
static BOOLEAN MockTimerStop(PWDF_DRIVER_GLOBALS Gl, WDFTIMER Timer, BOOLEAN Wait)
{
    (void)Gl;
    CHECK(Timer == RETRY_TIMER);
    CHECK(Wait ? (!Depth && !DeviceContext.InD0) : (Depth == 1 && DeviceContext.InD0));
    BOOLEAN Pending = RetryDue != 0;
    RetryDue = 0;
    return Pending;
}
static NTSTATUS MockLock(PWDF_DRIVER_GLOBALS Gl, WDFWAITLOCK L, PLONGLONG T) { (void)Gl; CHECK(L == LOCK && !T && !Depth); Depth++; return STATUS_SUCCESS; }
static VOID MockUnlock(PWDF_DRIVER_GLOBALS Gl, WDFWAITLOCK L) { (void)Gl; CHECK(L == LOCK && Depth == 1); Depth--; }
static NTSTATUS MockLockCreate(PWDF_DRIVER_GLOBALS Gl, PWDF_OBJECT_ATTRIBUTES A, WDFWAITLOCK *L) { (void)Gl; (void)A; *L = LOCK; return STATUS_SUCCESS; }
static VOID MockPnp(PWDF_DRIVER_GLOBALS Gl, PWDFDEVICE_INIT Init, PWDF_PNPPOWER_EVENT_CALLBACKS P) { (void)Gl; (void)Init; memcpy(&Pnp, P, sizeof(Pnp)); }
static VOID MockPowerPolicy(PWDF_DRIVER_GLOBALS Gl, PWDFDEVICE_INIT Init, PWDF_POWER_POLICY_EVENT_CALLBACKS Config)
{
    (void)Gl; (void)Init;
    PowerPolicy = *Config;
}
static NTSTATUS MockAssignIdle(PWDF_DRIVER_GLOBALS Gl, WDFDEVICE D, PWDF_DEVICE_POWER_POLICY_IDLE_SETTINGS S)
{
    (void)Gl;
    CHECK(D == DEV && S->IdleCaps == IdleCanWakeFromS0 && S->DxState == PowerDeviceD3 &&
          S->ExcludeD3Cold == WdfTrue);
    CHECK(S->Enabled == WdfTrue || S->Enabled == WdfFalse);
    IdleAssigned = S->Enabled == WdfTrue;
    ++IdleAssignments;
    return STATUS_SUCCESS;
}
static NTSTATUS MockStopIdle(PWDF_DRIVER_GLOBALS Gl, WDFDEVICE D, BOOLEAN Wait, PVOID Tag, LONG Line, PCCH File)
{
    (void)Gl; (void)Tag; (void)Line; (void)File;
    CHECK(D == DEV && IdleAssigned);
    if (Wait) {
        CHECK(!Depth);
        if (!DeviceContext.InD0 && !NT_SUCCESS(EnterD0(DEV, WdfPowerDeviceD3)))
            return STATUS_DEVICE_NOT_READY;
    }
    ++IdleReferences;
    return STATUS_SUCCESS;
}
static VOID MockResumeIdle(PWDF_DRIVER_GLOBALS Gl, WDFDEVICE D, PVOID Tag, LONG Line, PCCH File)
{
    (void)Gl; (void)Tag; (void)Line; (void)File;
    CHECK(D == DEV && !Depth && IdleReferences);
    if (IdleReferences) --IdleReferences;
}
static NTSTATUS MockWorkCreate(PWDF_DRIVER_GLOBALS Gl, PWDF_WORKITEM_CONFIG Config,
    PWDF_OBJECT_ATTRIBUTES Attributes, WDFWORKITEM *Work)
{
    (void)Gl;
    CHECK(Config->EvtWorkItemFunc == SnsServiceWork && !Config->AutomaticSerialization && Attributes->ParentObject == DEV);
    *Work = SERVICE_WORK;
    return STATUS_SUCCESS;
}
static WDFOBJECT MockWorkParent(PWDF_DRIVER_GLOBALS Gl, WDFWORKITEM Work)
{
    (void)Gl;
    CHECK(Work == SERVICE_WORK);
    return (WDFOBJECT)DEV;
}
static VOID MockWorkEnqueue(PWDF_DRIVER_GLOBALS Gl, WDFWORKITEM Work)
{
    (void)Gl;
    CHECK(Work == SERVICE_WORK && Depth == 1 && !WorkEnqueued);
    WorkEnqueued = TRUE;
}
static VOID MockWorkFlush(PWDF_DRIVER_GLOBALS Gl, WDFWORKITEM Work)
{
    (void)Gl;
    CHECK(Work == SERVICE_WORK && !Depth && !DeviceContext.ServiceReady);
    RunService();
    CHECK(!DeviceContext.ServiceQueued);
}
static NTSTATUS MockDeviceCreate(PWDF_DRIVER_GLOBALS Gl, PWDFDEVICE_INIT *Init, PWDF_OBJECT_ATTRIBUTES A, WDFDEVICE *D)
{
    (void)Gl; (void)Init;
    CHECK(A->ContextTypeInfo == WDF_GET_CONTEXT_TYPE_INFO(SNS_DEVICE));
    memset(&DeviceContext, 0xA5, sizeof(DeviceContext));
    *D = DEV;
    return STATUS_SUCCESS;
}
static ULONG MockResCount(PWDF_DRIVER_GLOBALS Gl, WDFCMRESLIST L) { (void)Gl; CHECK(L == TRANSLATED); return ResCount; }
static PCM_PARTIAL_RESOURCE_DESCRIPTOR MockResGet(PWDF_DRIVER_GLOBALS Gl, WDFCMRESLIST L, ULONG I)
{
    (void)Gl;
    if (I >= ResCount) return NULL;
    return L == RAW ? &RawRes[I] : &Res[I];
}
static NTSTATUS MockMap(PWDF_DRIVER_GLOBALS Gl, WDFDEVICE D, PHYSICAL_ADDRESS P, SIZE_T Bytes, MEMORY_CACHING_TYPE C, PVOID *Out)
{
    (void)Gl;
    CHECK(D == DEV && C == MmNonCached);
    if (P.QuadPart == CFG_PHYS && Bytes == 0x1000) *Out = CfgMem;
    else if (P.QuadPart == MBOX_PHYS && Bytes == 0x110) *Out = MboxMem;
    else if (P.QuadPart == DATA_PHYS && Bytes == 0x100000) *Out = DataMem;
    else if (P.QuadPart == AUX_PHYS && Bytes == 0x13200) *Out = AuxMem;
    else { CHECK(0); return STATUS_INVALID_PARAMETER; }
    return STATUS_SUCCESS;
}
static VOID MockUnmap(PWDF_DRIVER_GLOBALS Gl, WDFDEVICE D, PVOID Base, SIZE_T Bytes) { (void)Gl; (void)Base; (void)Bytes; CHECK(D == DEV); Unmaps++; }
static NTSTATUS MockInterrupt(PWDF_DRIVER_GLOBALS Gl, WDFDEVICE D, PWDF_INTERRUPT_CONFIG C, PWDF_OBJECT_ATTRIBUTES A, WDFINTERRUPT *I)
{
    (void)Gl; (void)A;
    CHECK(D == DEV && C->PassiveHandling && C->EvtInterruptIsr == SnsIsr && C->InterruptTranslated == &Res[4] && C->InterruptRaw == &RawRes[4]);
    CHECK(C->CanWakeDevice == IdleAssigned);
    CanWake = C->CanWakeDevice;
    ++InterruptCreates;
    *I = INTR;
    return STATUS_SUCCESS;
}
static WDFDEVICE MockInterruptDevice(PWDF_DRIVER_GLOBALS Gl, WDFINTERRUPT I) { (void)Gl; CHECK(I == INTR); return DEV; }
static NTSTATUS MockOpenKey(PWDF_DRIVER_GLOBALS Gl, WDFDEVICE D, ULONG Type, ACCESS_MASK Access, PWDF_OBJECT_ATTRIBUTES A, WDFKEY *K)
{
    (void)Gl; (void)A;
    CHECK(D == DEV && Type == (PLUGPLAY_REGKEY_DEVICE | WDF_REGKEY_DEVICE_SUBKEY) && Access == (KEY_READ | KEY_SET_VALUE));
    *K = KEY;
    return STATUS_SUCCESS;
}
static int CalName(PCUNICODE_STRING N)
{
    if (N->Length != 10 || N->Buffer[0] != L'C' || N->Buffer[1] != L'a' || N->Buffer[2] != L'l') return -1;
    return (N->Buffer[3] - L'0') * 10 + (N->Buffer[4] - L'0');
}
static NTSTATUS MockAssign(PWDF_DRIVER_GLOBALS Gl, WDFKEY K, PCUNICODE_STRING N, ULONG Type, ULONG Length, PVOID Value)
{
    int Cal = CalName(N);
    (void)Gl;
    CHECK(K == KEY && Type == REG_BINARY);
    if (Cal > 0 && Cal < MTK_HUB_TYPE_LIMIT && Length <= SNS_CAL_MAX) { memcpy(CalStore[Cal], Value, Length); CalBytes[Cal] = Length; return STATUS_SUCCESS; }
    CHECK(N->Length == 28 && N->Buffer[0] == L'M' && N->Buffer[13] == L'g' && Length == MTK_SENSORS_DIAG_BYTES);
    memcpy(DiagStore, Value, Length);
    DiagWrites++;
    return STATUS_SUCCESS;
}
static NTSTATUS MockQuery(PWDF_DRIVER_GLOBALS Gl, WDFKEY K, PCUNICODE_STRING N, ULONG Length, PVOID Value, PULONG Queried, PULONG Type)
{
    int Cal = CalName(N);
    (void)Gl;
    CHECK(K == KEY && Cal > 0 && Cal < MTK_HUB_TYPE_LIMIT);
    if (Cal <= 0 || Cal >= MTK_HUB_TYPE_LIMIT || !CalBytes[Cal]) return STATUS_OBJECT_NAME_NOT_FOUND;
    if (Length < CalBytes[Cal]) return STATUS_BUFFER_OVERFLOW;
    memcpy(Value, CalStore[Cal], CalBytes[Cal]);
    *Queried = CalBytes[Cal];
    *Type = REG_BINARY;
    return STATUS_SUCCESS;
}
static HANDLE MockHandle(PWDF_DRIVER_GLOBALS Gl, WDFKEY K) { (void)Gl; CHECK(K == KEY); return HKEY_FAKE; }
static VOID MockClose(PWDF_DRIVER_GLOBALS Gl, WDFKEY K) { (void)Gl; CHECK(K == KEY); Closes++; }

// ---- SensorsCx mocks ---------------------------------------------------------

static NTSTATUS CxInitConfig(PSENSORSCX_DRIVER_GLOBALS Gl, PWDFDEVICE_INIT Init, PWDF_OBJECT_ATTRIBUTES A, ULONG Flags)
{
    (void)Gl; (void)Init;
    CHECK(Flags == 0 && A->ContextTypeInfo == WDF_GET_CONTEXT_TYPE_INFO(SNS_DEVICE));
    return STATUS_SUCCESS;
}
static NTSTATUS CxInitialize(PSENSORSCX_DRIVER_GLOBALS Gl, WDFDEVICE D, PSENSOR_CONTROLLER_CONFIG C)
{
    (void)Gl;
    CHECK(D == DEV && C->Size == sizeof(*C));
    memcpy(&Controller, C, sizeof(Controller));
    return STATUS_SUCCESS;
}
static NTSTATUS CxCreate(PSENSORSCX_DRIVER_GLOBALS Gl, WDFDEVICE D, PWDF_OBJECT_ATTRIBUTES A, SENSOROBJECT *S)
{
    (void)Gl;
    CHECK(D == DEV && A->ContextTypeInfo == WDF_GET_CONTEXT_TYPE_INFO(SNS_SENSOR_CONTEXT) && SensorCount < MtkWinSensorCount);
    if (SensorCount >= MtkWinSensorCount || SensorCount + 1 == CreateFailAt) return STATUS_INSUFFICIENT_RESOURCES;
    SensorCount++;
    *S = (SENSOROBJECT)(ULONG_PTR)(SENSOR_BASE + (SensorCount - 1U) * 0x10U);
    return STATUS_SUCCESS;
}
static VOID MockDeleteSensor(PWDF_DRIVER_GLOBALS Globals, WDFOBJECT Object)
{
    unsigned Index = (unsigned)(((ULONG_PTR)Object - SENSOR_BASE) / 0x10U);
    (void)Globals;
    CHECK(Index < MtkWinSensorCount && Index + 1 == SensorCount && !Objects[Index]);
    if (Index >= MtkWinSensorCount || Index + 1 != SensorCount) return;
    memset(&SensorContexts[Index], 0, sizeof(SensorContexts[Index]));
    SensorCount--;
    DeletedSensorCount++;
}

static NTSTATUS CxSensorInit(PSENSORSCX_DRIVER_GLOBALS Gl, SENSOROBJECT S, PSENSOR_CONFIG C)
{
    unsigned Index = (unsigned)(((ULONG_PTR)S - SENSOR_BASE) / 0x10U);
    (void)Gl;
    CHECK(C->Size == sizeof(*C) && C->pEnumerationList && Index < MtkWinSensorCount);
    if (Index >= MtkWinSensorCount || Index + 1 == InitFailAt) return STATUS_INSUFFICIENT_RESOURCES;
    Objects[Index] = S;
    EnumCount[Index] = C->pEnumerationList->Count;
    CHECK(SnsKeyEqual(&C->pEnumerationList->List[0].Key, &DEVPKEY_Sensor_Type) && C->pEnumerationList->List[0].Value.vt == VT_CLSID);
    CreatedType[Index] = *C->pEnumerationList->List[0].Value.puuid;
    for (ULONG Property = 0; Property < EnumCount[Index]; ++Property)
        CHECK(!SnsKeyEqual(&C->pEnumerationList->List[Property].Key, &PKEY_Sensor_WakeCapable));
    if (SnsGuidEqual(&CreatedType[Index], &GUID_SensorType_Custom)) {
        BOOLEAN FoundName = FALSE, FoundSubType = FALSE;
        CHECK(EnumCount[Index] == 8);
        for (ULONG Property = 0; Property < EnumCount[Index]; ++Property) {
            const SENSOR_VALUE_PAIR *Pair = &C->pEnumerationList->List[Property];
            if (SnsKeyEqual(&Pair->Key, &DEVPKEY_Sensor_Name)) {
                CHECK(Pair->Value.vt == VT_LPWSTR && Pair->Value.pwszVal && Pair->Value.pwszVal[0]);
                FoundName = TRUE;
            }
            if (SnsKeyEqual(&Pair->Key, &DEVPKEY_Sensor_VendorDefinedSubType)) {
                CHECK(Pair->Value.vt == VT_CLSID && Pair->Value.puuid);
                FoundSubType = TRUE;
            }
        }
        CHECK(FoundName && FoundSubType);
    }
    return STATUS_SUCCESS;
}
static VOID CxDataReady(PSENSORSCX_DRIVER_GLOBALS Gl, SENSOROBJECT S, PSENSOR_COLLECTION_LIST Data)
{
    unsigned Index = (unsigned)(((ULONG_PTR)S - SENSOR_BASE) / 0x10U);
    (void)Gl;
    /* DataReady must run outside the driver lock. */
    CHECK(Depth == 0 && Index < MtkWinSensorCount && Data->Count <= SNS_MAX_DATA);
    if (Index >= MtkWinSensorCount) return;
    Reports[Index]++;
    if (CaptureBatch && SensorContexts[Index].Kind == MtkWinAccelerometer) {
        const FILETIME *Stamp = &Data->List[0].Value.filetime;
        CHECK(BatchCount < ARRAYSIZE(BatchStamps));
        if (BatchCount < ARRAYSIZE(BatchStamps)) {
            BatchStamps[BatchCount] = (ULONGLONG)Stamp->dwHighDateTime << 32 | Stamp->dwLowDateTime;
            BatchX[BatchCount++] = Data->List[1].Value.fltVal;
        }
    }
    memcpy(&LastData[Index], Data, SNS_LIST_BYTES(Data->Count));
}

// ---- Helpers -----------------------------------------------------------------

static SENSOROBJECT Object(MTK_WIN_SENSOR Kind) { return DeviceContext.Sensors[Kind].Object; }
static unsigned Slot(MTK_WIN_SENSOR Kind) { return (unsigned)(((ULONG_PTR)Object(Kind) - SENSOR_BASE) / 0x10U); }
static const SENSOR_COLLECTION_LIST *Last(MTK_WIN_SENSOR Kind) { return &LastData[Slot(Kind)].List; }
static float Value(MTK_WIN_SENSOR Kind, unsigned Index) { return Last(Kind)->List[Index].Value.fltVal; }
static unsigned Logged(unsigned Entry) { unsigned N = 0; for (unsigned I = 0; I < Scp.LogCount; ++I) N += Scp.Log[I] == Entry; return N; }
static MTK_SENSORS_DIAG *Diag(void) { return (MTK_SENSORS_DIAG *)DiagStore; }

static void Memory(ULONG I, LONGLONG Start, ULONG Length)
{
    Res[I].Type = RawRes[I].Type = CmResourceTypeMemory;
    Res[I].u.Memory.Start.QuadPart = RawRes[I].u.Memory.Start.QuadPart = Start;
    Res[I].u.Memory.Length = RawRes[I].u.Memory.Length = Length;
}

static void Fresh(void)
{
    memset(&Scp, 0, sizeof(Scp));
    Scp.RefuseCommand = Scp.RefuseType = -1;
    Scp.ScpNs = 5000000000LL;
    memset(CfgMem, 0, sizeof(CfgMem)); memset(MboxMem, 0, sizeof(MboxMem));
    memset(AuxMem, 0x5A, sizeof(AuxMem)); memset(DataMem, 0x5A, sizeof(DataMem));
    memset(SensorContexts, 0, sizeof(SensorContexts)); memset(Reports, 0, sizeof(Reports));
    memset(DiagStore, 0, sizeof(DiagStore)); memset(Objects, 0, sizeof(Objects));
    SensorCount = CreateFailAt = InitFailAt = DeletedSensorCount = BatchCount = 0;
    CaptureBatch = FALSE;
    InterruptCreates = IdleAssignments = IdleReferences = 0;
    IdleAssigned = CanWake = WorkEnqueued = FALSE;
    Depth = Unmaps = Flushes = Closes = SpmClears = BadAccess = 0;
    DiagWrites = 0;
    Tick = 1000;
    memset(Res, 0, sizeof(Res)); memset(RawRes, 0, sizeof(RawRes));
    Memory(0, CFG_PHYS, 0x1000); Memory(1, MBOX_PHYS, 0x110); Memory(2, DATA_PHYS, 0x100000); Memory(3, AUX_PHYS, 0x13200);
    Res[4].Type = RawRes[4].Type = CmResourceTypeInterrupt;
    RawRes[4].ShareDisposition = CmResourceShareDeviceExclusive;
    Res[4].ShareDisposition = CmResourceShareDriverExclusive;
    RawRes[4].u.Interrupt.Vector = Res[4].u.Interrupt.Vector = SNS_MBOX_GSIV;
    ResCount = 5;
    CHECK(NT_SUCCESS(SnsDeviceAdd((WDFDRIVER)(ULONG_PTR)0x800, (PWDFDEVICE_INIT)(ULONG_PTR)0x900)));
    CHECK(DeviceContext.Device == DEV && DeviceContext.Lock == LOCK && !DeviceContext.HubUp);
}

static NTSTATUS Prepare(void) { return SnsPrepareHardware(DEV, RAW, TRANSLATED); }

// ---- Tests -------------------------------------------------------------------

static void BringUpTest(void)
{
    /* A stored accelerometer calibration is restored, proximity gets defaults. */
    memset(CalBytes, 0, sizeof(CalBytes));
    for (unsigned I = 0; I < 24; ++I) CalStore[1][I] = (UCHAR)(0x10 + I);
    CalBytes[1] = 24;
    Fresh();
    CHECK(Pnp.EvtDevicePrepareHardware == SnsPrepareHardware && Pnp.EvtDeviceD0Entry == SnsD0Entry &&
          Pnp.EvtDeviceD0EntryPostInterruptsEnabled == SnsD0Ready && Pnp.EvtDeviceD0Exit == SnsD0Exit);
    CHECK(Controller.EvtSensorStart == SnsStart && Controller.EvtSensorStop == SnsStop && Controller.EvtSensorSetDataThresholds == SnsSetThresholds &&
          Controller.EvtSensorGetDataFieldProperties == SnsGetFieldProperties && Controller.DriverIsPowerPolicyOwner == WdfTrue);
    CHECK(Controller.EvtSensorEnableWake == SnsEnableWake && Controller.EvtSensorDisableWake == SnsDisableWake);
    CHECK(PowerPolicy.EvtDeviceArmWakeFromS0 == SnsArmWake && PowerPolicy.EvtDeviceDisarmWakeFromS0 == SnsDisarmWake &&
          PowerPolicy.EvtDeviceWakeFromS0Triggered == SnsWakeTriggered && !PowerPolicy.EvtDeviceArmWakeFromSx);
    CHECK(Prepare() == STATUS_SUCCESS);
    CHECK(DeviceContext.HubUp && DeviceContext.Running && Depth == 0 && BadAccess == 0);
    /* Stock order: READY, SHARE_MEMORY x2, TIMESYNC, LIST, CONFIG. */
    CHECK(Scp.Readies == 1 && Scp.ListRequests == 1 && Scp.LogCount == 5);
    CHECK(Scp.Log[0] == MtkHubShareMemory && Scp.Log[1] == MtkHubShareMemory && Scp.Log[2] == MtkHubTimeSync);
    CHECK(Scp.Log[3] == (0x100U | MtkHubConfig) && Scp.Log[4] == (0x800U | MtkHubConfig));
    CHECK(Scp.ConfigLength[1] == 24 && Scp.Config[1][0] == 0x10 && Scp.Config[1][23] == 0x27);
    CHECK(Scp.ConfigLength[8] == 8 && Get(Scp.Config[8]) == 6200 && Get(Scp.Config[8] + 4) == 5800);
    CHECK(Scp.ShareBase[0] == (ULONG)DATA_PHYS && Scp.ShareBase[1] == (ULONG)AUX_PHYS && Scp.ShareBase[2] == (ULONG)AUX_PHYS + 0x10000 &&
          Scp.ShareBase[3] == (ULONG)AUX_PHYS + 0x11000 && Scp.ShareBase[4] == (ULONG)AUX_PHYS + 0x13000 &&
          Scp.ShareBase[5] == (ULONG)AUX_PHYS + 0x13100 && Scp.Shares == 2);
    /* Ring headers {rp, wp, buffer, item} as stock lays them out. */
    CHECK(DataMem[0] == 0 && DataMem[1] == 0 && DataMem[2] == 1048536 && DataMem[3] == 36);
    CHECK(AuxMem[2] == ((0x10000U - 16U) / 76U) * 76U && AuxMem[3] == 76);
    CHECK(AuxMem[0x10000 / 4 + 2] == 4080 && AuxMem[0x10000 / 4 + 3] == 40 && AuxMem[0x10000 / 4] == 29U * 40U);
    CHECK(AuxMem[0x11000 / 4 + 2] == 8080 && AuxMem[0x13000 / 4 + 2] == 192 && AuxMem[0x13100 / 4 + 3] == 64);
    /* Every listed type with a Windows sensor, nothing else. */
    CHECK(SensorCount == MtkWinSensorCount && DeviceContext.Diag.CreatedMask == (1U << MtkWinSensorCount) - 1U);
    CHECK(SnsGuidEqual(&CreatedType[Slot(MtkWinAccelerometer)], &GUID_SensorType_Accelerometer3D) &&
          SnsGuidEqual(&CreatedType[Slot(MtkWinAmbientLight)], &GUID_SensorType_AmbientLight) &&
          SnsGuidEqual(&CreatedType[Slot(MtkWinRelativeOrientation)], &GUID_SensorType_RelativeOrientation));
    CHECK(EnumCount[Slot(MtkWinAccelerometer)] == 7 && EnumCount[Slot(MtkWinAmbientLight)] == 7 &&
          EnumCount[Slot(MtkWinProximity)] == 7 && EnumCount[Slot(MtkWinGyrometer)] == 6);
    CHECK(DeviceContext.Sensors[MtkWinAccelerometer].Model[0] == L'q' && DeviceContext.Sensors[MtkWinMagnetometer].Manufacturer[0] == L'q');
    CHECK(DeviceContext.Sensors[MtkWinAmbientLight].Model[8] == L'a' &&
          DeviceContext.Sensors[MtkWinProximity].Model[8] == L'p');
    /* Diagnostic record: magic, layout, last stage, list and flushed writes. */
    CHECK(Diag()->Magic == MTK_SENSORS_DIAG_MAGIC && Diag()->Version == MTK_SENSORS_DIAG_VERSION && Diag()->Bytes == MTK_SENSORS_DIAG_BYTES);
    CHECK(Diag()->Stage == MtkSnsStageSensors && Diag()->FailedStage == 0 && Diag()->ListCount == 29);
    CHECK(Diag()->ListMask[0] == ((1U << 1) | (1U << 2) | (1U << 3) | (1U << 4) | (1U << 5) | (1U << 8) | (1U << 9) | (1U << 10) |
                                  (1U << 11) | (1U << 14) | (1U << 16) | (1U << 17) | (1U << 18) | (1U << 22) | (1U << 23) | (1U << 15) | (1U << 19) | (1U << 20) | (1U << MtkHubDeviceOrientation) |
                                  (1U << 6) | (1U << 24) | (1U << 25) | (1U << 29) | (1U << 30)) &&
          Diag()->ListMask[1] == ((1U << 3) | (1U << 4) | (1U << 23) | (1U << 24) | (1U << 25)));
    CHECK(Diag()->DataPhys == (uint64_t)DATA_PHYS && Diag()->AuxPhys == (uint64_t)AUX_PHYS && Flushes >= 8);
    CHECK(EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS && Scp.LogCount == 5);
}

static void PropertyTest(void)
{
    union { SENSOR_COLLECTION_LIST List; SENSOR_PROPERTY_LIST Keys; UCHAR Bytes[SNS_LIST_BYTES(8)]; } Buffer;
    PSENSOR_COLLECTION_LIST L = &Buffer.List;
    PSENSOR_PROPERTY_LIST K = &Buffer.Keys;
    ULONG Size = 0;
    CHECK(SnsGetProperties(Object(MtkWinAccelerometer), NULL, &Size) == STATUS_SUCCESS && Size == SNS_LIST_BYTES(7));
    L->AllocatedSizeInBytes = SNS_LIST_BYTES(6);
    CHECK(SnsGetProperties(Object(MtkWinAccelerometer), L, &Size) == STATUS_INSUFFICIENT_RESOURCES);
    L->AllocatedSizeInBytes = sizeof(Buffer);
    CHECK(SnsGetProperties(Object(MtkWinAccelerometer), L, &Size) == STATUS_SUCCESS && L->Count == 7);
    CHECK(SnsKeyEqual(&L->List[1].Key, &PKEY_Sensor_State) && L->List[1].Value.ulVal == SensorState_Idle);
    CHECK(L->List[2].Value.ulVal == 5 && L->List[3].Value.ulVal == SNS_LIST_BYTES(4));
    CHECK(SnsGetProperties(Object(MtkWinOrientation), L, &Size) == STATUS_SUCCESS && L->Count == 5 && L->List[4].Value.boolVal == VARIANT_TRUE);
    CHECK(SnsGetProperties(Object(MtkWinGeomagneticOrientation), L, &Size) == STATUS_SUCCESS && L->List[4].Value.boolVal == VARIANT_FALSE);
    K->AllocatedSizeInBytes = sizeof(Buffer);
    CHECK(SnsGetFields(Object(MtkWinMagnetometer), K, &Size) == STATUS_SUCCESS && K->Count == 5 &&
          SnsKeyEqual(&K->List[0], &PKEY_SensorData_Timestamp) && SnsKeyEqual(&K->List[4], &PKEY_SensorData_MagnetometerAccuracy));
    K->AllocatedSizeInBytes = SNS_KEYS_BYTES(2);
    CHECK(SnsGetFields(Object(MtkWinMagnetometer), K, &Size) == STATUS_INSUFFICIENT_RESOURCES && Size == SNS_KEYS_BYTES(5));
    L->AllocatedSizeInBytes = sizeof(Buffer);
    CHECK(SnsGetFieldProperties(Object(MtkWinAccelerometer), &PKEY_SensorData_AccelerationY_Gs, L, &Size) == STATUS_SUCCESS && L->Count == 3);
    CHECK(Near(L->List[1].Value.fltVal, -4.0f) && Near(L->List[2].Value.fltVal, 4.0f) && L->List[0].Value.fltVal > 0.0f);
    CHECK(SnsGetFieldProperties(Object(MtkWinGyrometer), &PKEY_SensorData_AngularVelocityZ_DegreesPerSecond, L, &Size) == STATUS_SUCCESS &&
          Near(L->List[2].Value.fltVal, 2000.0f));
    CHECK(SnsGetFieldProperties(Object(MtkWinAmbientLight), &PKEY_SensorData_LightLevel_Lux, L, &Size) == STATUS_SUCCESS &&
          L->List[1].Value.fltVal == 0.0f && Near(L->List[2].Value.fltVal, 65535.0f));
    CHECK(SnsGetFieldProperties(Object(MtkWinAccelerometer), &PKEY_SensorData_Timestamp, L, &Size) == STATUS_NOT_SUPPORTED);
    CHECK(SnsGetFieldProperties(Object(MtkWinProximity), &PKEY_SensorData_ProximityDetection, L, &Size) == STATUS_NOT_SUPPORTED);
    CHECK(SnsGetFieldProperties(Object(MtkWinBarometer), &PKEY_SensorData_AtmosphericPressure_Bars, L, &Size) == STATUS_SUCCESS &&
          L->List[1].Value.fltVal == 0.0f && Near(L->List[2].Value.fltVal, 1.57286f));
    CHECK(SnsGetFieldProperties(Object(MtkWinHinge), &PKEY_SensorData_HingeAngle, L, &Size) == STATUS_SUCCESS &&
          L->List[1].Value.fltVal == 0.0f && Near(L->List[2].Value.fltVal, 360.0f));
    CHECK(SnsGetThresholds(Object(MtkWinHinge), L, &Size) == STATUS_SUCCESS && L->Count == 1 &&
          SnsKeyEqual(&L->List[0].Key, &PKEY_SensorData_HingeAngle) && Near(L->List[0].Value.fltVal, 10.0f));
    /* Thresholds: defaults, replacement, rejection. */
    CHECK(SnsGetThresholds(Object(MtkWinAmbientLight), L, &Size) == STATUS_SUCCESS && L->Count == 2 &&
          SnsKeyEqual(&L->List[1].Key, &PKEY_SensorData_LightLevel_Lux_Threshold_AbsoluteDifference));
    CHECK(SnsGetThresholds(Object(MtkWinProximity), L, &Size) == STATUS_SUCCESS && L->Count == 0);
    L->Count = 1;
    L->List[0].Key = PKEY_SensorData_AccelerationZ_Gs; L->List[0].Value.vt = VT_R4; L->List[0].Value.fltVal = 0.5f;
    CHECK(SnsSetThresholds(Object(MtkWinAccelerometer), L) == STATUS_SUCCESS && DeviceContext.Sensors[0].Report.Threshold[2] == 0.5f &&
          Near(DeviceContext.Sensors[0].Report.Threshold[0], 0.1f));
    L->List[0].Value.fltVal = -1.0f;
    CHECK(SnsSetThresholds(Object(MtkWinAccelerometer), L) == STATUS_INVALID_PARAMETER && DeviceContext.Sensors[0].Report.Threshold[2] == 0.5f);
    L->List[0].Key = PKEY_SensorData_LightLevel_Lux; L->List[0].Value.fltVal = 0.1f;
    CHECK(SnsSetThresholds(Object(MtkWinAccelerometer), L) == STATUS_INVALID_PARAMETER);
    L->List[0].Key = PKEY_SensorData_PedometerStepCount; L->List[0].Value.vt = VT_UI4; L->List[0].Value.ulVal = 3;
    CHECK(SnsSetThresholds(Object(MtkWinPedometer), L) == STATUS_SUCCESS && DeviceContext.Sensors[MtkWinPedometer].Report.Threshold[0] == 3.0f);
    CHECK(SnsSetThresholds(Object(MtkWinAccelerometer), L) == STATUS_INVALID_PARAMETER);
    L->List[0].Key = PKEY_SensorData_AccelerationZ_Gs; L->List[0].Value.vt = VT_R4; L->List[0].Value.fltVal = 0.1f;
    CHECK(SnsSetThresholds(Object(MtkWinAccelerometer), L) == STATUS_SUCCESS);
    L->List[0].Key = PKEY_SensorData_PedometerStepCount; L->List[0].Value.vt = VT_UI4; L->List[0].Value.ulVal = 1;
    CHECK(SnsSetThresholds(Object(MtkWinPedometer), L) == STATUS_SUCCESS);
    L->AllocatedSizeInBytes = 4;
    CHECK(SnsSetThresholds(Object(MtkWinPedometer), L) == STATUS_INVALID_PARAMETER);
}

static void DataTest(void)
{
    ULONG Ms = 0;
    LONGLONG Arrival;
    unsigned Acc = Slot(MtkWinAccelerometer);
    union { SENSOR_COLLECTION_LIST List; UCHAR Bytes[SNS_LIST_BYTES(8)]; } Buffer;
    PSENSOR_COLLECTION_LIST L = &Buffer.List;
    ULONG Size;
    Scp.LogCount = 0;
    /* Start: ENABLE at the default 100 ms with no batching. */
    CHECK(SnsStart(Object(MtkWinAccelerometer)) == STATUS_SUCCESS && Scp.Enabled[1] && Scp.Period[1] == 100000000ULL);
    CHECK(Get(Scp.LastPayload + 8) == 0 && Get(Scp.LastPayload + 12) == 0 && Scp.LastLength == 16);
    L->AllocatedSizeInBytes = sizeof(Buffer);
    CHECK(SnsGetProperties(Object(MtkWinAccelerometer), L, &Size) == STATUS_SUCCESS && L->List[1].Value.ulVal == SensorState_Active);
    /* Android (1, 2, 9.807) m/s^2 -> Windows (ay, -ax, -az) / g. */
    Item(1, MtkHubActionData, 3, Scp.ScpNs - 3000000, 1000, 2000, 9807);
    Notify((LONG)Scp.DataWrite);
    Arrival = (LONGLONG)(0x01DB000000000000ULL + Tick * 10000ULL);
    Fire();
    CHECK(Reports[Acc] == 1 && Last(MtkWinAccelerometer)->Count == 4);
    CHECK(Near(Value(MtkWinAccelerometer, 1), 2.0f / G) && Near(Value(MtkWinAccelerometer, 2), -1.0f / G) && Near(Value(MtkWinAccelerometer, 3), -9.807f / G));
    {
        const FILETIME *T = &Last(MtkWinAccelerometer)->List[0].Value.filetime;
        LONGLONG Stamp = (LONGLONG)(((ULONGLONG)T->dwHighDateTime << 32) | T->dwLowDateTime);
        CHECK(Last(MtkWinAccelerometer)->List[0].Value.vt == VT_FILETIME && Stamp == Arrival - 30000);
    }
    CHECK(DataMem[0] == Scp.DataWrite && SpmClears >= 1 && Scp.Pending == 0);
    /* Below the change sensitivity: dropped; above after the interval: reported. */
    Scp.ScpNs += 200000000; Tick += 200;
    Item(1, MtkHubActionData, 3, Scp.ScpNs, 1000, 2100, 9807);
    Notify((LONG)Scp.DataWrite); Fire();
    CHECK(Reports[Acc] == 1);
    Item(1, MtkHubActionData, 3, Scp.ScpNs + 1000, 1000, 9807, 0);
    Item(4, MtkHubActionData, 3, Scp.ScpNs + 1000, 1000, 0, 0); /* gyroscope not started */
    Notify((LONG)Scp.DataWrite); Fire();
    CHECK(Reports[Acc] == 2 && Near(Value(MtkWinAccelerometer, 1), 1.0f) && Reports[Slot(MtkWinGyrometer)] == 0);
    /* Interval: clamped to the minimum and pushed to the hub while started. */
    CHECK(SnsSetInterval(Object(MtkWinAccelerometer), 1) == STATUS_SUCCESS && Scp.Period[1] == MtkReportHubPeriodNs(MtkWinAccelerometer, 5));
    CHECK(SnsGetInterval(Object(MtkWinAccelerometer), &Ms) == STATUS_SUCCESS && Ms == 5);
    CHECK(SnsSetInterval(Object(MtkWinAccelerometer), 100) == STATUS_SUCCESS && Scp.Period[1] == 100000000ULL);

    /* Gyroscope: deg/s, (-wy, wx, wz). */
    CHECK(SnsStart(Object(MtkWinGyrometer)) == STATUS_SUCCESS);
    Scp.ScpNs += 10000000;
    Item(4, MtkHubActionData, 3, Scp.ScpNs, 1000, 0, -500);
    Notify((LONG)Scp.DataWrite); Fire();
    CHECK(Reports[Slot(MtkWinGyrometer)] == 1 && Near(Value(MtkWinGyrometer, 1), 0.0f) &&
          Near(Value(MtkWinGyrometer, 2), 57.29578f) && Near(Value(MtkWinGyrometer, 3), -28.64789f));
    /* Magnetometer: uT and accuracy. */
    CHECK(SnsStart(Object(MtkWinMagnetometer)) == STATUS_SUCCESS);
    Item(2, MtkHubActionData, 2, Scp.ScpNs, 0, 3000, -1000);
    Notify((LONG)Scp.DataWrite); Fire();
    CHECK(Near(Value(MtkWinMagnetometer, 1), -30.0f) && Near(Value(MtkWinMagnetometer, 2), 0.0f) && Near(Value(MtkWinMagnetometer, 3), -10.0f) &&
          Last(MtkWinMagnetometer)->List[4].Value.ulVal == MTK_WIN_MAG_APPROXIMATE);
    /* Light. */
    CHECK(SnsStart(Object(MtkWinAmbientLight)) == STATUS_SUCCESS);
    Item(5, MtkHubActionData, 3, Scp.ScpNs, 250, 0, 0);
    Notify((LONG)Scp.DataWrite); Fire();
    CHECK(Near(Value(MtkWinAmbientLight, 1), 250.0f) && Last(MtkWinAmbientLight)->List[1].Value.vt == VT_R4);
    {
        unsigned Als = Slot(MtkWinAmbientLight);
        unsigned Before = Reports[Als];
        Scp.ScpNs += 1100000000LL;
        Item(5, MtkHubActionData, 3, Scp.ScpNs, -1, 0, 0);
        Notify((LONG)Scp.DataWrite); Fire();
        CHECK(Reports[Als] == Before && Near(Value(MtkWinAmbientLight, 1), 250.0f));
        Item(5, MtkHubActionData, 3, Scp.ScpNs + 1, 0, 0, 0);
        Notify((LONG)Scp.DataWrite); Fire();
        CHECK(Reports[Als] == Before + 1 && Near(Value(MtkWinAmbientLight, 1), 0.0f));
    }
    /* Proximity: only the stock near/far state, independent of the raw count. */
    CHECK(SnsStart(Object(MtkWinProximity)) == STATUS_SUCCESS);
    Item(8, MtkHubActionData, 3, Scp.ScpNs, 0, 6400, 0);
    Item(8, MtkHubActionData, 3, Scp.ScpNs + 1, 0, 6800, 0);
    Notify((LONG)Scp.DataWrite); Fire();
    CHECK(Reports[Slot(MtkWinProximity)] == 1 && Last(MtkWinProximity)->Count == 2 &&
          Last(MtkWinProximity)->List[1].Value.boolVal == VARIANT_TRUE);
    Item(8, MtkHubActionData, 3, Scp.ScpNs + 2, -1, 0, 0);
    Item(8, MtkHubActionData, 3, Scp.ScpNs + 3, 5, 0, 0);
    Notify((LONG)Scp.DataWrite); Fire();
    CHECK(Reports[Slot(MtkWinProximity)] == 1);
    Item(8, MtkHubActionData, 3, Scp.ScpNs + 4, 1, 100, 0);
    Notify((LONG)Scp.DataWrite); Fire();
    CHECK(Reports[Slot(MtkWinProximity)] == 2 && Last(MtkWinProximity)->List[1].Value.boolVal == VARIANT_FALSE);
    /* Orientation: identity rotation vector -> Windows frame quaternion. */
    CHECK(SnsStart(Object(MtkWinOrientation)) == STATUS_SUCCESS && SnsStart(Object(MtkWinRelativeOrientation)) == STATUS_SUCCESS);
    Item(11, MtkHubActionData, 3, Scp.ScpNs, 0, 0, 0);
    Item(15, MtkHubActionData, 0, Scp.ScpNs, 0, 0, 0);
    Notify((LONG)Scp.DataWrite); Fire();
    CHECK(Near(Value(MtkWinOrientation, 1), 0.0f) && Near(Value(MtkWinOrientation, 3), -0.7071068f) &&
          Near(Value(MtkWinOrientation, 4), 0.7071068f) && Last(MtkWinOrientation)->List[5].Value.ulVal == MTK_WIN_MAG_HIGH);
    CHECK(Last(MtkWinRelativeOrientation)->Count == 5 && Near(Value(MtkWinRelativeOrientation, 4), 0.7071068f));
    /* Pedometer: count, accumulated time, reset when the hub counter drops. */
    CHECK(SnsStart(Object(MtkWinPedometer)) == STATUS_SUCCESS);
    Item(19, MtkHubActionData, 3, Scp.ScpNs, 100, 0, 0);
    Notify((LONG)Scp.DataWrite); Fire();
    CHECK(Last(MtkWinPedometer)->List[3].Value.ulVal == 100 && Last(MtkWinPedometer)->List[1].Value.boolVal == VARIANT_FALSE &&
          Last(MtkWinPedometer)->List[2].Value.ulVal == PedometerStepType_Unknown);
    Scp.ScpNs += 10000000000LL;
    Item(19, MtkHubActionData, 3, Scp.ScpNs, 120, 0, 0);
    Notify((LONG)Scp.DataWrite); Fire();
    CHECK(Last(MtkWinPedometer)->List[3].Value.ulVal == 120 && Last(MtkWinPedometer)->List[4].Value.hVal.QuadPart == 10000);
    /* A corrupt sample or delayed older ring entry must not look like
     * a reset and must leave the duration and count intact. */
    {
        unsigned Before = Reports[Slot(MtkWinPedometer)];
        Item(19, MtkHubActionData, 3, Scp.ScpNs + 1, -1, 0, 0);
        Item(19, MtkHubActionData, 3, -1, 1, 0, 0);
        Item(19, MtkHubActionData, 3, Scp.ScpNs - 1000000, 109, 0, 0);
        Notify((LONG)Scp.DataWrite); Fire();
        CHECK(Reports[Slot(MtkWinPedometer)] == Before);
        CHECK(DeviceContext.Sensors[MtkWinPedometer].StepLast == 120 &&
              DeviceContext.Sensors[MtkWinPedometer].StepDurationMs == 10000);
    }
    Scp.ScpNs += 1000000;
    Item(19, MtkHubActionData, 3, Scp.ScpNs, 5, 0, 0);
    Notify((LONG)Scp.DataWrite); Fire();
    CHECK(Last(MtkWinPedometer)->List[1].Value.boolVal == VARIANT_TRUE && Last(MtkWinPedometer)->List[4].Value.hVal.QuadPart == 0);
    /* A new session can legitimately have an earlier time base. */
    CHECK(SnsStop(Object(MtkWinPedometer)) == STATUS_SUCCESS);
    CHECK(SnsStart(Object(MtkWinPedometer)) == STATUS_SUCCESS);
    Item(19, MtkHubActionData, 3, 1000, 0, 0, 0);
    Notify((LONG)Scp.DataWrite); Fire();
    CHECK(Last(MtkWinPedometer)->List[1].Value.boolVal == VARIANT_TRUE &&
          Last(MtkWinPedometer)->List[3].Value.ulVal == 0);
    /* Stopped sensors get no samples and the hub sensor is disabled. */
    CHECK(SnsStop(Object(MtkWinGyrometer)) == STATUS_SUCCESS && !Scp.Enabled[4] && Logged(0x400U | MtkHubDisable) == 1);
    Item(4, MtkHubActionData, 3, Scp.ScpNs, 0, 0, 1000);
    Notify((LONG)Scp.DataWrite); Fire();
    CHECK(Reports[Slot(MtkWinGyrometer)] == 1);
    /* More due samples than one queue: all of them reach SensorsCx. */
    {
        unsigned Before = Reports[Acc];
        for (unsigned I = 0; I < 40; ++I) {
            Scp.ScpNs += 110000000;
            Item(1, MtkHubActionData, 3, Scp.ScpNs, (LONG)(I & 1) * 5000, 0, 0);
        }
        Notify((LONG)Scp.DataWrite); Fire();
        CHECK(Reports[Acc] == Before + 40 && DataMem[0] == Scp.DataWrite);
    }
    CHECK(Depth == 0 && BadAccess == 0 && Diag()->Reports >= 16);
}

static void SimpleOrientationTest(void)
{
    const ULONG PanelOrientation[] = {
        SimpleDeviceOrientation_Rotated270DegreesCounterclockwise,
        SimpleDeviceOrientation_NotRotated,
        SimpleDeviceOrientation_Rotated90DegreesCounterclockwise,
        SimpleDeviceOrientation_Rotated180DegreesCounterclockwise,
    };
    const unsigned Index = Slot(MtkWinSimpleOrientation);
    const SENSOROBJECT Sensor = Object(MtkWinSimpleOrientation);
    const SENSOR_COLLECTION_LIST *Description = &DeviceContext.Sensors[MtkWinSimpleOrientation].Enumeration.List;
    CHECK(SnsGuidEqual(&CreatedType[Index], &GUID_SensorType_SimpleDeviceOrientation));
    CHECK(Description->Count == 7 && SnsKeyEqual(&Description->List[6].Key, &DEVPKEY_Sensor_IsPrimary) &&
          Description->List[6].Value.boolVal == VARIANT_TRUE);
    CHECK(SnsStart(Sensor) == STATUS_SUCCESS && Scp.Enabled[MtkHubDeviceOrientation] &&
          Scp.Period[MtkHubDeviceOrientation] == 120000000ULL);
    for (unsigned Quadrant = 0; Quadrant < sizeof(PanelOrientation) / sizeof(PanelOrientation[0]); ++Quadrant) {
        Item(MtkHubDeviceOrientation, MtkHubActionData, 0, Scp.ScpNs, (LONG)Quadrant, 0, 0);
        Item(MtkHubDeviceOrientation, MtkHubActionData, 0, Scp.ScpNs, (LONG)Quadrant, 0, 0);
        Notify((LONG)Scp.DataWrite); Fire();
        const SENSOR_COLLECTION_LIST *Data = Last(MtkWinSimpleOrientation);
        CHECK(Reports[Index] == Quadrant + 1 && Data->Count == 2);
        CHECK(SnsKeyEqual(&Data->List[0].Key, &PKEY_SensorData_Timestamp) && Data->List[0].Value.vt == VT_FILETIME);
        CHECK(SnsKeyEqual(&Data->List[1].Key, &PKEY_SensorData_SimpleDeviceOrientation) &&
              Data->List[1].Value.vt == VT_UI4 && Data->List[1].Value.ulVal == PanelOrientation[Quadrant]);
    }
    Item(MtkHubDeviceOrientation, MtkHubActionData, 0, Scp.ScpNs, -1, 0, 0);
    Item(MtkHubDeviceOrientation, MtkHubActionData, 0, Scp.ScpNs, 4, 0, 0);
    Notify((LONG)Scp.DataWrite); Fire();
    CHECK(Reports[Index] == 4);
    CHECK(SnsStop(Sensor) == STATUS_SUCCESS && !Scp.Enabled[MtkHubDeviceOrientation]);
}

static void NoDeviceOrientationTest(void)
{
    Fresh();
    Scp.NoDeviceOrientation = TRUE;
    CHECK(Prepare() == STATUS_SUCCESS && SensorCount == MtkWinSensorCount - 1);
    CHECK(Object(MtkWinAccelerometer) != NULL && Object(MtkWinSimpleOrientation) == NULL);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS);
}

static void PowerTest(void)
{
    /* Calibration items update the blob; D0Exit stores it. */
    Item(1, MtkHubActionBias, 3, Scp.ScpNs, 1, 2, 3);
    Notify((LONG)Scp.DataWrite); Fire();
    CHECK(DeviceContext.CalDirty && DeviceContext.Cal[1][0] == 1 && DeviceContext.Cal[1][4] == 2 && DeviceContext.Cal[1][12] == 0x1C);
    Scp.LogCount = 0;
    CHECK(SnsD0Exit(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS);
    CHECK(Scp.Masked && !Scp.Enabled[1] && !Scp.Enabled[5] && Logged(MtkHubMaskNotify) == 1 && Scp.Log[Scp.LogCount - 1] == MtkHubMaskNotify);
    CHECK(CalBytes[1] == 24 && CalStore[1][0] == 1 && CalStore[1][8] == 3 && CalStore[1][12] == 0x1C && CalBytes[8] == 8 && !DeviceContext.CalDirty);
    CHECK(Diag()->Stage == MtkSnsStageDx && DeviceContext.Diag.EnabledMask == 0);
    Scp.LogCount = 0;
    CHECK(EnterD0(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS);
    CHECK(Scp.Log[0] == MtkHubUnmaskNotify && !Scp.Masked && Scp.Enabled[1] && Scp.Enabled[5] && Scp.Enabled[8] && !Scp.Enabled[4]);
    CHECK(Diag()->Stage == MtkSnsStageD0 && Diag()->D0Entries == 2 && Diag()->D0Exits == 1);
    /* The SCP restarted: shared memory, time, calibration and enables again. */
    Scp.LogCount = 0;
    memset(Scp.Enabled, 0, sizeof(Scp.Enabled));
    Scp.DataWrite = 0;
    QueueNotify(0, MtkHubNotifyReady, NULL);
    Fire();
    CHECK(Scp.Log[0] == MtkHubShareMemory && Scp.Log[1] == MtkHubShareMemory && Scp.Log[2] == MtkHubTimeSync &&
          Logged(0x100U | MtkHubConfig) == 1 && Scp.Enabled[1] && Scp.Enabled[11] && DeviceContext.Diag.Readies == 1 && DataMem[0] == 0);
    /* A sample after the restart starts from the new ring. */
    {
        unsigned Before = Reports[Slot(MtkWinAmbientLight)];
        Scp.ScpNs += 2000000000LL;
        Item(5, MtkHubActionData, 3, Scp.ScpNs, 900, 0, 0);
        Notify((LONG)Scp.DataWrite); Fire();
        CHECK(Reports[Slot(MtkWinAmbientLight)] == Before + 1 && Near(Value(MtkWinAmbientLight, 1), 900.0f));
    }
}

static void RobustnessTest(void)
{
    unsigned Before = Reports[Slot(MtkWinAccelerometer)];
    /* An impossible write position resynchronises without reporting. */
    Notify(37);
    Fire();
    CHECK(DeviceContext.Diag.RingCorrupt == 1 && Reports[Slot(MtkWinAccelerometer)] == Before && !DeviceContext.Events[MtkHubPayloadData].Pending);
    /* A foreign pin and an undecodable item are cleared and counted. */
    Scp.Pending |= 1U << MTK_HUB_PIN_SPEAKER_IN;
    Item(0, MtkHubActionData, 0, Scp.ScpNs, 0, 0, 0);
    Notify((LONG)Scp.DataWrite); Fire();
    CHECK(!(Scp.Pending & (1U << MTK_HUB_PIN_SPEAKER_IN)) && DeviceContext.Diag.ItemsSkipped == 1 && DeviceContext.Diag.OtherDropped >= 1);
    /* GSIV 502 is a level line with no enable mask: a pin outside the
     * receive table is cleared and claimed, and an idle mailbox is not. */
    {
        uint32_t Dropped = DeviceContext.Diag.OtherDropped;
        unsigned Clears = SpmClears;
        Scp.Pending |= (1U << 5) | (1U << 31);
        CHECK(SnsIsr(INTR, 0) && !Scp.Pending && DeviceContext.Diag.OtherDropped == Dropped + 1 && SpmClears == Clears + 1);
        RunService();
        CHECK(!SnsIsr(INTR, 0) && DeviceContext.Diag.OtherDropped == Dropped + 1 && SpmClears == Clears + 1);
    }
    /* A stale acknowledgement is ignored, the matching one completes. */
    Scp.StaleOnce = TRUE;
    CHECK(SnsSetInterval(Object(MtkWinAccelerometer), 50) == STATUS_SUCCESS && Scp.Period[1] == 50000000ULL);
    /* Firmware refusal is reported and recorded. */
    Scp.RefuseCommand = MtkHubEnable; Scp.RefuseStatus = -22;
    CHECK(SnsStart(Object(MtkWinGyrometer)) == STATUS_DEVICE_PROTOCOL_ERROR && !DeviceContext.Sensors[MtkWinGyrometer].Started &&
          DeviceContext.Diag.LastFirmwareStatus == -22 && DeviceContext.Diag.Refused == 1);
    Scp.RefuseCommand = -1;
    /* Lost acknowledgements: four attempts of 100 ms, each with a new sequence. */
    {
        ULONGLONG Start = Tick;
        unsigned Controls = Scp.Controls;
        Scp.DropAcks = 4;
        CHECK(SnsStart(Object(MtkWinGyrometer)) == STATUS_IO_TIMEOUT && Scp.Controls == Controls + 4 &&
              Tick - Start >= 400 && Tick - Start < 450 && DeviceContext.Diag.AckTimeouts == 4);
    }
    /* A busy mailbox is not overwritten. */
    {
        unsigned Controls = Scp.Controls;
        Scp.Busy = 1U << MTK_HUB_PIN_CONTROL;
        CHECK(SnsStart(Object(MtkWinGyrometer)) == STATUS_IO_TIMEOUT && Scp.Controls == Controls);
        Scp.Busy = 0;
    }
    /* Release: everything enabled is disabled, calibration kept, key closed. */
    Scp.LogCount = 0;
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS);
    for (unsigned Type = 0; Type < MTK_HUB_TYPE_LIMIT; ++Type) CHECK(!Scp.Enabled[Type]);
    CHECK(Unmaps == 4 && Closes == 1 && Diag()->Stage == MtkSnsStageReleased && !DeviceContext.HubUp && Depth == 0 && BadAccess == 0);
}

static void FailureTest(void)
{
    ULONGLONG Start;
    /* Lost requests are retried without extending the total deadline. */
    for (unsigned Lost = 1; Lost <= 2; ++Lost) {
        Fresh();
        Scp.DropReady = Lost;
        Start = Tick;
        CHECK(Prepare() == STATUS_SUCCESS && Scp.Readies == Lost + 1 && SensorCount == MtkWinSensorCount);
        CHECK(Tick - Start >= (Lost == 1 ? 500U : 1500U) && Tick - Start < 5000);
        CHECK(Scp.Shares == 2 && !Diag()->FailedStage);
        CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS);
    }
    Fresh();
    Scp.Busy = 1U << MTK_HUB_PIN_NOTIFY_OUT;
    Start = Tick;
    CHECK(Prepare() == STATUS_SUCCESS && DeviceContext.StartupPending && !Scp.Readies && !Scp.Controls);
    CHECK(Diag()->FailedStatus == STATUS_DEVICE_BUSY && !Unmaps);
    CHECK(Tick - Start >= 5000 && Tick - Start < 5100);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS && Unmaps == 4);
    /* A buffered READY from before Prepare cannot start a new transport session. */
    Fresh();
    Scp.NoReady = TRUE;
    QueueNotify(0, MtkHubNotifyReady, NULL);
    Start = Tick;
    CHECK(Prepare() == STATUS_SUCCESS && Tick - Start >= 5000 && Tick - Start < 5100);
    CHECK(Scp.Readies == 3);
    CHECK(Diag()->FailedStage == MtkSnsStageReady && Diag()->FailedStatus == STATUS_DEVICE_NOT_READY && Diag()->ReadyWaitMs >= 5000);
    CHECK(!Unmaps && !SensorCount && !Scp.Controls && !DeviceContext.HubUp && DeviceContext.StartupPending);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS && Unmaps == 4);
    /* Firmware refuses SHARE_MEMORY. */
    Fresh();
    Scp.RefuseCommand = MtkHubShareMemory; Scp.RefuseStatus = -5;
    CHECK(Prepare() == STATUS_DEVICE_PROTOCOL_ERROR && Diag()->FailedStage == MtkSnsStageShare && SensorCount == 0);
    /* Every acknowledgement lost. */
    Fresh();
    Scp.DropAcks = 100;
    CHECK(Prepare() == STATUS_SUCCESS && DeviceContext.StartupPending && !SensorCount &&
          Diag()->FailedStage == MtkSnsStageShare && Diag()->AckTimeouts >= 4);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS && Unmaps == 4);
    /* A list without usable entries must leave the hub active with zero sensors. */
    Fresh();
    Scp.EmptyList = TRUE;
    CHECK(Prepare() == STATUS_SUCCESS && DeviceContext.StartupPending &&
          Scp.ListRequests == 3 && Diag()->FailedStage == MtkSnsStageList && !SensorCount);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS && Unmaps == 4);
    /* Resource layout problems are refused before any mailbox access. */
    Fresh();
    ResCount = 4;
    CHECK(Prepare() == STATUS_DEVICE_CONFIGURATION_ERROR && Scp.Readies == 0 && Diag()->FailedStage == MtkSnsStageResources);
    Fresh();
    Memory(2, DATA_PHYS, 0x80000);
    CHECK(Prepare() == STATUS_DEVICE_CONFIGURATION_ERROR && Scp.Readies == 0);
    Fresh();
    Memory(0, CFG_PHYS + 0x10, 0x1000);
    CHECK(Prepare() == STATUS_DEVICE_CONFIGURATION_ERROR && Scp.Readies == 0);
    Fresh();
    Memory(3, AUX_PHYS + 2, 0x13200);
    CHECK(Prepare() == STATUS_DEVICE_CONFIGURATION_ERROR && Scp.Readies == 0);
    Fresh();
    Memory(3, 0xFFFF0000LL, 0x13200);
    CHECK(Prepare() == STATUS_DEVICE_CONFIGURATION_ERROR && Scp.Readies == 0);
    /* SensorsCx refuses a sensor. */
    Fresh();
    CreateFailAt = 3;
    CHECK(Prepare() == STATUS_INSUFFICIENT_RESOURCES && Diag()->FailedStage == MtkSnsStageSensors && !DeviceContext.HubUp);
    /* A sensor that exists while the hub is not up refuses to start. */
    CHECK(Objects[0] && SnsStart(Objects[0]) == STATUS_DEVICE_NOT_READY && Scp.Controls == Scp.LogCount);
    CHECK(Depth == 0 && BadAccess == 0);
}

/* A running hub in D0 with the accelerometer and the light sensor started. */
static void Running(void)
{
    Fresh();
    CHECK(Prepare() == STATUS_SUCCESS && EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    CHECK(SnsStart(Object(MtkWinAccelerometer)) == STATUS_SUCCESS && SnsStart(Object(MtkWinAmbientLight)) == STATUS_SUCCESS);
    CHECK(Scp.Enabled[MtkHubAccelerometer] && Scp.Enabled[MtkHubLight] && !DeviceContext.Masked);
}

static void ReadyAgain(void)
{
    Scp.LogCount = 0;
    memset(Scp.Enabled, 0, sizeof(Scp.Enabled));
    Scp.DataWrite = 0;
    QueueNotify(0, MtkHubNotifyReady, NULL);
    Fire();
}

/* Corrupt, stale and foreign acknowledgements arriving back to back do not
 * stretch a control past its four 100 ms attempts. */
static void AckFloodTest(void)
{
    ULONGLONG Start;
    unsigned Controls;
    Running();
    Controls = Scp.Controls;
    Scp.DropAcks = SNS_ACK_ATTEMPTS;
    Scp.Flood = 1000;
    Start = Tick;
    CHECK(SnsStart(Object(MtkWinGyrometer)) == STATUS_IO_TIMEOUT && Scp.Controls == Controls + SNS_ACK_ATTEMPTS);
    CHECK(Tick - Start >= SNS_ACK_ATTEMPTS * SNS_ACK_MS && Tick - Start < SNS_ACK_ATTEMPTS * SNS_ACK_MS + 50 && Scp.Flood > 0);
    CHECK(DeviceContext.Diag.AckTimeouts == SNS_ACK_ATTEMPTS && !DeviceContext.Sensors[MtkWinGyrometer].Started);
    /* Once the stream stops, the next control completes. */
    Scp.Flood = 0;
    Scp.Pending &= ~(1U << MTK_HUB_PIN_ACK);
    CHECK(SnsStart(Object(MtkWinGyrometer)) == STATUS_SUCCESS && Scp.Enabled[MtkHubGyroscope]);
    CHECK(Depth == 0 && BadAccess == 0);
}

/* D0 entry: a refused unmask leaves the hub masked and nothing enabled; the
 * next D0 entry unmasks and enables. */
static void D0UnmaskRefusedTest(void)
{
    SNS_SENSOR *Acc = &DeviceContext.Sensors[MtkWinAccelerometer], *Light = &DeviceContext.Sensors[MtkWinAmbientLight];
    Running();
    CHECK(SnsD0Exit(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS && Scp.Masked && !Acc->Enabled);
    Scp.LogCount = 0;
    Scp.RefuseCommand = MtkHubUnmaskNotify; Scp.RefuseStatus = -16;
    CHECK(EnterD0(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS);
    CHECK(DeviceContext.Masked && Scp.Masked && Scp.LogCount == 1 && Scp.Log[0] == MtkHubUnmaskNotify);
    CHECK(Acc->Started && !Acc->Enabled && Light->Started && !Light->Enabled && DeviceContext.Diag.EnabledMask == 0);
    CHECK(Diag()->Stage == MtkSnsStageD0 && Diag()->StageStatus == STATUS_DEVICE_PROTOCOL_ERROR);
    /* No enable while the unmask is still owed. */
    CHECK(SnsSetInterval(Object(MtkWinAccelerometer), 50) == STATUS_SUCCESS && Scp.LogCount == 1);
    Scp.RefuseCommand = -1;
    CHECK(SnsD0Exit(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS);
    Scp.LogCount = 0;
    CHECK(EnterD0(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS && Scp.Log[0] == MtkHubUnmaskNotify);
    CHECK(!DeviceContext.Masked && !Scp.Masked && Acc->Enabled && Light->Enabled && Scp.Period[MtkHubAccelerometer] == 50000000ULL &&
          Scp.Enabled[MtkHubLight] && Diag()->Stage == MtkSnsStageD0 && Diag()->StageStatus == STATUS_SUCCESS);
    CHECK(Depth == 0 && BadAccess == 0);
}

/* D0 entry: a lost unmask acknowledgement leaves the hub masked; the next
 * SCP restart sends the unmask that is still owed and enables. */
static void D0UnmaskTimeoutTest(void)
{
    SNS_SENSOR *Acc = &DeviceContext.Sensors[MtkWinAccelerometer], *Light = &DeviceContext.Sensors[MtkWinAmbientLight];
    Running();
    CHECK(SnsD0Exit(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS);
    Scp.LogCount = 0;
    Scp.DropAcks = SNS_ACK_ATTEMPTS;
    CHECK(EnterD0(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS && Logged(MtkHubUnmaskNotify) == SNS_ACK_ATTEMPTS);
    CHECK(DeviceContext.Masked && Scp.Masked && Logged(0x100U | MtkHubEnable) == 0 && !Acc->Enabled && !Light->Enabled);
    CHECK(Diag()->Stage == MtkSnsStageD0 && Diag()->StageStatus == STATUS_IO_TIMEOUT);
    ReadyAgain();
    CHECK(Logged(MtkHubShareMemory) == 2 && Logged(MtkHubTimeSync) == 1 && Logged(MtkHubUnmaskNotify) == 1);
    CHECK(!DeviceContext.Masked && !Scp.Masked && Acc->Enabled && Light->Enabled && Scp.Enabled[MtkHubAccelerometer] &&
          Scp.Enabled[MtkHubLight] && Diag()->Stage == MtkSnsStageD0 && Diag()->StageStatus == STATUS_SUCCESS);
    CHECK(Depth == 0 && BadAccess == 0);
}

/* D0 entry: a refused enable is recorded and only that sensor stays
 * disabled; the next D0 entry enables it. */
static void D0EnableRefusedTest(void)
{
    SNS_SENSOR *Acc = &DeviceContext.Sensors[MtkWinAccelerometer], *Light = &DeviceContext.Sensors[MtkWinAmbientLight];
    Running();
    CHECK(SnsD0Exit(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS);
    Scp.RefuseCommand = MtkHubEnable; Scp.RefuseType = MtkHubLight; Scp.RefuseStatus = -22;
    CHECK(EnterD0(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS && !DeviceContext.Masked && !Scp.Masked);
    CHECK(Acc->Enabled && Scp.Enabled[MtkHubAccelerometer] && Light->Started && !Light->Enabled && !Scp.Enabled[MtkHubLight]);
    CHECK(DeviceContext.Diag.EnabledMask == SnsBit(MtkWinAccelerometer) && Diag()->StageStatus == STATUS_DEVICE_PROTOCOL_ERROR);
    Scp.RefuseCommand = Scp.RefuseType = -1;
    CHECK(SnsD0Exit(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS && EnterD0(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS);
    CHECK(Acc->Enabled && Light->Enabled && Scp.Enabled[MtkHubLight] && Diag()->StageStatus == STATUS_SUCCESS);
    CHECK(Depth == 0 && BadAccess == 0);
}

/* SCP restart: a refused SHARE_MEMORY leaves nothing claiming to be enabled
 * and is retried at the next D0 entry, after which samples flow again. */
static void RestartShareFailureTest(void)
{
    SNS_SENSOR *Acc = &DeviceContext.Sensors[MtkWinAccelerometer], *Light = &DeviceContext.Sensors[MtkWinAmbientLight];
    Running();
    Scp.RefuseCommand = MtkHubShareMemory; Scp.RefuseStatus = -5;
    ReadyAgain();
    CHECK(Logged(MtkHubShareMemory) == 1 && Logged(0x100U | MtkHubEnable) == 0);
    CHECK(Acc->Started && !Acc->Enabled && Light->Started && !Light->Enabled && DeviceContext.Diag.EnabledMask == 0);
    CHECK(Diag()->Stage == MtkSnsStageShare && Diag()->StageStatus == STATUS_DEVICE_PROTOCOL_ERROR);
    Scp.RefuseCommand = -1;
    CHECK(SnsD0Exit(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS);
    Scp.LogCount = 0;
    CHECK(EnterD0(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS);
    CHECK(Logged(MtkHubShareMemory) == 2 && Logged(MtkHubTimeSync) == 1 && Logged(MtkHubUnmaskNotify) == 1 && !DeviceContext.Masked);
    CHECK(Acc->Enabled && Light->Enabled && Scp.Enabled[MtkHubAccelerometer] && Scp.Enabled[MtkHubLight] &&
          Diag()->Stage == MtkSnsStageD0 && Diag()->StageStatus == STATUS_SUCCESS);
    {
        unsigned Before = Reports[Slot(MtkWinAmbientLight)];
        Scp.ScpNs += 2000000000LL;
        Item(5, MtkHubActionData, 3, Scp.ScpNs, 900, 0, 0);
        Notify((LONG)Scp.DataWrite); Fire();
        CHECK(Reports[Slot(MtkWinAmbientLight)] == Before + 1 && Near(Value(MtkWinAmbientLight, 1), 900.0f));
    }
    CHECK(Depth == 0 && BadAccess == 0);
}

/* SCP restart: a refused enable is recorded and retried at the next restart. */
static void RestartEnableRefusedTest(void)
{
    SNS_SENSOR *Acc = &DeviceContext.Sensors[MtkWinAccelerometer], *Light = &DeviceContext.Sensors[MtkWinAmbientLight];
    Running();
    Scp.RefuseCommand = MtkHubEnable; Scp.RefuseType = MtkHubAccelerometer; Scp.RefuseStatus = -22;
    ReadyAgain();
    CHECK(Logged(MtkHubShareMemory) == 2 && Light->Enabled && Scp.Enabled[MtkHubLight] && Acc->Started && !Acc->Enabled &&
          !Scp.Enabled[MtkHubAccelerometer]);
    CHECK(DeviceContext.Diag.EnabledMask == SnsBit(MtkWinAmbientLight) && Diag()->Stage == MtkSnsStageD0 &&
          Diag()->StageStatus == STATUS_DEVICE_PROTOCOL_ERROR);
    Scp.RefuseCommand = Scp.RefuseType = -1;
    ReadyAgain();
    CHECK(Acc->Enabled && Light->Enabled && Scp.Enabled[MtkHubAccelerometer] && Diag()->StageStatus == STATUS_SUCCESS);
    CHECK(Depth == 0 && BadAccess == 0);
}

static void RetryAfter(ULONG Ms)
{
    CHECK(RetryDue == WDF_REL_TIMEOUT_IN_MS(Ms));
    Tick += Ms;
    RetryDue = 0;
    SnsRetry(RETRY_TIMER);
    RunService();
}

static void DelayedStartupTest(void)
{
    Fresh();
    RawRes[4].Flags = CM_RESOURCE_INTERRUPT_WAKE_HINT;
    Scp.NoReady = TRUE;
    CHECK(Prepare() == STATUS_SUCCESS && !SensorCount && !RetryDue && !IdleReferences);
    CHECK(EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS && IdleReferences == 1);
    CHECK(DeviceContext.StartupPending && DeviceContext.ServiceReady && !DeviceContext.HubUp);
    Scp.NoReady = FALSE;
    RetryAfter(250);
    CHECK(DeviceContext.HubUp && !DeviceContext.StartupPending && !IdleReferences && !RetryDue);
    CHECK(SensorCount == MtkWinSensorCount && Object(MtkWinAccelerometer) && Object(MtkWinMagnetometer));
    CHECK(SnsStart(Object(MtkWinAccelerometer)) == STATUS_SUCCESS && IdleReferences == 1);
    Item(MtkHubAccelerometer, MtkHubActionData, 3, Scp.ScpNs, 1000, 0, 0);
    Notify((LONG)Scp.DataWrite);
    Fire();
    CHECK(Reports[Slot(MtkWinAccelerometer)] == 1);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS && !IdleReferences && Unmaps == 4);

    /* All scheduled attempts have failed. A later READY can still recover. */
    Fresh();
    RawRes[4].Flags = CM_RESOURCE_INTERRUPT_WAKE_HINT;
    Scp.EmptyList = TRUE;
    CHECK(Prepare() == STATUS_SUCCESS && DeviceContext.StartupPending && !SensorCount);
    CHECK(EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS && IdleReferences == 1);
    RetryAfter(250);
    RetryAfter(1000);
    RetryAfter(5000);
    RetryAfter(15000);
    CHECK(!RetryDue && !IdleReferences && !SensorCount && DeviceContext.StartupPending);
    Scp.EmptyList = FALSE;
    Scp.NoReady = TRUE;
    unsigned RequestsBeforeReady = Scp.Readies;
    ReadyAgain();
    CHECK(DeviceContext.HubUp && !DeviceContext.StartupPending && !IdleReferences && !RetryDue);
    CHECK(Scp.Readies == RequestsBeforeReady && Logged(MtkHubShareMemory) == 2 && Logged(MtkHubTimeSync) == 1);
    CHECK(Object(MtkWinAmbientLight) && SensorCount == MtkWinSensorCount);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS && Unmaps == 4);

    /* The retry timer can consume a READY still pending on the mailbox. */
    Fresh();
    Scp.NoReady = TRUE;
    CHECK(Prepare() == STATUS_SUCCESS && EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    RequestsBeforeReady = Scp.Readies;
    QueueNotify(0, MtkHubNotifyReady, NULL);
    RetryAfter(250);
    CHECK(DeviceContext.HubUp && SensorCount == MtkWinSensorCount && !RetryDue);
    CHECK(Scp.Readies == RequestsBeforeReady && Logged(MtkHubShareMemory) == 2);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS);

    /* An accepted READY still requires the normal share acknowledgement. */
    Fresh();
    Scp.NoReady = TRUE;
    CHECK(Prepare() == STATUS_SUCCESS && EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    RequestsBeforeReady = Scp.Readies;
    Scp.RefuseCommand = MtkHubShareMemory;
    Scp.RefuseStatus = -5;
    QueueNotify(0, MtkHubNotifyReady, NULL);
    RetryAfter(250);
    CHECK(!DeviceContext.HubUp && !SensorCount && !RetryDue && Scp.Readies == RequestsBeforeReady);
    CHECK(Diag()->Stage == MtkSnsStageShare && Diag()->StageStatus == STATUS_DEVICE_PROTOCOL_ERROR);
    CHECK(Diag()->FailedStage == MtkSnsStageReady && Diag()->LastFirmwareStatus == -5);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS);

    /* Release cancels an initial retry and drops the temporary idle reference. */
    Fresh();
    RawRes[4].Flags = CM_RESOURCE_INTERRUPT_WAKE_HINT;
    Scp.NoReady = TRUE;
    CHECK(Prepare() == STATUS_SUCCESS && EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    CHECK(IdleReferences == 1 && RetryDue);
    unsigned Requests = Scp.Readies;
    CHECK(SnsD0Exit(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS && !RetryDue && !IdleReferences);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS && Unmaps == 4);
    SnsRetry(RETRY_TIMER);
    CHECK(!RetryDue && !SensorCount && Scp.Readies == Requests && !DeviceContext.StartupPending);
}

static void LateDiscoveryTest(void)
{
    /* A valid but incomplete cold list, then device orientation arrives
     * without another READY. Keep the existing light stream running. */
    Fresh();
    Scp.NoDeviceOrientation = TRUE;
    CHECK(Prepare() == STATUS_SUCCESS && SensorCount == MtkWinSensorCount - 1);
    CHECK(EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    CHECK(SnsStart(Object(MtkWinAmbientLight)) == STATUS_SUCCESS);
    Scp.LogCount = 0;
    CHECK(RetryDue == WDF_REL_TIMEOUT_IN_MS(250));
    RetryAfter(250);
    Fire();
    CHECK(!Object(MtkWinSimpleOrientation) && Scp.Enabled[5]);
    Scp.NoDeviceOrientation = FALSE;
    RetryAfter(1000);
    Fire();
    CHECK(SensorCount == MtkWinSensorCount && Object(MtkWinSimpleOrientation) != NULL);
    CHECK(!RetryDue && !DeviceContext.RefreshPending && !Scp.Enabled[MtkHubDeviceOrientation]);
    CHECK(Scp.Enabled[5] && !Logged((5U << 8) | MtkHubEnable));
    CHECK(SnsStart(Object(MtkWinSimpleOrientation)) == STATUS_SUCCESS);
    Item(MtkHubDeviceOrientation, MtkHubActionData, 0, Scp.ScpNs, 1, 0, 0);
    Notify((LONG)Scp.DataWrite);
    Fire();
    CHECK(Reports[Slot(MtkWinSimpleOrientation)] == 1);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS && !RetryDue);
    /* A failed late creation and a private ID with an unrelated model must
     * not be treated as successful discovery. Retry without duplicating
     * already registered objects. */
    Fresh();
    Scp.LegacyList = TRUE;
    CHECK(Prepare() == STATUS_SUCCESS && EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    Scp.LegacyList = FALSE;
    Scp.WrongPrivateNames = TRUE;
    CreateFailAt = 22;
    RetryAfter(250); Fire();
    CHECK(SensorCount == 21 && Diag()->FailedStage == MtkSnsStageSensors);
    CreateFailAt = 0;
    RetryAfter(1000); Fire();
    CHECK(SensorCount == 26 && !Object(MtkWinSar) && !Object(MtkWinGyroTemperature));
    Scp.WrongPrivateNames = FALSE;
    RetryAfter(5000); Fire();
    CHECK(SensorCount == MtkWinSensorCount && Object(MtkWinSar) && Object(MtkWinGyroTemperature));
    CHECK(!RetryDue && !DeviceContext.Diag.EnabledMask);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS);
    /* An outstanding list cannot register new sensors during sleep. */
    Fresh();
    Scp.LegacyList = TRUE;
    CHECK(Prepare() == STATUS_SUCCESS && EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    Scp.LegacyList = FALSE;
    RetryAfter(250);
    CHECK(DeviceContext.RefreshPending);
    CHECK(SnsD0Exit(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS && !RetryDue);
    Fire();
    CHECK(SensorCount == 20 && !DeviceContext.RefreshPending);
    CHECK(EnterD0(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS);
    RetryAfter(250); Fire();
    CHECK(SensorCount == MtkWinSensorCount && !RetryDue);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS);
    /* Optional types need not exist. Do not keep polling a partial hub. */
    Fresh();
    Scp.LegacyList = TRUE;
    CHECK(Prepare() == STATUS_SUCCESS && EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    RetryAfter(250); Fire();
    RetryAfter(1000); Fire();
    RetryAfter(5000); Fire();
    RetryAfter(15000); Fire();
    CHECK(!RetryDue && !DeviceContext.RefreshPending && SensorCount == 20);
    CHECK(Scp.ListRequests == SNS_LIST_ATTEMPTS + 4);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS && !RetryDue);
}

static void LateSensorInitializationFailureTest(void)
{
    Fresh();
    Scp.LegacyList = TRUE;
    CHECK(Prepare() == STATUS_SUCCESS && SensorCount == 20);
    CHECK(EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    CHECK(SnsStart(Object(MtkWinAmbientLight)) == STATUS_SUCCESS);
    Scp.LegacyList = FALSE;
    InitFailAt = 22;
    RetryAfter(250); Fire();
    CHECK(SensorCount == 21 && DeletedSensorCount == 1 && Diag()->FailedStage == MtkSnsStageSensors);
    CHECK(Scp.Enabled[MtkHubLight] && RetryDue);
    InitFailAt = 0;
    RetryAfter(1000); Fire();
    CHECK(SensorCount == MtkWinSensorCount && DeletedSensorCount == 1 && !RetryDue);
    CHECK(Object(MtkWinAmbientLight) && Object(MtkWinRgbw) && Scp.Enabled[MtkHubLight]);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS);
}

static void RecoveryTimerTest(void)
{
    Running();
    CHECK(SnsStart(Object(MtkWinPickup)) == STATUS_SUCCESS);
    Scp.LegacyList = TRUE;
    ReadyAgain();
    CHECK(!Scp.Enabled[25] && Scp.Enabled[1] && Scp.Enabled[5]);
    Scp.LegacyList = FALSE;
    Scp.LogCount = 0;
    RetryAfter(250);
    CHECK(DeviceContext.RefreshPending);
    Fire();
    CHECK(!DeviceContext.RefreshPending && !DeviceContext.RetryStep && !RetryDue && Scp.Enabled[25]);
    CHECK(Logged((25U << 8) | MtkHubEnable) == 1 && !Logged((1U << 8) | MtkHubEnable));
    CHECK(DeviceContext.Diag.ListCount == MtkWinSensorCount && (Diag()->ListMask[0] & (1U << 25)));
    /* A late response must not restart a sensor the client has stopped. */
    Scp.LegacyList = TRUE;
    ReadyAgain();
    Scp.LegacyList = FALSE;
    RetryAfter(250);
    CHECK(DeviceContext.RefreshPending);
    CHECK(SnsStop(Object(MtkWinPickup)) == STATUS_SUCCESS);
    Fire();
    CHECK(!Scp.Enabled[25] && !RetryDue && !DeviceContext.RefreshPending);
    Scp.RefuseCommand = MtkHubShareMemory;
    Scp.RefuseStatus = -5;
    ReadyAgain();
    CHECK(DeviceContext.RestartPending);
    unsigned Before = Scp.Controls;
    CHECK(SnsSetInterval(Object(MtkWinAccelerometer), 50) == STATUS_SUCCESS && Scp.Controls == Before);
    Scp.RefuseCommand = -1;
    RetryAfter(250);
    CHECK(!RetryDue && Scp.Enabled[1] && Scp.Enabled[5] && !DeviceContext.RestartPending);
    CHECK(Scp.Period[1] == 50000000ULL && Diag()->StageStatus == STATUS_SUCCESS);
    Scp.RefuseCommand = MtkHubEnable;
    Scp.RefuseType = MtkHubLight;
    ReadyAgain();
    CHECK(Scp.Enabled[1] && !Scp.Enabled[5]);
    Scp.LogCount = 0;
    RetryAfter(250);
    CHECK(Scp.LogCount == 1 && Logged((5U << 8) | MtkHubEnable) == 1);
    Scp.RefuseCommand = -1;
    RetryAfter(1000);
    CHECK(Scp.Enabled[5] && Scp.LogCount == 2 && !RetryDue);
    CHECK(SnsD0Exit(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS);
    Scp.RefuseType = -1;
    Scp.RefuseCommand = MtkHubUnmaskNotify;
    CHECK(EnterD0(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS);
    CHECK(SnsStart(Object(MtkWinGyrometer)) == STATUS_DEVICE_NOT_READY);
    RetryAfter(250);
    RetryAfter(1000);
    RetryAfter(5000);
    RetryAfter(15000);
    CHECK(!RetryDue && DeviceContext.Masked && !Scp.Enabled[1]);
    Scp.RefuseCommand = -1;
    CHECK(SnsD0Exit(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS);
    CHECK(EnterD0(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS);
    CHECK(Scp.Enabled[1] && Scp.Enabled[5] && !RetryDue);
    Scp.RefuseCommand = MtkHubTimeSync;
    ReadyAgain();
    CHECK(!RetryDue && !DeviceContext.RestartPending && Scp.Enabled[1] && Scp.Enabled[5]);
    CHECK(SnsD0Exit(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS && !RetryDue);
    Before = Scp.Controls;
    SnsRetry(RETRY_TIMER);
    RunService();
    CHECK(Before == Scp.Controls && !RetryDue);
    Scp.RefuseCommand = -1;
    CHECK(EnterD0(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS && Scp.Enabled[1]);
    Scp.RefuseCommand = MtkHubEnable;
    ReadyAgain();
    CHECK(RetryDue && SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS && !RetryDue);
    Before = Scp.Controls;
    SnsRetry(RETRY_TIMER);
    RunService();
    CHECK(Scp.Controls == Before && !BadAccess && !Depth);
}

static BOOLEAN HasWakeProperty(MTK_WIN_SENSOR Kind)
{
    SNS_PROPERTY_LIST Properties;
    ULONG Size;
    SENSOR_COLLECTION_LIST_INIT(&Properties.List, sizeof(Properties));
    CHECK(SnsGetProperties(Object(Kind), &Properties.List, &Size) == STATUS_SUCCESS);
    for (ULONG I = 0; I < Properties.List.Count; ++I) {
        const SENSOR_VALUE_PAIR *Pair = &Properties.List.List[I];
        if (SnsKeyEqual(&Pair->Key, &PKEY_Sensor_WakeCapable))
            return Pair->Value.vt == VT_BOOL && Pair->Value.boolVal == VARIANT_TRUE;
    }
    return FALSE;
}

static void WakeLifecycleTest(void)
{
    Fresh();
    CHECK(Prepare() == STATUS_SUCCESS && EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    CHECK(!CanWake && !IdleAssignments && !HasWakeProperty(MtkWinStepDetector));
    CHECK(SnsEnableWake(Object(MtkWinStepDetector)) == STATUS_NOT_SUPPORTED);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS && !DeviceContext.Interrupt);
    CHECK(Prepare() == STATUS_SUCCESS && InterruptCreates == 2 && DeviceContext.Interrupt == INTR);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS);

    Fresh();
    RawRes[4].Flags = CM_RESOURCE_INTERRUPT_WAKE_HINT;
    CHECK(Prepare() == STATUS_SUCCESS && IdleAssignments == 1 && IdleAssigned && CanWake);
    CHECK(EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    SENSOROBJECT Step = Object(MtkWinStepDetector);
    SENSOROBJECT Acc = Object(MtkWinAccelerometer);
    uint32_t StepMask = SnsBit(MtkWinStepDetector);
    CHECK(HasWakeProperty(MtkWinStepDetector) && HasWakeProperty(MtkWinProximity));
    CHECK(!HasWakeProperty(MtkWinAccelerometer) && !HasWakeProperty(MtkWinPedometer));
    CHECK(SnsEnableWake(Acc) == STATUS_NOT_SUPPORTED && !IdleReferences);
    CHECK(SnsStart(Acc) == STATUS_SUCCESS && SnsStart(Step) == STATUS_SUCCESS && IdleReferences == 2);
    unsigned StepEnables = Logged((MtkHubStepDetector << 8) | MtkHubEnable);
    CHECK(SnsEnableWake(Step) == STATUS_SUCCESS && Scp.Enabled[MtkHubStepDetector] &&
          IdleReferences == 1 && Logged((MtkHubStepDetector << 8) | MtkHubEnable) == StepEnables);
    CHECK(SnsStop(Step) == STATUS_SUCCESS && Scp.Enabled[MtkHubStepDetector] && IdleReferences == 1);
    CHECK(SnsStop(Acc) == STATUS_SUCCESS && !Scp.Enabled[MtkHubAccelerometer] && IdleReferences == 0);

    Scp.RefuseCommand = MtkHubMaskNotify;
    Scp.RefuseType = 0;
    Scp.RefuseStatus = -1;
    CHECK(!NT_SUCCESS(PowerPolicy.EvtDeviceArmWakeFromS0(DEV)));
    CHECK(!DeviceContext.WakeArmed && !Scp.Masked && !DeviceContext.Masked && DeviceContext.Diag.RequestedWakeMask == StepMask);
    Scp.RefuseCommand = -1;
    CHECK(PowerPolicy.EvtDeviceArmWakeFromS0(DEV) == STATUS_SUCCESS && DeviceContext.WakeArmed);
    CHECK(Scp.Masked && DeviceContext.Diag.ArmedWakeMask == StepMask);
    CHECK(SnsD0Exit(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS && !DeviceContext.InD0 &&
          Scp.Enabled[MtkHubStepDetector]);
    Item(MtkHubStepDetector, MtkHubActionData, 3, Scp.ScpNs, 1, 0, 0);
    Notify((LONG)Scp.DataWrite);
    Fire();
    CHECK(!Reports[Slot(MtkWinStepDetector)] && DeviceContext.Events[0].Pending && !DataMem[0]);

    CHECK(EnterD0(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS && DeviceContext.InD0 &&
          !Scp.Masked && Logged((MtkHubStepDetector << 8) | MtkHubEnable) == StepEnables);
    CHECK(Reports[Slot(MtkWinStepDetector)] == 1 && !DeviceContext.Events[0].Pending);
    Fire(); /* An empty wake ISR after resume must not report the event again. */
    PowerPolicy.EvtDeviceWakeFromS0Triggered(DEV);
    PowerPolicy.EvtDeviceDisarmWakeFromS0(DEV);
    CHECK(Reports[Slot(MtkWinStepDetector)] == 1 && DeviceContext.Diag.WakeSignals == 1 &&
          !DeviceContext.Diag.ArmedWakeMask && Scp.Enabled[MtkHubStepDetector]);

    CHECK(SnsStart(Step) == STATUS_SUCCESS && !IdleReferences);
    CHECK(SnsDisableWake(Step) == STATUS_SUCCESS && IdleReferences == 1 &&
          !DeviceContext.Diag.RequestedWakeMask && Scp.Enabled[MtkHubStepDetector]);
    CHECK(SnsStop(Step) == STATUS_SUCCESS && !IdleReferences && !Scp.Enabled[MtkHubStepDetector]);
    CHECK(SnsEnableWake(Step) == STATUS_SUCCESS && IdleReferences == 0);
    CHECK(PowerPolicy.EvtDeviceArmWakeFromS0(DEV) == STATUS_SUCCESS && Scp.Masked);
    PowerPolicy.EvtDeviceDisarmWakeFromS0(DEV);
    CHECK(!Scp.Masked && !DeviceContext.WakeArmed && DeviceContext.InD0);

    /* A sensor can wake the host while the notification pin is still
     * pending. Read its cursor before the first unmask clears the latch. */
    CHECK(PowerPolicy.EvtDeviceArmWakeFromS0(DEV) == STATUS_SUCCESS);
    CHECK(SnsD0Exit(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS);
    Scp.ScpNs += 20000000;
    Item(MtkHubStepDetector, MtkHubActionData, 3, Scp.ScpNs, 1, 0, 0);
    Notify((LONG)Scp.DataWrite);
    CHECK(Scp.Pending & (1U << MTK_HUB_PIN_NOTIFY_IN));
    CHECK(EnterD0(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS && Reports[Slot(MtkWinStepDetector)] == 2);
    CHECK(!(Scp.Pending & (1U << MTK_HUB_PIN_NOTIFY_IN)));

    CHECK(PowerPolicy.EvtDeviceArmWakeFromS0(DEV) == STATUS_SUCCESS);
    ReadyAgain();
    CHECK(!DeviceContext.WakeArmed && !DeviceContext.Diag.ArmedWakeMask && Scp.Enabled[MtkHubStepDetector]);
    CHECK(PowerPolicy.EvtDeviceArmWakeFromS0(DEV) == STATUS_SUCCESS);
    CHECK(SnsD0Exit(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS);
    Scp.RefuseCommand = MtkHubUnmaskNotify;
    Scp.RefuseStatus = -1;
    CHECK(EnterD0(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS && DeviceContext.Masked);
    CHECK(SnsDisableWake(Step) == STATUS_SUCCESS && !DeviceContext.Diag.RequestedWakeMask &&
          Scp.Enabled[MtkHubStepDetector]);
    Scp.RefuseCommand = -1;
    SnsRetry(RETRY_TIMER);
    RunService();
    CHECK(!DeviceContext.Masked && !Scp.Enabled[MtkHubStepDetector] && !IdleReferences);
    CHECK(SnsD0Exit(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS && !Scp.Enabled[MtkHubStepDetector]);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS && !IdleReferences);
}

static void AccelerometerBatchTest(void)
{
    SENSOROBJECT Acc;
    SNS_PROPERTY_LIST Properties;
    ULONG Size;
    BOOLEAN Reserved = FALSE, Maximum = FALSE, Wake = FALSE;
    const ULONGLONG BeforeBatchNs = 3500000000ULL;

    Fresh();
    CHECK(Prepare() == STATUS_SUCCESS && EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    Acc = Object(MtkWinAccelerometer);
    CHECK(Controller.EvtSensorSetBatchLatency == SnsSetBatchLatency);
    SENSOR_COLLECTION_LIST_INIT(&Properties.List, sizeof(Properties));
    CHECK(SnsGetProperties(Acc, &Properties.List, &Size) == STATUS_SUCCESS);
    for (ULONG I = 0; I < Properties.List.Count; ++I) {
        const SENSOR_VALUE_PAIR *Pair = &Properties.List.List[I];
        if (SnsKeyEqual(&Pair->Key, &PKEY_Sensor_FifoReservedSize_Samples)) {
            CHECK(Pair->Value.vt == VT_UI4 && Pair->Value.ulVal == 0);
            Reserved = TRUE;
        } else if (SnsKeyEqual(&Pair->Key, &PKEY_Sensor_FifoMaxSize_Samples)) {
            CHECK(Pair->Value.vt == VT_UI4 && Pair->Value.ulVal == 861);
            Maximum = TRUE;
        } else if (SnsKeyEqual(&Pair->Key, &PKEY_Sensor_WakeCapable)) {
            CHECK(Pair->Value.vt == VT_BOOL && Pair->Value.boolVal == VARIANT_FALSE);
            Wake = TRUE;
        }
    }
    CHECK(Reserved && Maximum && Wake);
    CHECK(Controller.EvtSensorSetBatchLatency(Object(MtkWinGyrometer), 100) == STATUS_NOT_SUPPORTED);
    unsigned Controls = Scp.Controls;
    CHECK(Controller.EvtSensorSetBatchLatency(Acc, 3500) == STATUS_SUCCESS && Scp.Controls == Controls);
    CHECK(SnsStart(Acc) == STATUS_SUCCESS && Scp.Enabled[1] && Scp.Period[1] == 100000000ULL &&
          Scp.Latency[1] == BeforeBatchNs && Scp.LastLength == 16);

    // One firmware notification covers more samples than the worker queue.
    // A long batch must retain distinct timestamps beyond the old 2 s cap.
    CaptureBatch = TRUE;
    for (unsigned I = 0; I < ARRAYSIZE(BatchStamps); ++I)
        Item(MtkHubAccelerometer, MtkHubActionData, 3, Scp.ScpNs + I * 100000000LL, 0, (LONG)I * 1100, 0);
    Scp.ScpNs += BeforeBatchNs;
    Tick += 3500;
    Notify((LONG)Scp.DataWrite);
    Fire();
    CaptureBatch = FALSE;
    CHECK(BatchCount == ARRAYSIZE(BatchStamps) && Reports[Slot(MtkWinAccelerometer)] == BatchCount);
    const ULONGLONG Arrival = 0x01DB000000000000ULL + Tick * 10000ULL;
    for (unsigned I = 0; I < BatchCount; ++I) {
        CHECK(BatchStamps[I] == Arrival - BeforeBatchNs / 100U + I * 1000000ULL);
        CHECK(Near(BatchX[I], (float)I * 1.1f / G));
    }
    CHECK(DataMem[0] == Scp.DataWrite && !DeviceContext.Events[MtkHubPayloadData].Pending);

    // Shortening latency on a live stream flushes the previous batch. No
    // new interrupt is required to consume its notification alongside the ACK.
    Item(MtkHubAccelerometer, MtkHubActionData, 3, Scp.ScpNs + 100000000, 0, 0, 0);
    Scp.ScpNs += 3600000000LL;
    Tick += 3600;
    Scp.NotifyOnFlush = TRUE;
    CHECK(Controller.EvtSensorSetBatchLatency(Acc, 250) == STATUS_SUCCESS &&
          Scp.Latency[1] == 250000000ULL && Scp.Enabled[1] && WorkEnqueued);
    CHECK(Logged(0x100U | MtkHubFlush) == 1 && !Logged(0x100U | MtkHubDisable));
    RunService();
    CHECK(Reports[Slot(MtkWinAccelerometer)] == BatchCount + 1 && DataMem[0] == Scp.DataWrite);
    const FILETIME Stamp = Last(MtkWinAccelerometer)->List[0].Value.filetime;
    CHECK(((ULONGLONG)Stamp.dwHighDateTime << 32 | Stamp.dwLowDateTime) ==
          0x01DB000000000000ULL + Tick * 10000ULL - BeforeBatchNs / 100U);

    // A rejected change leaves the accepted policy intact. Recovery resends
    // the old timing in case the hub applied a command whose reply was lost.
    Scp.RefuseType = MtkHubAccelerometer;
    Scp.RefuseCommand = MtkHubEnable;
    Scp.RefuseStatus = -1;
    CHECK(Controller.EvtSensorSetBatchLatency(Acc, 1000) == STATUS_DEVICE_PROTOCOL_ERROR &&
          DeviceContext.Sensors[MtkWinAccelerometer].BatchLatencyMs == 250 &&
          DeviceContext.Sensors[MtkWinAccelerometer].TimingPending && RetryDue);
    Scp.RefuseCommand = -1;
    Controls = Scp.Controls;
    SnsRetry(RETRY_TIMER);
    CHECK(Scp.Controls == Controls + 1 && Scp.Latency[1] == 250000000ULL &&
          !DeviceContext.Sensors[MtkWinAccelerometer].TimingPending);

    CHECK(SnsSetInterval(Acc, 10) == STATUS_SUCCESS && Scp.Period[1] == 10000000ULL &&
          Scp.Latency[1] == 250000000ULL && Scp.Enabled[1]);
    CHECK(Controller.EvtSensorSetBatchLatency(Acc, UINT32_MAX) == STATUS_SUCCESS &&
          Scp.Latency[1] == 8600000000ULL);
    CHECK(SnsSetInterval(Acc, 5) == STATUS_SUCCESS && Scp.Period[1] == 5000000ULL &&
          Scp.Latency[1] == 4300000000ULL);

    CHECK(SnsD0Exit(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS && !Scp.Enabled[1]);
    Scp.Latency[1] = 0;
    CHECK(EnterD0(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS && Scp.Enabled[1] &&
          Scp.Period[1] == 5000000ULL && Scp.Latency[1] == 4300000000ULL);
    Scp.Latency[1] = 0;
    ReadyAgain();
    CHECK(Scp.Enabled[1] && Scp.Period[1] == 5000000ULL && Scp.Latency[1] == 4300000000ULL);
    CHECK(Controller.EvtSensorSetBatchLatency(Acc, 0) == STATUS_SUCCESS &&
          Scp.Enabled[1] && Scp.Latency[1] == 0);

    CHECK(SnsStop(Acc) == STATUS_SUCCESS && !Scp.Enabled[1]);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS);
}

int TestMain(void)
{
    Table[WdfDeviceInitSetPnpPowerEventCallbacksTableIndex] = (WDFFUNC)MockPnp;
    Table[WdfDeviceInitSetPowerPolicyEventCallbacksTableIndex] = (WDFFUNC)MockPowerPolicy;
    Table[WdfDeviceAssignS0IdleSettingsTableIndex] = (WDFFUNC)MockAssignIdle;
    Table[WdfDeviceStopIdleActualTableIndex] = (WDFFUNC)MockStopIdle;
    Table[WdfDeviceResumeIdleActualTableIndex] = (WDFFUNC)MockResumeIdle;
    Table[WdfDeviceCreateTableIndex] = (WDFFUNC)MockDeviceCreate;
    Table[WdfObjectGetTypedContextWorkerTableIndex] = (WDFFUNC)MockContext;
    Table[WdfObjectDeleteTableIndex] = (WDFFUNC)MockDeleteSensor;
    Table[WdfWaitLockCreateTableIndex] = (WDFFUNC)MockLockCreate;
    Table[WdfTimerCreateTableIndex] = (WDFFUNC)MockTimerCreate;
    Table[WdfTimerStartTableIndex] = (WDFFUNC)MockTimerStart;
    Table[WdfTimerStopTableIndex] = (WDFFUNC)MockTimerStop;
    Table[WdfTimerGetParentObjectTableIndex] = (WDFFUNC)MockTimerParent;
    Table[WdfWorkItemCreateTableIndex] = (WDFFUNC)MockWorkCreate;
    Table[WdfWorkItemGetParentObjectTableIndex] = (WDFFUNC)MockWorkParent;
    Table[WdfWorkItemEnqueueTableIndex] = (WDFFUNC)MockWorkEnqueue;
    Table[WdfWorkItemFlushTableIndex] = (WDFFUNC)MockWorkFlush;
    Table[WdfWaitLockAcquireTableIndex] = (WDFFUNC)MockLock;
    Table[WdfWaitLockReleaseTableIndex] = (WDFFUNC)MockUnlock;
    Table[WdfCmResourceListGetCountTableIndex] = (WDFFUNC)MockResCount;
    Table[WdfCmResourceListGetDescriptorTableIndex] = (WDFFUNC)MockResGet;
    Table[WdfDeviceMapIoSpaceTableIndex] = (WDFFUNC)MockMap;
    Table[WdfDeviceUnmapIoSpaceTableIndex] = (WDFFUNC)MockUnmap;
    Table[WdfDeviceReadFromHardwareTableIndex] = (WDFFUNC)MockRead;
    Table[WdfDeviceWriteToHardwareTableIndex] = (WDFFUNC)MockWrite;
    Table[WdfInterruptCreateTableIndex] = (WDFFUNC)MockInterrupt;
    Table[WdfInterruptGetDeviceTableIndex] = (WDFFUNC)MockInterruptDevice;
    Table[WdfDeviceOpenRegistryKeyTableIndex] = (WDFFUNC)MockOpenKey;
    Table[WdfRegistryAssignValueTableIndex] = (WDFFUNC)MockAssign;
    Table[WdfRegistryQueryValueTableIndex] = (WDFFUNC)MockQuery;
    Table[WdfRegistryWdmGetHandleTableIndex] = (WDFFUNC)MockHandle;
    Table[WdfRegistryCloseTableIndex] = (WDFFUNC)MockClose;
    SensorscxFunctions[SensorsCxDeviceInitConfigTableIndex] = (PSENSORSCX_EXPORTED_INTERFACES)CxInitConfig;
    SensorscxFunctions[SensorsCxDeviceInitializeTableIndex] = (PSENSORSCX_EXPORTED_INTERFACES)CxInitialize;
    SensorscxFunctions[SensorsCxSensorCreateTableIndex] = (PSENSORSCX_EXPORTED_INTERFACES)CxCreate;
    SensorscxFunctions[SensorsCxSensorInitializeTableIndex] = (PSENSORSCX_EXPORTED_INTERFACES)CxSensorInit;
    SensorscxFunctions[SensorsCxSensorDataReadyTableIndex] = (PSENSORSCX_EXPORTED_INTERFACES)CxDataReady;
    BringUpTest();
    PropertyTest();
    DataTest();
    SimpleOrientationTest();
    PowerTest();
    RobustnessTest();
    FailureTest();
    AckFloodTest();
    D0UnmaskRefusedTest();
    D0UnmaskTimeoutTest();
    D0EnableRefusedTest();
    RestartShareFailureTest();
    RestartEnableRefusedTest();
    DelayedStartupTest();
    LateDiscoveryTest();
    LateSensorInitializationFailureTest();
    RecoveryTimerTest();
    NoDeviceOrientationTest();
    Fresh();
    CHECK(Prepare() == STATUS_SUCCESS && EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    CHECK(SnsGuidEqual(&CreatedType[Slot(MtkWinBarometer)], &GUID_SensorType_Barometer));
    CHECK(SnsGuidEqual(&CreatedType[Slot(MtkWinHinge)], &GUID_SensorType_HingeAngle));
    CHECK(SnsStart(Object(MtkWinBarometer)) == STATUS_SUCCESS);
    CHECK(SnsStart(Object(MtkWinHinge)) == STATUS_SUCCESS);
    const LONG Pressure[] = {101325, 0, -1, 157287};
    const LONG Angles[] = {90, 99, 100, 361};
    for (unsigned I = 0; I < 4; ++I) {
        Scp.ScpNs += 1000000000LL;
        Item(6, MtkHubActionData, 3, Scp.ScpNs, Pressure[I], 0, 0);
        Item(36, MtkHubActionData, 3, Scp.ScpNs, Angles[I], 0, 0);
        Notify((LONG)Scp.DataWrite);
        Fire();
        CHECK(Reports[Slot(MtkWinBarometer)] == 1 && Near(Value(MtkWinBarometer, 1), 1.01325f));
        CHECK(Reports[Slot(MtkWinHinge)] == (I < 2 ? 1U : 2U) &&
              Near(Value(MtkWinHinge, 1), I < 2 ? 90.0f : 100.0f));
    }
    CHECK(SnsStop(Object(MtkWinBarometer)) == STATUS_SUCCESS);
    CHECK(SnsStop(Object(MtkWinHinge)) == STATUS_SUCCESS);
    for (unsigned Kind = MtkWinEuler; Kind < MtkWinBarometer; ++Kind) {
        SNS_SENSOR *S = &DeviceContext.Sensors[Kind];
        unsigned SlotIndex = Slot(S->Kind);
        CHECK(SnsGuidEqual(&CreatedType[SlotIndex], &GUID_SensorType_Custom));
        CHECK(S->SubTypeGuid.Data4[7] == S->HubType);
        CHECK(SnsStart(S->Object) == STATUS_SUCCESS);
        for (unsigned Repeat = 0; Repeat < 2; ++Repeat) {
            Scp.ScpNs += 1000000000LL;
            Item(S->HubType, MtkHubActionData, 3, Scp.ScpNs, (LONG)DeviceContext.List.Gain[S->HubType], 2, 3);
            Notify((LONG)Scp.DataWrite);
            Fire();
            CHECK(Reports[SlotIndex] == Repeat + 1 && Near(Value(S->Kind, 1), 1.0f));
            CHECK(Last(S->Kind)->Count == SnsKinds[Kind].DataCount);
        }
        CHECK(SnsStop(S->Object) == STATUS_SUCCESS);
    }
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS);
    Fresh();
    /* A full list is now larger than the 24-report staging queue.
     * A single notification must drain all items without another IRQ. */
    CHECK(Prepare() == STATUS_SUCCESS && EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    for (unsigned Kind = 0; Kind < MtkWinSensorCount; Kind++) {
        SNS_SENSOR *S = &DeviceContext.Sensors[Kind];
        CHECK(SnsStart(S->Object) == STATUS_SUCCESS);
        LONG V = (LONG)DeviceContext.List.Gain[S->HubType];
        if (S->Kind == MtkWinBarometer) V = 100000;
        if (S->Kind == MtkWinProximity || S->Kind == MtkWinSimpleOrientation) V = 1;
        Item(S->HubType, MtkHubActionData, 3, Scp.ScpNs, V, 0, 0);
    }
    Notify((LONG)Scp.DataWrite);
    Fire();
    CHECK(!DeviceContext.Events[MtkHubPayloadData].Pending && DeviceContext.Diag.Reports == MtkWinSensorCount);
    for (unsigned Kind = 0; Kind < MtkWinSensorCount; Kind++)
        CHECK(Reports[Slot((MTK_WIN_SENSOR)Kind)] == 1);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS);
    Fresh();
    /* Extended records use a 76-byte stride. Exercise the wrap, both
     * notification kinds, a full dispatch queue and independent data IRQs. */
    CHECK(Prepare() == STATUS_SUCCESS && EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    CHECK(SnsStart(Object(MtkWinPickup)) == STATUS_SUCCESS);
    CHECK(SnsStart(Object(MtkWinBarometer)) == STATUS_SUCCESS);
    {
        MTK_HUB_RING *Ring = &DeviceContext.Rings[MtkHubPayloadSuper];
        CHECK(Ring->ItemBytes == 76U);
        Ring->Read = Ring->BufferBytes - 76U;
        for (unsigned I = 0; I < 27; I++) {
            ULONG Offset = (Ring->Read + 76U * I) % Ring->BufferBytes;
            UCHAR *Raw = (UCHAR *)AuxMem + MTK_HUB_RING_HEADER + Offset;
            memset(Raw, 0, 76);
            Raw[0] = MtkHubPickup;
            Put(Raw + 4, (ULONG)Scp.ScpNs);
            Put(Raw + 8, (ULONG)((ULONGLONG)Scp.ScpNs >> 32));
            Put(Raw + 12, 1);
            memset(Raw + 36, 0xaa, 40);
        }
        LONG Args[5] = { 25 * 76, (LONG)(ULONG)Scp.ScpNs, (LONG)((ULONGLONG)Scp.ScpNs >> 32), 0, 0 };
        QueueNotify(0, MtkHubNotifySuperFull, Args);
        Item(6, MtkHubActionData, 3, Scp.ScpNs, 101325, 0, 0);
        Notify((LONG)Scp.DataWrite);
        Fire();
        CHECK(Reports[Slot(MtkWinPickup)] == 26 && Reports[Slot(MtkWinBarometer)] == 1);
        CHECK(AuxMem[0] == 25U * 76U && DataMem[0] == 36U);
        Args[0] += 76;
        QueueNotify(0, MtkHubNotifySuperData, Args);
        Fire();
        CHECK(Reports[Slot(MtkWinPickup)] == 27 && Near(Value(MtkWinPickup, 1), 1.0f));
        CHECK(AuxMem[0] == 26U * 76U && !DeviceContext.Events[MtkHubPayloadSuper].Pending);
        Args[0] += 1;
        QueueNotify(0, MtkHubNotifySuperData, Args);
        Fire();
        CHECK(DeviceContext.Diag.RingCorrupt == 1 && AuxMem[0] == 0 && DataMem[0] == 36U);
        CHECK(Reports[Slot(MtkWinPickup)] == 27 && DeviceContext.Diag.OtherDropped == 0);
    }
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS);
    Fresh();
    Scp.LegacyList = TRUE;
    CHECK(Prepare() == STATUS_SUCCESS && SensorCount == 20 && DeviceContext.Diag.CreatedMask == 0xfffffU);
    CHECK(Object(MtkWinBarometer) == NULL && Object(MtkWinPickup) == NULL);
    CHECK(EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    Scp.LegacyList = FALSE;
    ReadyAgain();
    CHECK(SensorCount == 29 && Object(MtkWinPickup) != NULL && Object(MtkWinBarometer) != NULL);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS);
    Fresh();
    Scp.WrongPrivateNames = TRUE;
    CHECK(Prepare() == STATUS_SUCCESS && SensorCount == 26 && Object(MtkWinRgbw) == NULL &&
          Object(MtkWinGyroTemperature) == NULL && Object(MtkWinSar) == NULL);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS);
    Fresh();
    Scp.Zts = TRUE;
    CHECK(Prepare() == STATUS_SUCCESS && EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    CHECK(SnsStart(Object(MtkWinBarometer)) == STATUS_SUCCESS);
    Item(6, MtkHubActionData, 3, Scp.ScpNs, 120001, 0, 0);
    Notify((LONG)Scp.DataWrite);
    Fire();
    CHECK(Reports[Slot(MtkWinBarometer)] == 0);
    Item(6, MtkHubActionData, 3, Scp.ScpNs, 120000, 0, 0);
    Notify((LONG)Scp.DataWrite);
    Fire();
    CHECK(Reports[Slot(MtkWinBarometer)] == 1 && Near(Value(MtkWinBarometer, 1), 1.2f));
    CHECK(SnsStart(Object(MtkWinSar)) == STATUS_SUCCESS);
    Scp.WrongPrivateNames = TRUE;
    ReadyAgain();
    CHECK(!Scp.Enabled[57] && Scp.Enabled[6]);
    Item(57, MtkHubActionData, 3, Scp.ScpNs, 1, 0, 0);
    Notify((LONG)Scp.DataWrite);
    Fire();
    CHECK(!Reports[Slot(MtkWinSar)]);
    Scp.WrongPrivateNames = FALSE;
    ReadyAgain();
    CHECK(Scp.Enabled[57]);
    Item(57, MtkHubActionData, 3, Scp.ScpNs, 1, 0, 0);
    Notify((LONG)Scp.DataWrite);
    Fire();
    CHECK(Reports[Slot(MtkWinSar)] == 1);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS);
    Fresh();
    Scp.OnlyUnsupported = TRUE;
    CHECK(Prepare() == STATUS_SUCCESS && DeviceContext.StartupPending && !DeviceContext.HubUp && !SensorCount);
    CHECK(Scp.ListRequests == SNS_LIST_ATTEMPTS);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS);
    Fresh();
    Scp.PartialFirst = TRUE;
    CHECK(Prepare() == STATUS_SUCCESS && SensorCount == MtkWinSensorCount && Scp.ListRequests == 2);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS);
    Fresh();
    Scp.SplitList = TRUE;
    CHECK(Prepare() == STATUS_SUCCESS && SensorCount == MtkWinSensorCount && Scp.ListRequests == 2);
    CHECK(Object(MtkWinAccelerometer) && Object(MtkWinMagnetometer));
    CHECK(Object(MtkWinHinge) && Object(MtkWinBarometer));
    CHECK(Diag()->ListCount == MtkWinSensorCount);
    CHECK(EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    Scp.NoDeviceOrientation = TRUE;
    ReadyAgain();
    CHECK(SensorCount == MtkWinSensorCount && Diag()->ListCount == MtkWinSensorCount - 1);
    CHECK(!MtkHubListHas(&DeviceContext.List, MtkHubDeviceOrientation));
    CHECK(MtkHubListHas(&DeviceContext.List, MtkHubAccelerometer) &&
          MtkHubListHas(&DeviceContext.List, MtkHubMagnetometer));
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS);
    Fresh();
    Scp.NoDeviceOrientation = TRUE;
    CHECK(Prepare() == STATUS_SUCCESS && SensorCount == MtkWinSensorCount - 1);
    CHECK(EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    Scp.NoDeviceOrientation = FALSE;
    ReadyAgain();
    CHECK(SensorCount == MtkWinSensorCount && Object(MtkWinSimpleOrientation) != NULL);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS);
    WakeLifecycleTest();
    AccelerometerBatchTest();
    CHECK(Depth == 0);
    return (int)Failure;
}
