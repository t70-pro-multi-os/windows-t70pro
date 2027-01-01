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
#include <cfgmgr32.h>

ULONGLONG TestTick(void);
VOID TestSleep(DWORD Ms);
static UINT WINAPI TestFirmwareTable(DWORD Provider, DWORD Id, PVOID Buffer, DWORD Bytes);
#define GetSystemFirmwareTable TestFirmwareTable
VOID TestFileTime(LPFILETIME Time);
VOID TestInterruptTime(PULONGLONG Time);
VOID TestUnbiasedTime(PULONGLONG Time);
BOOL TestFileTimeToSystemTime(const FILETIME *Time, LPSYSTEMTIME SystemTime);
BOOL TestSystemTimeToLocal(const TIME_ZONE_INFORMATION *Zone, const SYSTEMTIME *Utc, LPSYSTEMTIME Local);
ULONG TestMarshalledSize(const PSENSOR_COLLECTION_LIST List);
NTSTATUS TestCopy(PSENSOR_COLLECTION_LIST Target, const PSENSOR_COLLECTION_LIST Source);
#define GetTickCount64 TestTick
#define Sleep TestSleep
#define GetSystemTimePreciseAsFileTime TestFileTime
#define QueryInterruptTimePrecise TestInterruptTime
#define QueryUnbiasedInterruptTimePrecise TestUnbiasedTime
#define FileTimeToSystemTime TestFileTimeToSystemTime
#define SystemTimeToTzSpecificLocalTime TestSystemTimeToLocal
#define CollectionsListGetMarshalledSize TestMarshalledSize
#define CollectionsListCopyAndMarshall TestCopy
/* The emulated harness is deliberately import-free. */
static unsigned DebugLines;
static VOID TestDebugString(LPCSTR Text) { (void)Text; ++DebugLines; }
#define OutputDebugStringA TestDebugString
static CONFIGRET WINAPI TestAwakeInterfaces(LPGUID Guid, DEVINSTID_W Instance, PZZWSTR Buffer, ULONG Count, ULONG Flags);
#define CM_Get_Device_Interface_ListW TestAwakeInterfaces
#include "ScpHub.h"
static unsigned ScaleCalls, ScaleWords, StopIdleCalls;
static int CountScale(const MTK_HUB_LIST *List, const MTK_HUB_ITEM *Item, float *Out, unsigned Count)
{
    ++ScaleCalls;
    ScaleWords += Count;
    return MtkHubScale(List, Item, Out, Count);
}
#define MtkHubScale CountScale
#include "Driver.c"
#undef MtkHubScale
#undef CM_Get_Device_Interface_ListW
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
#define SYNC_TIMER ((WDFTIMER)(ULONG_PTR)0x8000)
#define SERVICE_WORK ((WDFWORKITEM)(ULONG_PTR)0x8100)
#define STORE_WORK ((WDFWORKITEM)(ULONG_PTR)0x8200)
#define AWAKE_TARGET ((WDFIOTARGET)(ULONG_PTR)0x8300)
static BOOLEAN AwakeAvailable, AwakeCreated, AwakeOpened, AwakeHeld, FirmwareSensorReady;
static NTSTATUS AwakeOpenFailure, AwakeAcquireFailure, AwakeReleaseFailure;
static unsigned AwakeAcquires, AwakeReleases;
static LONGLONG SyncDue;
static BOOLEAN WorkEnqueued, StorePending;
static NTSTATUS MockTimerCreate(PWDF_DRIVER_GLOBALS G1, PWDF_TIMER_CONFIG Config,
                                PWDF_OBJECT_ATTRIBUTES A, WDFTIMER *Out)
{
    (void)G1;
    CHECK(A->ParentObject == DEV && A->ExecutionLevel == WdfExecutionLevelPassive);
    CHECK(Config->EvtTimerFunc == SnsSyncTimer && !Config->Period && !Config->AutomaticSerialization);
    *Out = SYNC_TIMER;
    SyncDue = 0;
    return STATUS_SUCCESS;
}
static WDFOBJECT MockTimerParent(PWDF_DRIVER_GLOBALS G1, WDFTIMER Timer)
{
    (void)G1;
    CHECK(Timer == SYNC_TIMER);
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
static SNS_SENSOR_CONTEXT SensorContexts[SNS_MAX_SENSORS];
static ULONGLONG Tick;
static unsigned Depth, Unmaps, Opens, Closes, SpmClears, BadAccess;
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
static NTSTATUS OpenKeyStatus;
static UCHAR CalStore[MTK_HUB_TYPE_LIMIT][SNS_CAL_MAX];
static ULONG CalBytes[MTK_HUB_TYPE_LIMIT];

/* SensorsCx. */
static unsigned SensorCount, CreateFailAt, InitFailAt, DeletedSensorCount, Reports[SNS_MAX_SENSORS];
static SENSOROBJECT Objects[SNS_MAX_SENSORS];
static GUID CreatedType[SNS_MAX_SENSORS];
static ULONG EnumCount[SNS_MAX_SENSORS];
static SNS_DATA_LIST LastData[SNS_MAX_SENSORS];
static BOOLEAN CaptureBatch;
static unsigned BatchCount;
static ULONGLONG BatchStamps[SNS_QUEUE + 12];
static float BatchX[ARRAYSIZE(BatchStamps)];

/* SCP model. */
static struct {
    ULONG Pending;
    BOOLEAN Latch;           /* SCP2SPM_IPC, set with every message */
    UCHAR Notify[8][MTK_HUB_NOTIFY_BYTES];
    unsigned NotifyCount;
    UCHAR Ack[4][MTK_HUB_ACK_BYTES];
    unsigned AckCount;
    BOOLEAN Zts, LegacyList, WrongPrivateNames, OnlyUnsupported, NoReady, EmptyList, StaleOnce, NoDeviceOrientation;
    unsigned DropLists, DropAcks;
    unsigned PartialOrientationLists, OmitLightLists, OmitProximityLists;
    BOOLEAN IncludeExtraTypes;
    UCHAR OmitType, ZeroGainType;
    unsigned Flood;          /* unusable acknowledgements still to send, one per ms */
    int RefuseCommand, RefuseType; /* RefuseType -1: any hub type */
    signed char RefuseStatus;
    UCHAR LastSeq, LastType, LastCmd;
    ULONG Busy;
    unsigned Controls, Log[160], LogCount, ListRequests, Readies;
    unsigned ReadyDelay;
    BOOLEAN DelayReplies, AckDue, ListDue, NotifyBlocksAck;
    ULONGLONG ReadyDue;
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
    UCHAR Sequence; /* asynchronous DATA notifications */
    UCHAR HostSequence, ListSequence;
    unsigned SequenceErrors;
    BOOLEAN InjectStaleList;
} Scp;

static BOOLEAN Near(float A, float B) { float D = A - B; return D < 0.0005f && D > -0.0005f; }
static void Put(UCHAR *P, ULONG V) { P[0] = (UCHAR)V; P[1] = (UCHAR)(V >> 8); P[2] = (UCHAR)(V >> 16); P[3] = (UCHAR)(V >> 24); }
static ULONG Get(const UCHAR *P) { return (ULONG)P[0] | ((ULONG)P[1] << 8) | ((ULONG)P[2] << 16) | ((ULONG)P[3] << 24); }

static void QueueNotify(UCHAR Type, UCHAR Cmd, const LONG *Values);
static void AnswerList(void);
static void QueueAck(UCHAR Seq, UCHAR Type, UCHAR Cmd, signed char Status);
ULONGLONG TestTick(void) { return Tick; }
static ULONG SleepFloorMs;

VOID TestSleep(DWORD Ms)
{
    CHECK(Ms >= 1 && Ms <= 10);
    Tick += Ms < SleepFloorMs ? SleepFloorMs : Ms;
    if (Scp.AckDue && !(Scp.NotifyBlocksAck && (Scp.Pending & (1U << MTK_HUB_PIN_NOTIFY_IN)))) {
        Scp.AckDue = FALSE;
        if (AwakeHeld) QueueAck(Scp.LastSeq, Scp.LastType, Scp.LastCmd, 0);
    }
    if (Scp.ListDue) {
        Scp.ListDue = FALSE;
        if (AwakeHeld) AnswerList();
    }
    if (Scp.ReadyDue && Tick >= Scp.ReadyDue) {
        Scp.ReadyDue = 0;
        if (AwakeHeld) QueueNotify(0, MtkHubNotifyReady, NULL);
    }
}
static UINT WINAPI TestFirmwareTable(DWORD Provider, DWORD Id, PVOID Buffer, DWORD Bytes)
{
    UCHAR Table[MTK_HUB_FIRMWARE_STATUS_BYTES] = { 'T','7','S','C',56,0,0,0,1 };
    CHECK(Provider == 0x41435049U && Id == 0x43533754U);
    if (!FirmwareSensorReady) return 0;
    if (Bytes < sizeof(Table)) return sizeof(Table);
    memcpy(Table + 10, "T70PROT70SCP01", 14);
    Put(Table + 36, 12);
    Put(Table + 44, 0x10FF);
    UCHAR Sum = 0;
    for (size_t Index = 0; Index < sizeof(Table); ++Index) Sum += Table[Index];
    Table[9] = (UCHAR)(0U - Sum);
    memcpy(Buffer, Table, sizeof(Table));
    return sizeof(Table);
}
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
        Scp.Latch = TRUE;
    }
    if (!(Scp.Pending & (1U << MTK_HUB_PIN_ACK)) && Scp.AckCount) {
        MboxMem[MTK_HUB_PIN_ACK * 2] = Get(Scp.Ack[0]);
        MboxMem[MTK_HUB_PIN_ACK * 2 + 1] = Get(Scp.Ack[0] + 4);
        for (unsigned I = 1; I < Scp.AckCount; ++I) memcpy(Scp.Ack[I - 1], Scp.Ack[I], MTK_HUB_ACK_BYTES);
        Scp.AckCount--;
        Scp.Pending |= 1U << MTK_HUB_PIN_ACK;
        Scp.Latch = TRUE;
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
        Scp.Latch = TRUE;
    }
}

static void QueueNotify(UCHAR Type, UCHAR Cmd, const LONG *Values)
{
    UCHAR *F;
    CHECK(Scp.NotifyCount < 8);
    if (Scp.NotifyCount >= 8) return;
    F = Scp.Notify[Scp.NotifyCount++];
    memset(F, 0, MTK_HUB_NOTIFY_BYTES);
    Header(F, Cmd == MtkHubNotifyList ? Scp.ListSequence : Scp.Sequence++,
           Type, Cmd, Cmd == MtkHubNotifyList ? 4 : 20);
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
    if (Scp.DropLists) { Scp.DropLists--; return; }
    for (unsigned I = 0; I < sizeof(ListEntries) / sizeof(ListEntries[0]); ++I) {
        if (Scp.LegacyList && I >= 20) continue;
        if (ListEntries[I].Type == Scp.OmitType) continue;
        if (Scp.OnlyUnsupported && I != 0) continue;
        if (Scp.NoDeviceOrientation && ListEntries[I].Type == MtkHubDeviceOrientation) continue;
        if (ListEntries[I].Type == MtkHubLight && Scp.ListRequests <= Scp.OmitLightLists) continue;
        if (ListEntries[I].Type == MtkHubProximity && Scp.ListRequests <= Scp.OmitProximityLists) continue;
        if (Scp.PartialOrientationLists) {
            const BOOLEAN Orientation = ListEntries[I].Type == MtkHubDeviceOrientation;
            if (Orientation != (Scp.ListRequests >= Scp.PartialOrientationLists)) continue;
        }
        UCHAR *E = Ring + MTK_HUB_RING_HEADER + Bytes;
        memset(E, 0, MTK_HUB_LIST_ENTRY_BYTES);
        E[0] = Scp.OnlyUnsupported ? 34 : ListEntries[I].Type;
        Put(E + 4, Scp.EmptyList || Scp.ZeroGainType == E[0] ? 0 : ListEntries[I].Gain);
        for (unsigned C = 0; C < 15 && ListEntries[I].Name[C]; ++C) E[8 + C] = (UCHAR)ListEntries[I].Name[C];
        for (unsigned C = 0; C < 15 && ListEntries[I].Vendor[C]; ++C) E[24 + C] = (UCHAR)ListEntries[I].Vendor[C];
        if (Scp.Zts && E[0] == 6) memcpy(E + 8, "zts8032", 8);
        if (Scp.WrongPrivateNames && E[0] >= 55 && E[0] <= 57) E[8] = '!';
        Bytes += MTK_HUB_LIST_ENTRY_BYTES;
    }
    if (Scp.IncludeExtraTypes) {
        for (UCHAR Type = 1; Type < MTK_HUB_TYPE_LIMIT; ++Type) {
            unsigned Index = 0;
            while (Index < ARRAYSIZE(ListEntries) && ListEntries[Index].Type != Type) ++Index;
            if (Index < ARRAYSIZE(ListEntries)) continue;
            UCHAR *Entry = Ring + MTK_HUB_RING_HEADER + Bytes;
            memset(Entry, 0, MTK_HUB_LIST_ENTRY_BYTES);
            Entry[0] = Type;
            Put(Entry + 4, 10);
            memcpy(Entry + 8, "extra", 6);
            Bytes += MTK_HUB_LIST_ENTRY_BYTES;
        }
    }
    Put(Ring + 4, Bytes);
    {
        LONG Values[5] = { (LONG)Bytes, 0, 0, 0, 0 };
        if (Scp.InjectStaleList) {
            LONG Old[5] = { MTK_HUB_LIST_ENTRY_BYTES, 0, 0, 0, 0 };
            Scp.InjectStaleList = FALSE;
            --Scp.ListSequence;
            QueueNotify(0, MtkHubNotifyList, Old);
            ++Scp.ListSequence;
            QueueNotify(MtkHubAccelerometer, MtkHubNotifyList, Old);
        }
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
    if (Scp.DelayReplies) Scp.AckDue = TRUE;
    else QueueAck(F[0], Type, Cmd, 0);
}

static void Doorbell(ULONG Bits)
{
    /* RV55_A 0x1d338 / 0x1d516 exchange the same last-host word
     * before checking the modulo-256 delta. READY can resynchronise. */
    const BOOLEAN ControlPin = Bits == (1U << MTK_HUB_PIN_CONTROL);
    const ULONG Word = MboxMem[ControlPin ? 0 : MTK_HUB_PIN_NOTIFY_OUT * 2];
    const UCHAR Previous = Scp.HostSequence;
    Scp.HostSequence = (UCHAR)Word;
    if ((UCHAR)(Scp.HostSequence - Previous) != 1 &&
        (ControlPin || (UCHAR)(Word >> 16) != MtkHubNotifyReady)) {
        ++Scp.SequenceErrors;
        return;
    }
    if (ControlPin) Control();
    if (Bits & (1U << MTK_HUB_PIN_NOTIFY_OUT)) {
        UCHAR F[MTK_HUB_NOTIFY_BYTES];
        for (unsigned W = 0; W < 7; ++W) Put(F + W * 4, MboxMem[MTK_HUB_PIN_NOTIFY_OUT * 2 + W]);
        CHECK(F[4] == MtkHubCrc8(F, 4) && F[1] == 0);
        if (F[2] == MtkHubNotifyReady) {
            CHECK(F[0] == 0);
            Scp.Readies++;
            if (Scp.ReadyDelay) Scp.ReadyDue = Tick + Scp.ReadyDelay;
            else if (!Scp.NoReady) QueueNotify(0, MtkHubNotifyReady, NULL);
        }
        else if (F[2] == MtkHubNotifyList) {
            Scp.ListSequence = F[0];
            if (Scp.DelayReplies) Scp.ListDue = TRUE;
            else AnswerList();
        }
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
    ULONGLONG Counter;
    MtkSnsReadCounter(&Counter);
    LONG Values[5] = { Write, (LONG)(ULONG)Scp.ScpNs, (LONG)(ULONG)((ULONGLONG)Scp.ScpNs >> 32),
                       (LONG)(ULONG)Counter, (LONG)(ULONG)(Counter >> 32) };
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

static const WCHAR AwakeName[] = L"\\\\?\\mock-scp-awake\0";

static CONFIGRET WINAPI TestAwakeInterfaces(LPGUID Guid, DEVINSTID_W Instance, PZZWSTR Buffer,
                                            ULONG Count, ULONG Flags)
{
    CHECK(!Instance && Flags == CM_GET_DEVICE_INTERFACE_LIST_PRESENT &&
        !memcmp(Guid, &GUID_DEVINTERFACE_MTK_SCP_AWAKE, sizeof(*Guid)));
    CHECK(Count >= ARRAYSIZE(AwakeName) && Depth == 1);
    if (AwakeAvailable) memcpy(Buffer, AwakeName, sizeof(AwakeName));
    else Buffer[0] = Buffer[1] = 0;
    return CR_SUCCESS;
}

static NTSTATUS MockAwakeTargetCreate(PWDF_DRIVER_GLOBALS Globals, WDFDEVICE Device, PWDF_OBJECT_ATTRIBUTES A,
                                      WDFIOTARGET *Target)
{
    (void)Globals;
    CHECK(Device == DEV && !A && !AwakeCreated && Depth == 1);
    AwakeCreated = TRUE;
    *Target = AWAKE_TARGET;
    return STATUS_SUCCESS;
}

static NTSTATUS MockAwakeTargetOpen(PWDF_DRIVER_GLOBALS Globals, WDFIOTARGET Target, PWDF_IO_TARGET_OPEN_PARAMS P)
{
    (void)Globals;
    CHECK(Target == AWAKE_TARGET && AwakeCreated && !AwakeOpened &&
          P->Type == WdfIoTargetOpenByName && P->DesiredAccess == GENERIC_WRITE);
    CHECK(P->ShareAccess == (FILE_SHARE_READ | FILE_SHARE_WRITE) &&
          P->TargetDeviceName.Length == sizeof(AwakeName) - 2 * sizeof(WCHAR));
    if (!NT_SUCCESS(AwakeOpenFailure)) return AwakeOpenFailure;
    AwakeOpened = TRUE;
    return STATUS_SUCCESS;
}

static VOID MockAwakeTargetClose(PWDF_DRIVER_GLOBALS Globals, WDFIOTARGET Target)
{
    (void)Globals;
    CHECK(Target == AWAKE_TARGET && AwakeCreated && AwakeOpened && Depth == 1);
    AwakeOpened = FALSE;
    AwakeHeld = FALSE;  /* the SPM file cleanup revokes an outstanding vote */
}

static NTSTATUS MockAwakeIoctl(PWDF_DRIVER_GLOBALS Globals, WDFIOTARGET Target, WDFREQUEST Request, ULONG Code,
                              PWDF_MEMORY_DESCRIPTOR Input, PWDF_MEMORY_DESCRIPTOR Output,
                              PWDF_REQUEST_SEND_OPTIONS Options, PULONG_PTR Returned)
{
    (void)Globals;
    CHECK(Target == AWAKE_TARGET && AwakeOpened && !Request && !Input && !Output && !Returned && Depth == 1);
    CHECK(Options && Options->Timeout == WDF_REL_TIMEOUT_IN_MS(SNS_AWAKE_IO_MS));
    if (Code == IOCTL_MTK_SCP_AWAKE_ACQUIRE) {
        CHECK(!AwakeHeld);
        if (!NT_SUCCESS(AwakeAcquireFailure)) return AwakeAcquireFailure;
        AwakeHeld = TRUE;
        ++AwakeAcquires;
        return STATUS_SUCCESS;
    }
    CHECK(Code == IOCTL_MTK_SCP_AWAKE_RELEASE && AwakeHeld);
    ++AwakeReleases;
    if (!NT_SUCCESS(AwakeReleaseFailure)) return AwakeReleaseFailure;
    AwakeHeld = FALSE;
    return STATUS_SUCCESS;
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
    if (Target == &MboxMem[MTK_HUB_MBOX_SET / 4]) {
        if (Scp.NotifyBlocksAck && !(Scp.Pending & (1U << MTK_HUB_PIN_NOTIFY_IN))) return 0;
        return Scp.Busy;
    }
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
    if (Target == &CfgMem[MTK_HUB_CFG_SPM_CLEAR / 4]) { CHECK(Value == 1); SpmClears++; Scp.Latch = FALSE; return; }
    if (Target == &MboxMem[MTK_HUB_MBOX_SET / 4]) { CHECK(Depth == 1 && AwakeHeld); Doorbell((ULONG)Value); return; }
    if (Target == &MboxMem[MTK_HUB_MBOX_CLR / 4]) { CHECK(!Scp.Latch); Scp.Pending &= ~(ULONG)Value; Load(); return; }
    *(ULONG *)Target = (ULONG)Value;
}

static PVOID MockContext(PWDF_DRIVER_GLOBALS Gl, WDFOBJECT O, PCWDF_OBJECT_CONTEXT_TYPE_INFO I)
{
    (void)Gl;
    if (O == (WDFOBJECT)DEV) { CHECK(I == WDF_GET_CONTEXT_TYPE_INFO(SNS_DEVICE)); return &DeviceContext; }
    if ((ULONG_PTR)O >= SENSOR_BASE && (ULONG_PTR)O < SENSOR_BASE + SNS_MAX_SENSORS * 0x10U) {
        CHECK(I == WDF_GET_CONTEXT_TYPE_INFO(SNS_SENSOR_CONTEXT));
        return &SensorContexts[((ULONG_PTR)O - SENSOR_BASE) / 0x10U];
    }
    CHECK(0);
    return NULL;
}
static BOOLEAN MockTimerStart(PWDF_DRIVER_GLOBALS Gl, WDFTIMER Timer, LONGLONG Due)
{
    (void)Gl;
    BOOLEAN Discovering = FALSE;
    if (DeviceContext.CatalogRefreshes)
        for (unsigned Slot = 0; Slot < DeviceContext.SensorSlots; ++Slot)
            if (!DeviceContext.Sensors[Slot].Created ||
                !MtkHubListHas(&DeviceContext.List, DeviceContext.Sensors[Slot].HubType)) Discovering = TRUE;
    const LONGLONG ExpectedDue = DeviceContext.StartupPending ? WDF_REL_TIMEOUT_IN_MS(SNS_READY_RECHECK_MS) :
        Discovering ? WDF_REL_TIMEOUT_IN_MS(500) : WDF_REL_TIMEOUT_IN_SEC(10);
    CHECK(Timer == SYNC_TIMER && Depth == 1 && Due == ExpectedDue && DeviceContext.InD0 &&
          (DeviceContext.HubUp || (DeviceContext.StartupPending && DeviceContext.ReadyRetries)));
    BOOLEAN Pending = SyncDue != 0;
    SyncDue = Due;
    return Pending;
}
static BOOLEAN MockTimerStop(PWDF_DRIVER_GLOBALS Gl, WDFTIMER Timer, BOOLEAN Wait)
{
    (void)Gl;
    CHECK(Timer == SYNC_TIMER && Wait && !Depth && !DeviceContext.InD0);
    BOOLEAN Pending = SyncDue != 0;
    SyncDue = 0;
    return Pending;
}
static NTSTATUS MockLock(PWDF_DRIVER_GLOBALS Gl, WDFWAITLOCK L, PLONGLONG T) { (void)Gl; CHECK(L == LOCK && !T && !Depth); Depth++; return STATUS_SUCCESS; }
static void RunStore(void)
{
    if (!StorePending) return;
    StorePending = FALSE;
    SnsStoreWork(STORE_WORK);
}
static VOID MockUnlock(PWDF_DRIVER_GLOBALS Gl, WDFWAITLOCK L) { (void)Gl; CHECK(L == LOCK && Depth == 1); Depth--; RunStore(); }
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
    ++StopIdleCalls;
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
    CHECK(!Config->AutomaticSerialization && Attributes->ParentObject == DEV);
    CHECK(Config->EvtWorkItemFunc == (Work == &DeviceContext.StoreWork ? SnsStoreWork : SnsServiceWork));
    *Work = Work == &DeviceContext.StoreWork ? STORE_WORK : SERVICE_WORK;
    return STATUS_SUCCESS;
}
static WDFOBJECT MockWorkParent(PWDF_DRIVER_GLOBALS Gl, WDFWORKITEM Work)
{
    (void)Gl;
    CHECK(Work == SERVICE_WORK || Work == STORE_WORK);
    return (WDFOBJECT)DEV;
}
static VOID MockWorkEnqueue(PWDF_DRIVER_GLOBALS Gl, WDFWORKITEM Work)
{
    (void)Gl;
    CHECK(Depth == 1);
    if (Work == STORE_WORK) {
        /* Its own thread: runs at once, unless a calibration needs the lock. */
        CHECK(!StorePending);
        StorePending = TRUE;
        for (unsigned Type = 0; Type < MTK_HUB_TYPE_LIMIT; ++Type) if (DeviceContext.CalDirty[Type]) return;
        RunStore();
        return;
    }
    CHECK(Work == SERVICE_WORK && !WorkEnqueued);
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
    if (!NT_SUCCESS(OpenKeyStatus)) return OpenKeyStatus;
    Opens++;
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
    CHECK(K == KEY && Type == REG_BINARY && DeviceContext.StoreState);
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
    CHECK(D == DEV && A->ContextTypeInfo == WDF_GET_CONTEXT_TYPE_INFO(SNS_SENSOR_CONTEXT) && SensorCount < SNS_MAX_SENSORS);
    if (SensorCount >= SNS_MAX_SENSORS) return STATUS_INSUFFICIENT_RESOURCES;
    if (SensorCount + 1 == CreateFailAt) {
        CreateFailAt = 0;
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    SensorCount++;
    *S = (SENSOROBJECT)(ULONG_PTR)(SENSOR_BASE + (SensorCount - 1U) * 0x10U);
    return STATUS_SUCCESS;
}
static VOID MockDeleteSensor(PWDF_DRIVER_GLOBALS Globals, WDFOBJECT Object)
{
    if (Object == AWAKE_TARGET) {
        CHECK(AwakeCreated && !AwakeOpened && !AwakeHeld);
        AwakeCreated = FALSE;
        return;
    }
    unsigned Index = (unsigned)(((ULONG_PTR)Object - SENSOR_BASE) / 0x10U);
    (void)Globals;
    CHECK(Index < SNS_MAX_SENSORS && Index + 1 == SensorCount && !Objects[Index]);
    if (Index >= SNS_MAX_SENSORS || Index + 1 != SensorCount) return;
    memset(&SensorContexts[Index], 0, sizeof(SensorContexts[Index]));
    SensorCount--;
    DeletedSensorCount++;
}

static NTSTATUS CxSensorInit(PSENSORSCX_DRIVER_GLOBALS Gl, SENSOROBJECT S, PSENSOR_CONFIG C)
{
    unsigned Index = (unsigned)(((ULONG_PTR)S - SENSOR_BASE) / 0x10U);
    (void)Gl;
    CHECK(C->Size == sizeof(*C) && C->pEnumerationList && Index < SNS_MAX_SENSORS);
    if (Index >= SNS_MAX_SENSORS) return STATUS_INSUFFICIENT_RESOURCES;
    if (SensorContexts[Index].Sensor->HubType == InitFailAt) return STATUS_INVALID_PARAMETER;
    Objects[Index] = S;
    EnumCount[Index] = C->pEnumerationList->Count;
    CHECK(SnsKeyEqual(&C->pEnumerationList->List[0].Key, &DEVPKEY_Sensor_Type) && C->pEnumerationList->List[0].Value.vt == VT_CLSID);
    CreatedType[Index] = *C->pEnumerationList->List[0].Value.puuid;
    if (SnsGuidEqual(&CreatedType[Index], &GUID_SensorType_Orientation) ||
        SnsGuidEqual(&CreatedType[Index], &GUID_SensorType_GeomagneticOrientation)) {
        /* SensorsCx queries the field list during these classes' initialization. */
        SNS_KEY_LIST Fields;
        ULONG Bytes = 0;
        BOOLEAN HasDeclination = FALSE;
        CHECK(Controller.EvtSensorGetSupportedDataFields(S, NULL, &Bytes) == STATUS_SUCCESS);
        CHECK(Bytes == SNS_KEYS_BYTES(7));
        SENSOR_PROPERTY_LIST_INIT(&Fields.List, sizeof(Fields));
        CHECK(Controller.EvtSensorGetSupportedDataFields(S, &Fields.List, &Bytes) == STATUS_SUCCESS);
        for (ULONG Field = 0; Field < Fields.List.Count; ++Field)
            HasDeclination |= SnsKeyEqual(&Fields.List.List[Field], &PKEY_SensorData_DeclinationAngle_Degrees);
        CHECK(HasDeclination);
    }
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
    CHECK(Depth == 0 && Index < SNS_MAX_SENSORS && Data->Count <= SNS_MAX_DATA);
    if (Index >= SNS_MAX_SENSORS) return;
    Reports[Index]++;
    if (CaptureBatch && SensorContexts[Index].Sensor->Kind == MtkWinAccelerometer) {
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
    AwakeAvailable = TRUE;
    AwakeCreated = AwakeOpened = AwakeHeld = FirmwareSensorReady = FALSE;
    AwakeAcquires = AwakeReleases = 0;
    AwakeOpenFailure = AwakeAcquireFailure = AwakeReleaseFailure = STATUS_SUCCESS;
    Scp.RefuseCommand = Scp.RefuseType = -1;
    Scp.ScpNs = 5000000000LL;
    memset(CfgMem, 0, sizeof(CfgMem)); memset(MboxMem, 0, sizeof(MboxMem));
    memset(AuxMem, 0x5A, sizeof(AuxMem)); memset(DataMem, 0x5A, sizeof(DataMem));
    memset(SensorContexts, 0, sizeof(SensorContexts)); memset(Reports, 0, sizeof(Reports));
    memset(DiagStore, 0, sizeof(DiagStore)); memset(Objects, 0, sizeof(Objects));
    SensorCount = CreateFailAt = InitFailAt = DeletedSensorCount = BatchCount = 0;
    CaptureBatch = FALSE;
    InterruptCreates = IdleAssignments = IdleReferences = 0;
    IdleAssigned = CanWake = WorkEnqueued = StorePending = FALSE;
    Depth = Unmaps = Opens = Closes = SpmClears = BadAccess = 0;
    DiagWrites = 0;
    Tick = 1000;
    SleepFloorMs = 0;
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

/* The original G3D1 startup had 18 valid types but only one usable
 * response in seven requests. Interleave both pins for the same profile. */
static void SharedSequenceTest(void)
{
    Fresh();
    FirmwareSensorReady = TRUE;
    Scp.LegacyList = TRUE;
    Scp.OmitLightLists = Scp.OmitProximityLists = 100;
    CHECK(Prepare() == STATUS_SUCCESS && SensorCount == 18);
    CHECK(Scp.SequenceErrors == 0 && Scp.ListSequence == 4 && DeviceContext.Diag.ListRequests == 1);
    CHECK(EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    CHECK(SnsStart(Object(MtkWinAccelerometer)) == STATUS_SUCCESS);
    for (unsigned I = 0; I < SNS_CATALOG_REFRESHES + 2; ++I) SnsSyncTimer(SYNC_TIMER);
    CHECK(Scp.SequenceErrors == 0 && !DeviceContext.Diag.AckTimeouts);
    CHECK(DeviceContext.Diag.ListRequests == 6 && DeviceContext.Diag.ListReplies == 6);
    CHECK(Scp.Enabled[MtkHubAccelerometer] && !Object(MtkWinAmbientLight) && !Object(MtkWinProximity));
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS && !AwakeHeld);
    Fresh();
    Scp.InjectStaleList = TRUE;
    CHECK(Prepare() == STATUS_SUCCESS && SensorCount == MtkWinSensorCount);
    CHECK(Scp.ListRequests == 1 && !Scp.SequenceErrors && !DeviceContext.Diag.AckTimeouts);
    CHECK(DeviceContext.Diag.OtherDropped == 2);
    /* Failed acquires and a busy transmit pin did not post a frame. */
    const UCHAR Sent = Scp.HostSequence;
    WdfWaitLockAcquire(DeviceContext.Lock, NULL);
    Scp.Busy = 1U << MTK_HUB_PIN_NOTIFY_OUT;
    CHECK(!SnsReadListReply(&DeviceContext) && DeviceContext.Link.Sequence == Sent);
    Scp.Busy = 0;
    AwakeAcquireFailure = STATUS_DEVICE_NOT_READY;
    CHECK(!NT_SUCCESS(SnsTimeSync(&DeviceContext)) && DeviceContext.Link.Sequence == Sent);
    AwakeAcquireFailure = STATUS_SUCCESS;
    CHECK(SnsReadListReply(&DeviceContext) && Scp.HostSequence == (UCHAR)(Sent + 1));
    CHECK(!Scp.SequenceErrors && !DeviceContext.ListPending && !AwakeHeld);
    WdfWaitLockRelease(DeviceContext.Lock);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS && !AwakeHeld);
}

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
    CHECK(EnumCount[Slot(MtkWinAccelerometer)] == 7 && EnumCount[Slot(MtkWinAmbientLight)] == 8 &&
          EnumCount[Slot(MtkWinProximity)] == 7 && EnumCount[Slot(MtkWinGyrometer)] == 6);
    CHECK(DeviceContext.Sensors[MtkWinAccelerometer].Model[0] == L'q' && DeviceContext.Sensors[MtkWinMagnetometer].Manufacturer[0] == L'q');
    CHECK(DeviceContext.Sensors[MtkWinAmbientLight].Model[8] == L'a' &&
          DeviceContext.Sensors[MtkWinProximity].Model[8] == L'p');
    /* Diagnostic record: magic, layout, last stage, list, one write a stage. */
    CHECK(Diag()->Magic == MTK_SENSORS_DIAG_MAGIC && Diag()->Version == MTK_SENSORS_DIAG_VERSION && Diag()->Bytes == MTK_SENSORS_DIAG_BYTES);
    CHECK(Diag()->Stage == MtkSnsStageSensors && Diag()->FailedStage == 0 && Diag()->ListCount == 29);
    CHECK(Diag()->ListMask[0] == ((1U << 1) | (1U << 2) | (1U << 3) | (1U << 4) | (1U << 5) | (1U << 8) | (1U << 9) | (1U << 10) |
                                  (1U << 11) | (1U << 14) | (1U << 16) | (1U << 17) | (1U << 18) | (1U << 22) | (1U << 23) | (1U << 15) | (1U << 19) | (1U << 20) | (1U << MtkHubDeviceOrientation) |
                                  (1U << 6) | (1U << 24) | (1U << 25) | (1U << 29) | (1U << 30)) &&
          Diag()->ListMask[1] == ((1U << 3) | (1U << 4) | (1U << 23) | (1U << 24) | (1U << 25)));
    CHECK(Diag()->DataPhys == (uint64_t)DATA_PHYS && Diag()->AuxPhys == (uint64_t)AUX_PHYS && DiagWrites >= 8);
    CHECK(!SyncDue && EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS && Scp.LogCount == 6 && SyncDue);
    CHECK(Scp.Log[5] == MtkHubUnmaskNotify && !Scp.Masked);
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
    ULONG ProbeSize;
    for (unsigned I = 0; I < DeviceContext.SensorSlots; ++I) {
        SNS_SENSOR *S = &DeviceContext.Sensors[I];
        if (!S->Created) continue;
        CHECK(SnsGetThresholds(S->Object, NULL, &ProbeSize) == STATUS_SUCCESS);
        L->AllocatedSizeInBytes = sizeof(Buffer);
        CHECK(SnsGetThresholds(S->Object, L, &Size) == STATUS_SUCCESS && Size == ProbeSize);
    }
    CHECK(SnsGetFieldProperties(Object(MtkWinAccelerometer), &PKEY_SensorData_Timestamp, NULL, &ProbeSize) == STATUS_NOT_SUPPORTED);
    CHECK(SnsGetFieldProperties(Object(MtkWinAccelerometer), &PKEY_SensorData_AccelerationY_Gs, NULL, &ProbeSize) == STATUS_SUCCESS);
    L->AllocatedSizeInBytes = sizeof(Buffer);
    CHECK(SnsGetFieldProperties(Object(MtkWinAccelerometer), &PKEY_SensorData_AccelerationY_Gs, L, &Size) == STATUS_SUCCESS && L->Count == 3 && Size == ProbeSize);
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
    Tick += 7; /* a late interrupt does not move the sample's time */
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
    CHECK(SnsStart(Object(MtkWinGeomagneticOrientation)) == STATUS_SUCCESS);
    Item(MtkHubRotationVector, MtkHubActionData, 3, Scp.ScpNs, 0, 0, 0);
    Item(MtkHubGameRotationVector, MtkHubActionData, 0, Scp.ScpNs, 0, 0, 0);
    Item(MtkHubGeomagneticRotationVector, MtkHubActionData, 3, Scp.ScpNs, 0, 0, 0);
    Notify((LONG)Scp.DataWrite); Fire();
    CHECK(Near(Value(MtkWinOrientation, 1), 0.0f) && Near(Value(MtkWinOrientation, 3), -0.7071068f) &&
          Near(Value(MtkWinOrientation, 4), 0.7071068f) && Last(MtkWinOrientation)->List[5].Value.ulVal == MTK_WIN_MAG_HIGH);
    CHECK(Last(MtkWinRelativeOrientation)->Count == 5 && Near(Value(MtkWinRelativeOrientation, 4), 0.7071068f));
    const SENSOR_COLLECTION_LIST *Orientation = Last(MtkWinOrientation);
    const SENSOR_COLLECTION_LIST *Geomagnetic = Last(MtkWinGeomagneticOrientation);
    CHECK(Orientation->Count == 7 &&
          SnsKeyEqual(&Orientation->List[6].Key, &PKEY_SensorData_DeclinationAngle_Degrees) &&
          Orientation->List[6].Value.vt == VT_R4 && Orientation->List[6].Value.fltVal == 0.0f);
    CHECK(Geomagnetic->Count == 7 &&
          SnsKeyEqual(&Geomagnetic->List[6].Key, &PKEY_SensorData_DeclinationAngle_Degrees) &&
          Geomagnetic->List[6].Value.vt == VT_R4 && Geomagnetic->List[6].Value.fltVal == 0.0f);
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
    CHECK(Depth == 0 && BadAccess == 0 && DeviceContext.Diag.Reports >= 16);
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

/* Some SCP replies contain only the sensors that have just registered.
 * A later direction reply must not discard the earlier accelerometer. */
static void PartialOrientationListTest(void)
{
    Fresh();
    Scp.PartialOrientationLists = 2;
    CHECK(Prepare() == STATUS_SUCCESS && Scp.ListRequests == 1);
    CHECK(EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    SnsSyncTimer(SYNC_TIMER);
    SENSOROBJECT Orientation = Object(MtkWinSimpleOrientation);
    CHECK(Scp.ListRequests == 2 && Object(MtkWinAccelerometer) != NULL && Orientation != NULL);
    if (!Orientation) {
        (VOID)SnsReleaseHardware(DEV, TRANSLATED);
        return;
    }
    CHECK(Diag()->ListMask[0] & (1U << MtkHubDeviceOrientation));
    CHECK(Diag()->ListMask[0] & (1U << MtkHubAccelerometer));
    CHECK(SnsStart(Object(MtkWinSimpleOrientation)) == STATUS_SUCCESS);
    Item(MtkHubDeviceOrientation, MtkHubActionData, 0, Scp.ScpNs, 2, 0, 0);
    Notify((LONG)Scp.DataWrite);
    Fire();
    CHECK(Reports[Slot(MtkWinSimpleOrientation)] == 1);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS);
}

static void LateOrientationListTest(void)
{
    Fresh();
    Scp.PartialOrientationLists = SNS_CATALOG_REFRESHES + 1U;
    CHECK(Prepare() == STATUS_SUCCESS && Scp.ListRequests == 1);
    CHECK(Object(MtkWinAccelerometer) && !Object(MtkWinSimpleOrientation));
    CHECK(EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    SENSOROBJECT Acc = Object(MtkWinAccelerometer);
    CHECK(SnsStart(Acc) == STATUS_SUCCESS);
    for (unsigned Attempt = 0; Attempt < SNS_CATALOG_REFRESHES; ++Attempt) SnsSyncTimer(SYNC_TIMER);
    SENSOROBJECT Orientation = Object(MtkWinSimpleOrientation);
    CHECK(Orientation && Object(MtkWinAccelerometer) == Acc && SensorCount == MtkWinSensorCount);
    if (Orientation) {
        CHECK(SnsStart(Orientation) == STATUS_SUCCESS);
        Item(MtkHubDeviceOrientation, MtkHubActionData, 0, Scp.ScpNs, 1, 0, 0);
        Notify((LONG)Scp.DataWrite);
        Fire();
        CHECK(Reports[Slot(MtkWinSimpleOrientation)] == 1);
    }
    CHECK(Scp.Enabled[MtkHubAccelerometer] && Scp.ListRequests == SNS_CATALOG_REFRESHES + 1U);
    SnsSyncTimer(SYNC_TIMER);
    CHECK(Scp.ListRequests == SNS_CATALOG_REFRESHES + 1U);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS);
}

/* The first SCP list can include rotation and still lack the optical sensors. */
static void LateOpticalSensorsTest(void)
{
    Fresh();
    Scp.OmitLightLists = 1;
    Scp.OmitProximityLists = 2;
    CHECK(Prepare() == STATUS_SUCCESS && Scp.ListRequests == 1);
    SENSOROBJECT Orientation = Object(MtkWinSimpleOrientation);
    CHECK(Orientation && Object(MtkWinAccelerometer) &&
          !Object(MtkWinAmbientLight) && !Object(MtkWinProximity));
    CHECK(EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    CHECK(SnsStart(Orientation) == STATUS_SUCCESS);
    SnsSyncTimer(SYNC_TIMER);
    SENSOROBJECT Light = Object(MtkWinAmbientLight);
    CHECK(Light && Scp.ListRequests == 2 && !Object(MtkWinProximity));
    if (Light) {
        const SENSOR_COLLECTION_LIST *Description = &DeviceContext.Sensors[MtkWinAmbientLight].Enumeration.List;
        CHECK(Description->Count == 8 &&
              SnsKeyEqual(&Description->List[6].Key, &DEVPKEY_Sensor_IsPrimary) &&
              Description->List[6].Value.boolVal == VARIANT_TRUE &&
              SnsKeyEqual(&Description->List[7].Key, &DEVPKEY_LightSensor_AutoBrightnessPreferred) &&
              Description->List[7].Value.boolVal == VARIANT_TRUE);
        CHECK(SnsStart(Light) == STATUS_SUCCESS);
        Item(MtkHubLight, MtkHubActionData, 3, Scp.ScpNs, 300, 0, 0);
        Notify((LONG)Scp.DataWrite);
        Fire();
        CHECK(Reports[Slot(MtkWinAmbientLight)] == 1 && Near(Value(MtkWinAmbientLight, 1), 300.0f));
    }
    SnsSyncTimer(SYNC_TIMER);
    CHECK(Scp.ListRequests == 3 && Object(MtkWinProximity) && Object(MtkWinAmbientLight) == Light);
    CHECK(Object(MtkWinSimpleOrientation) == Orientation && Scp.Enabled[MtkHubDeviceOrientation]);
    CHECK(Diag()->ListMask[0] & (1U << MtkHubLight));
    CHECK(Diag()->ListMask[0] & (1U << MtkHubProximity));
    SnsSyncTimer(SYNC_TIMER);
    CHECK(Scp.ListRequests == 3 && SyncDue == WDF_REL_TIMEOUT_IN_SEC(10));
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS);

    Fresh();
    Scp.OmitLightLists = 1U + SNS_CATALOG_REFRESHES;
    Scp.OmitProximityLists = 100;
    CHECK(Prepare() == STATUS_SUCCESS && EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    for (unsigned Attempt = 0; Attempt < SNS_CATALOG_REFRESHES; ++Attempt) SnsSyncTimer(SYNC_TIMER);
    CHECK(Scp.ListRequests == 1U + SNS_CATALOG_REFRESHES);
    CHECK(Object(MtkWinSimpleOrientation) && !Object(MtkWinAmbientLight) && !Object(MtkWinProximity));
    CHECK(SyncDue == WDF_REL_TIMEOUT_IN_SEC(10));
    Orientation = Object(MtkWinSimpleOrientation);
    CHECK(SnsStart(Orientation) == STATUS_SUCCESS);
    for (unsigned TickIndex = 0; TickIndex < 4; ++TickIndex) SnsSyncTimer(SYNC_TIMER);
    CHECK(Scp.ListRequests == 3U + SNS_CATALOG_REFRESHES && Logged(MtkHubTimeSync) == 5);
    CHECK(Object(MtkWinAmbientLight) && !Object(MtkWinProximity) && !Scp.Enabled[MtkHubProximity]);
    CHECK(Object(MtkWinSimpleOrientation) == Orientation && Scp.Enabled[MtkHubDeviceOrientation]);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS);
}

/* Drop one catalog member at a time, including every optional type. */
static void CatalogCoverageTest(void)
{
    for (unsigned Missing = 0; Missing < MtkWinSensorCount; ++Missing) {
        Fresh();
        UCHAR Type = SnsKinds[Missing].HubType;
        Scp.OmitType = Type;
        CHECK(Prepare() == STATUS_SUCCESS && SensorCount == MtkWinSensorCount - 1U);
        CHECK(!Object((MTK_WIN_SENSOR)Missing) && !Scp.Enabled[Type]);
        CHECK(EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
        const MTK_WIN_SENSOR Other = Missing == MtkWinAccelerometer ? MtkWinGyrometer : MtkWinAccelerometer;
        SENSOROBJECT Existing = Object(Other);
        CHECK(SnsStart(Existing) == STATUS_SUCCESS);
        Scp.OmitType = 0;
        SnsSyncTimer(SYNC_TIMER);
        CHECK(Object(Other) == Existing && Scp.Enabled[SnsKinds[Other].HubType]);
        CHECK(SensorCount == MtkWinSensorCount && Object((MTK_WIN_SENSOR)Missing));
        CHECK(Diag()->CreatedByType[Type / 32U] & SnsTypeBit(Type));
        CHECK(SyncDue == WDF_REL_TIMEOUT_IN_SEC(10) && !Scp.Enabled[Type]);
        CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS && !AwakeHeld && !BadAccess);
    }

    Fresh();
    Scp.ZeroGainType = MtkHubLight;
    CHECK(Prepare() == STATUS_SUCCESS && SensorCount == MtkWinSensorCount - 1U);
    CHECK(!Object(MtkWinAmbientLight) && Diag()->ZeroGainMask[0] == (1U << MtkHubLight));
    CHECK(EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    Scp.ZeroGainType = 0;
    SnsSyncTimer(SYNC_TIMER);
    CHECK(Object(MtkWinAmbientLight) && Diag()->ListReplies == Diag()->ListRequests);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS);
}

static void ExtraHubTypesTest(void)
{
    Fresh();
    Scp.IncludeExtraTypes = TRUE;
    CHECK(Prepare() == STATUS_SUCCESS && SensorCount == SNS_MAX_SENSORS);
    CHECK(EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    CHECK(DeviceContext.SensorSlots == SNS_MAX_SENSORS && Scp.ListRequests == 1);
    for (UCHAR Type = 1; Type < MTK_HUB_TYPE_LIMIT; ++Type) {
        SNS_SENSOR *S = SnsByHubType(&DeviceContext, Type);
        CHECK(S && S->HubType == Type && SnsFromObject(S->Object) == S);
        if (!S || S->Kind != MtkWinHubCustom) continue;
        CHECK(S->UniqueId.Data4[6] == 0x42 && S->UniqueId.Data4[7] == Type);
        CHECK(S->SubTypeGuid.Data4[6] == 0x43 && S->SubTypeGuid.Data4[7] == Type);
        CHECK(SnsStart(S->Object) == STATUS_SUCCESS && Scp.Enabled[Type]);
        Item(Type, MtkHubActionData, 3, Scp.ScpNs, 25, -15, 3);
    }
    Notify((LONG)Scp.DataWrite);
    Fire();
    for (UCHAR Type = 1; Type < MTK_HUB_TYPE_LIMIT; ++Type) {
        SNS_SENSOR *S = SnsByHubType(&DeviceContext, Type);
        if (!S || S->Kind != MtkWinHubCustom) continue;
        unsigned Index = (unsigned)(((ULONG_PTR)S->Object - SENSOR_BASE) / 0x10U);
        CHECK(Reports[Index] == 1 && LastData[Index].List.Count == 7);
        CHECK(Near(LastData[Index].List.List[1].Value.fltVal, 2.5f));
        CHECK(Near(LastData[Index].List.List[2].Value.fltVal, -1.5f));
        CHECK(DeviceContext.Diag.ReportedByType[Type / 32U] & SnsTypeBit(Type));
    }
    CHECK(!Scp.Enabled[MtkHubLight] && !Scp.Enabled[MtkHubProximity]);
    CHECK(SnsD0Exit(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS && !Scp.Enabled[68]);
    CHECK(EnterD0(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS && Scp.Enabled[68]);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS);
    for (UCHAR Type = 1; Type < MTK_HUB_TYPE_LIMIT; ++Type) CHECK(!Scp.Enabled[Type]);
}

static void NoDeviceOrientationTest(void)
{
    Fresh();
    Scp.NoDeviceOrientation = TRUE;
    CHECK(Prepare() == STATUS_SUCCESS && SensorCount == MtkWinSensorCount - 1);
    CHECK(Object(MtkWinAccelerometer) && !Object(MtkWinSimpleOrientation));
    CHECK(EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    for (unsigned Attempt = 0; Attempt <= SNS_CATALOG_REFRESHES; ++Attempt) SnsSyncTimer(SYNC_TIMER);
    CHECK(Scp.ListRequests == 1U + SNS_CATALOG_REFRESHES);
    CHECK(SensorCount == MtkWinSensorCount - 1 && !Object(MtkWinSimpleOrientation));
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS);
}

static void PowerTest(void)
{
    /* Calibration items update the blob; the next record stores it. */
    Item(1, MtkHubActionBias, 3, Scp.ScpNs, 1, 2, 3);
    Notify((LONG)Scp.DataWrite); Fire();
    CHECK(DeviceContext.CalDirty[1] && DeviceContext.Cal[1][0] == 1 && DeviceContext.Cal[1][4] == 2 && DeviceContext.Cal[1][12] == 0x1C);
    Scp.LogCount = 0;
    CHECK(SnsD0Exit(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS);
    CHECK(Scp.Masked && !Scp.Enabled[1] && !Scp.Enabled[5] && Logged(MtkHubMaskNotify) == 1 && Scp.Log[Scp.LogCount - 1] == MtkHubMaskNotify);
    CHECK(CalBytes[1] == 24 && CalStore[1][0] == 1 && CalStore[1][8] == 3 && CalStore[1][12] == 0x1C && !CalBytes[8] && !DeviceContext.CalDirty[1]);
    CHECK(Diag()->Stage == MtkSnsStageDx && DeviceContext.Diag.EnabledMask == 0);
    Scp.LogCount = 0;
    CHECK(EnterD0(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS);
    CHECK(Scp.Log[0] == MtkHubUnmaskNotify && Scp.Log[1] == MtkHubTimeSync && !Scp.Masked && Scp.Enabled[1] && Scp.Enabled[5] && Scp.Enabled[8] && !Scp.Enabled[4]);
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
    /* A message sent on the freed pin keeps its wake. */
    Notify((LONG)Scp.DataWrite); Notify((LONG)Scp.DataWrite);
    WdfWaitLockAcquire(DeviceContext.Lock, NULL);
    CHECK(SnsPoll(&DeviceContext) && Scp.Pending == 1U << MTK_HUB_PIN_NOTIFY_IN && Scp.Latch);
    WdfWaitLockRelease(DeviceContext.Lock);
    Fire();
    CHECK(!Scp.Pending && !Scp.Latch);
    /* A stale acknowledgement is ignored, the matching one completes. */
    Scp.StaleOnce = TRUE;
    CHECK(SnsSetInterval(Object(MtkWinAccelerometer), 50) == STATUS_SUCCESS && Scp.Period[1] == 50000000ULL);
    /* A refusal is repeated like any other failure, then reported. */
    Scp.RefuseCommand = MtkHubEnable; Scp.RefuseStatus = -22;
    CHECK(SnsStart(Object(MtkWinGyrometer)) == STATUS_DEVICE_PROTOCOL_ERROR && !DeviceContext.Sensors[MtkWinGyrometer].Started &&
          DeviceContext.Diag.LastFirmwareStatus == -22 && DeviceContext.Diag.Refused == 11);
    Scp.RefuseCommand = -1;
    /* Lost acknowledgements: eleven sends 100 ms apart, each with a new sequence. */
    {
        ULONGLONG Start = Tick;
        unsigned Controls = Scp.Controls;
        Scp.DropAcks = 11;
        CHECK(SnsStart(Object(MtkWinGyrometer)) == STATUS_IO_TIMEOUT && Scp.Controls == Controls + 11 &&
              Tick - Start >= 1100 && Tick - Start < 1150 && DeviceContext.Diag.AckTimeouts == 11);
    }
    /* A busy mailbox is not overwritten. */
    {
        unsigned Controls = Scp.Controls;
        Scp.Busy = 1U << MTK_HUB_PIN_CONTROL;
        CHECK(SnsStart(Object(MtkWinGyrometer)) == STATUS_DEVICE_BUSY && Scp.Controls == Controls);
        Scp.Busy = 0;
    }
    /* Release: everything enabled is disabled, calibration kept, key closed. */
    Scp.LogCount = 0;
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS);
    for (unsigned Type = 0; Type < MTK_HUB_TYPE_LIMIT; ++Type) CHECK(!Scp.Enabled[Type]);
    CHECK(Unmaps == 4 && Opens == Closes && !DeviceContext.StoreState && Diag()->Stage == MtkSnsStageReleased && !DeviceContext.HubUp && Depth == 0 && BadAccess == 0);
}

static void AwakeTransportTest(void)
{
    Fresh();
    AwakeAvailable = FALSE;
    CHECK(Prepare() == STATUS_SUCCESS && DeviceContext.StartupPending && !Scp.Readies && !AwakeAcquires);
    CHECK(DeviceContext.Diag.AwakeOpenStatus == STATUS_DEVICE_NOT_READY &&
          !DeviceContext.Diag.AwakeAcquireRequests && DeviceContext.Diag.AwakeErrors == 1);
    CHECK(EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS && SyncDue);
    AwakeAvailable = TRUE;
    SyncDue = 0;
    SnsSyncTimer(SYNC_TIMER);
    CHECK(Scp.Readies == 1 && DeviceContext.HubUp && Object(MtkWinSimpleOrientation));
    CHECK(AwakeAcquires == AwakeReleases && AwakeAcquires == DeviceContext.Diag.AwakeTransactions &&
          AwakeAcquires == DeviceContext.Diag.AwakeAcquireRequests && !AwakeHeld);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS && !AwakeCreated && !AwakeHeld);
    Fresh();
    AwakeOpenFailure = (NTSTATUS)0x80070005; /* E_ACCESSDENIED from UMDF */
    CHECK(Prepare() == AwakeOpenFailure && !Scp.Readies && !AwakeCreated);
    CHECK(Diag()->AwakeOpenStatus == AwakeOpenFailure && !Diag()->AwakeAcquireRequests);
    Fresh();
    AwakeAcquireFailure = STATUS_IO_TIMEOUT;
    CHECK(Prepare() == STATUS_SUCCESS && !Scp.Readies && !AwakeAcquires && !AwakeCreated);
    CHECK(Diag()->AwakeOpenStatus == STATUS_SUCCESS && Diag()->AwakeAcquireStatus == STATUS_IO_TIMEOUT &&
          Diag()->AwakeAcquireRequests == 1);
    CHECK(EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS && DeviceContext.ReadyRetries == SNS_READY_RETRIES);
    for (unsigned Attempt = 0; Attempt < SNS_READY_RETRIES; ++Attempt) {
        SyncDue = 0;
        SnsSyncTimer(SYNC_TIMER);
    }
    CHECK(!SyncDue && !DeviceContext.ReadyRetries && !AwakeCreated);
    CHECK(DeviceContext.Diag.AwakeErrors == SNS_READY_RETRIES + 1U);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS);
    Fresh();
    /* On the tablet UMDF translated the first SHARE_MEMORY vote timeout
     * to ERROR_SEM_TIMEOUT after firmware had already completed READY. */
    FirmwareSensorReady = TRUE;
    Scp.NoReady = TRUE;
    AwakeAcquireFailure = HRESULT_FROM_WIN32(ERROR_SEM_TIMEOUT);
    CHECK(Prepare() == STATUS_SUCCESS && DeviceContext.StartupPending && !SensorCount);
    CHECK(Diag()->FailedStage == MtkSnsStageShare && Diag()->FailedStatus == STATUS_IO_TIMEOUT &&
          Diag()->AwakeAcquireStatus == (NTSTATUS)0x80070079 && !AwakeCreated);
    CHECK(EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    AwakeAcquireFailure = STATUS_SUCCESS;
    SnsSyncTimer(SYNC_TIMER);
    CHECK(DeviceContext.HubUp && SensorCount == MtkWinSensorCount && Scp.Readies == 0);
    CHECK(AwakeAcquires == AwakeReleases && !AwakeHeld);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS);

    Fresh();
    AwakeReleaseFailure = STATUS_IO_TIMEOUT;
    CHECK(Prepare() == STATUS_SUCCESS && DeviceContext.HubUp && Scp.Readies == 1);
    CHECK(Scp.Shares == 2 && AwakeAcquires == AwakeReleases && !AwakeHeld && !AwakeCreated);
    CHECK(Diag()->AwakeReleaseStatus == STATUS_IO_TIMEOUT && Diag()->AwakeErrors == AwakeReleases);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS);
}

/* A PnP restart replaces the driver object, not the firmware. Reproduce the
 * retained SCP mask seen when the previous device exited D0. */
static void ReopenMaskedHubTest(void)
{
    Fresh();
    FirmwareSensorReady = TRUE;
    Scp.LegacyList = TRUE;
    Scp.OmitLightLists = Scp.OmitProximityLists = 100;
    CHECK(Prepare() == STATUS_SUCCESS && EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    CHECK(SensorCount == 18 && SnsStart(Object(MtkWinAccelerometer)) == STATUS_SUCCESS);
    CHECK(SnsD0Exit(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS);
    BOOLEAN Mask = Scp.Masked;
    CHECK(Mask);
    Fresh();
    FirmwareSensorReady = TRUE;
    Scp.Masked = Mask;
    Scp.LegacyList = TRUE;
    Scp.OmitLightLists = Scp.OmitProximityLists = 100;
    CHECK(Prepare() == STATUS_SUCCESS && SensorCount == 18);
    CHECK(EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    CHECK(!Scp.Masked && Logged(MtkHubUnmaskNotify) == 1 && !AwakeHeld);
    CHECK(SnsStart(Object(MtkWinAccelerometer)) == STATUS_SUCCESS);
    if (!Scp.Masked) {
        Item(1, MtkHubActionData, 3, Scp.ScpNs, 1000, 0, 0);
        Notify((LONG)Scp.DataWrite);
        Fire();
    }
    CHECK(Reports[Slot(MtkWinAccelerometer)] == 1 && !Object(MtkWinAmbientLight));
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS && !Depth && !BadAccess);
}

static void AwakeReplyWindowTest(void)
{
    Fresh();
    FirmwareSensorReady = Scp.DelayReplies = TRUE;
    Scp.Masked = TRUE;
    Scp.DropLists = 1;
    CHECK(Prepare() == STATUS_SUCCESS && Scp.ListRequests == 2 && !DeviceContext.Diag.AckTimeouts);
    Scp.RefuseCommand = MtkHubUnmaskNotify;
    Scp.RefuseStatus = -16;
    CHECK(EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS && Scp.Masked);
    Scp.RefuseCommand = -1;
    SnsSyncTimer(SYNC_TIMER);
    CHECK(!Scp.Masked && !DeviceContext.UnmaskAttempts && SyncDue);
    CHECK(SnsStart(Object(MtkWinAmbientLight)) == STATUS_SUCCESS);
    CHECK(AwakeAcquires == AwakeReleases && !AwakeHeld);
    Item(MtkHubLight, MtkHubActionData, 3, Scp.ScpNs, 150, 0, 0);
    Notify((LONG)Scp.DataWrite);
    Fire();
    const unsigned Written = DiagWrites;
    for (unsigned I = 0; I < 100; ++I) {
        Scp.ScpNs += 1000000000LL;
        Item(MtkHubLight, MtkHubActionData, 3, Scp.ScpNs, (I & 1) ? 150 : 850, 0, 0);
        Notify((LONG)Scp.DataWrite);
        Fire();
    }
    CHECK(Reports[Slot(MtkWinAmbientLight)] == 101 && DiagWrites == Written);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS && !AwakeHeld && !Depth && !BadAccess);
}

static void StartupReadyTest(void)
{
    Fresh();
    Scp.ReadyDelay = 7;
    CHECK(Prepare() == STATUS_SUCCESS && DeviceContext.HubUp && Scp.Readies == 1);
    CHECK(Diag()->ReadyWaitMs >= 7 && AwakeAcquires == AwakeReleases && !AwakeHeld);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS);
    Fresh();
    FirmwareSensorReady = TRUE;
    Scp.NoReady = TRUE;
    CHECK(Prepare() == STATUS_SUCCESS && DeviceContext.HubUp && Scp.Readies == 0 && Scp.Shares == 2);
    CHECK(Object(MtkWinSimpleOrientation) && Diag()->ReadyWaitMs == 0);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS);
}

static void FailureTest(void)
{
    ULONGLONG Start;
    Fresh();
    Scp.Busy = 1U << MTK_HUB_PIN_NOTIFY_OUT;
    Start = Tick;
    DebugLines = 0;
    CHECK(Prepare() == STATUS_SUCCESS && DeviceContext.StartupPending && !Scp.Readies && !Scp.Controls);
    CHECK(DebugLines == 0);
    CHECK(Diag()->FailedStatus == STATUS_DEVICE_BUSY && !Unmaps);
    CHECK(Tick - Start >= SNS_BUSY_MS && Tick - Start < 100 && AwakeAcquires == 1 && AwakeReleases == 1 && !AwakeHeld);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS && Unmaps == 4);
    Fresh();
    Scp.Busy = 1U << MTK_HUB_PIN_NOTIFY_OUT;
    SleepFloorMs = 16;
    Start = Tick;
    CHECK(Prepare() == STATUS_SUCCESS && Tick - Start == 16 && !Scp.Readies);
    CHECK(Diag()->FailedStatus == STATUS_DEVICE_BUSY && AwakeAcquires == AwakeReleases && !AwakeHeld);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS);
    /* A buffered READY from before Prepare cannot start a new transport session. */
    Fresh();
    Scp.NoReady = TRUE;
    QueueNotify(0, MtkHubNotifyReady, NULL);
    Start = Tick;
    CHECK(Prepare() == STATUS_SUCCESS && Tick - Start >= SNS_PNP_READY_MS && Tick - Start < 100);
    CHECK(Scp.Readies == 1);
    CHECK(Diag()->FailedStage == MtkSnsStageReady && Diag()->FailedStatus == STATUS_DEVICE_NOT_READY &&
          Diag()->ReadyWaitMs >= SNS_PNP_READY_MS && Diag()->ReadyWaitMs < 100);
    CHECK(!Unmaps && !SensorCount && !Scp.Controls && !DeviceContext.HubUp && DeviceContext.StartupPending);
    CHECK(EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    Start = Tick;
    SnsSyncTimer(SYNC_TIMER);
    CHECK(Scp.Readies == 2 && Tick - Start >= SNS_READY_MS && !DeviceContext.HubUp && SyncDue);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS && Unmaps == 4);
    /* Without the registry key the hub still starts and nothing is stored. */
    Fresh();
    OpenKeyStatus = STATUS_ACCESS_DENIED;
    CHECK(Prepare() == STATUS_SUCCESS && DeviceContext.HubUp && !Opens && !DiagWrites && !DeviceContext.StoreState);
    OpenKeyStatus = STATUS_SUCCESS;
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS && DiagWrites);
    /* Firmware refuses SHARE_MEMORY. */
    Fresh();
    Scp.RefuseCommand = MtkHubShareMemory; Scp.RefuseStatus = -5;
    DebugLines = 0;
    CHECK(Prepare() == STATUS_DEVICE_PROTOCOL_ERROR && Diag()->FailedStage == MtkSnsStageShare && SensorCount == 0);
    CHECK(DebugLines == 1);
    /* Every acknowledgement lost. */
    Fresh();
    Scp.DropAcks = 100;
    CHECK(Prepare() == STATUS_SUCCESS && DeviceContext.StartupPending && !SensorCount &&
          Diag()->FailedStage == MtkSnsStageShare && DeviceContext.Diag.AckTimeouts == 11);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS && Unmaps == 4);
    /* A list without usable entries is asked for four times, as stock. */
    Fresh();
    Scp.EmptyList = TRUE;
    CHECK(Prepare() == STATUS_SUCCESS && DeviceContext.StartupPending &&
          Scp.ListRequests == 4 && Diag()->FailedStage == MtkSnsStageList && !SensorCount);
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
    /* A failed object must not prevent registering the remaining types. */
    Fresh();
    CreateFailAt = 3;
    CHECK(Prepare() == STATUS_SUCCESS && SensorCount == MtkWinSensorCount - 1U && DeviceContext.HubUp);
    CHECK(!Object(MtkWinMagnetometer) && Object(MtkWinHinge));
    CHECK(Diag()->LastRegistrationStatus == STATUS_INSUFFICIENT_RESOURCES &&
          Diag()->RegistrationFailed[0] == (1U << MtkHubMagnetometer));
    CHECK(EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    SnsSyncTimer(SYNC_TIMER);
    CHECK(Object(MtkWinMagnetometer) && SensorCount == MtkWinSensorCount && !Diag()->RegistrationFailed[0]);
    CHECK(Scp.ListRequests == 1 && SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS);

    Fresh();
    InitFailAt = MtkHubRotationVector;
    CHECK(Prepare() == STATUS_SUCCESS && SensorCount == MtkWinSensorCount - 1U && DeletedSensorCount == 1);
    CHECK(!Object(MtkWinOrientation) && Object(MtkWinSimpleOrientation));
    CHECK(EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    SENSOROBJECT Acc = Object(MtkWinAccelerometer);
    CHECK(SnsStart(Acc) == STATUS_SUCCESS);
    for (unsigned Attempt = 0; Attempt <= SNS_CATALOG_REFRESHES; ++Attempt) SnsSyncTimer(SYNC_TIMER);
    CHECK(DeletedSensorCount == 1 + SNS_CATALOG_REFRESHES && SyncDue == WDF_REL_TIMEOUT_IN_SEC(10));
    CHECK(Diag()->RegistrationFailed[0] == (1U << MtkHubRotationVector));
    CHECK(Diag()->LastRegistrationStatus == STATUS_INVALID_PARAMETER &&
          Diag()->LastRegistrationType == MtkHubRotationVector);
    Item(MtkHubAccelerometer, MtkHubActionData, 3, Scp.ScpNs, 1000, 0, 0);
    Notify((LONG)Scp.DataWrite);
    Fire();
    CHECK(Reports[Slot(MtkWinAccelerometer)] == 1 && Object(MtkWinAccelerometer) == Acc);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS && !Depth && !BadAccess);
}

/* A running hub in D0 with the accelerometer and the light sensor started. */
static void Running(void)
{
    Fresh();
    CHECK(Prepare() == STATUS_SUCCESS && EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    CHECK(SnsStart(Object(MtkWinAccelerometer)) == STATUS_SUCCESS && SnsStart(Object(MtkWinAmbientLight)) == STATUS_SUCCESS);
    CHECK(Scp.Enabled[MtkHubAccelerometer] && Scp.Enabled[MtkHubLight] && !DeviceContext.Masked);
}

static POWER_ACTION SystemAction;
static POWER_ACTION MockPowerAction(PWDF_DRIVER_GLOBALS Gl, WDFDEVICE D)
{
    UNREFERENCED_PARAMETER(Gl);
    CHECK(D == DEV);
    return SystemAction;
}

static void ReadyAgain(void)
{
    Scp.LogCount = 0;
    memset(Scp.Enabled, 0, sizeof(Scp.Enabled));
    Scp.DataWrite = 0;
    QueueNotify(0, MtkHubNotifyReady, NULL);
    Fire();
}

static void MissingOnRestartTest(void)
{
    Running();
    SENSOROBJECT Light = Object(MtkWinAmbientLight);
    Scp.OmitType = MtkHubLight;
    ReadyAgain();
    CHECK(Scp.Enabled[MtkHubAccelerometer] && !Scp.Enabled[MtkHubLight]);
    CHECK(Object(MtkWinAmbientLight) == Light && !(Diag()->ListMask[0] & (1U << MtkHubLight)));
    CHECK(SnsStart(Light) == STATUS_DEVICE_NOT_READY && !Logged((MtkHubLight << 8) | MtkHubEnable));
    Scp.OmitType = 0;
    SnsSyncTimer(SYNC_TIMER);
    CHECK(Object(MtkWinAmbientLight) == Light && Scp.Enabled[MtkHubLight]);
    CHECK(Logged((MtkHubAccelerometer << 8) | MtkHubEnable) == 1);
    CHECK(Logged((MtkHubLight << 8) | MtkHubEnable) == 1);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS && !BadAccess && !AwakeHeld);
}

static void OrientationAfterScpRestartTest(void)
{
    Fresh();
    Scp.NoDeviceOrientation = TRUE;
    CHECK(Prepare() == STATUS_SUCCESS && EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    for (unsigned Attempt = 0; Attempt < SNS_CATALOG_REFRESHES; ++Attempt) SnsSyncTimer(SYNC_TIMER);
    CHECK(SyncDue == WDF_REL_TIMEOUT_IN_SEC(10) && !Object(MtkWinSimpleOrientation));
    const unsigned Requests = Scp.ListRequests;
    SENSOROBJECT Acc = Object(MtkWinAccelerometer);
    CHECK(SnsStart(Acc) == STATUS_SUCCESS);
    ReadyAgain();
    CHECK(SyncDue == WDF_REL_TIMEOUT_IN_MS(500) && Scp.Enabled[MtkHubAccelerometer]);
    Scp.NoDeviceOrientation = FALSE;
    SnsSyncTimer(SYNC_TIMER);
    CHECK(Object(MtkWinSimpleOrientation) && Object(MtkWinAccelerometer) == Acc);
    CHECK(SyncDue == WDF_REL_TIMEOUT_IN_SEC(10) && Scp.ListRequests == Requests + 2U);
    CHECK(Scp.Enabled[MtkHubAccelerometer] && SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS);
}

/* Corrupt, stale and foreign acknowledgements arriving back to back do not
 * stretch a control past its 100 ms attempts. */
static void AckFloodTest(void)
{
    ULONGLONG Start;
    unsigned Controls;
    Running();
    Controls = Scp.Controls;
    Scp.DropAcks = SNS_ACK_ATTEMPTS;
    Scp.Flood = 2000;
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

/* D0 entry: whatever becomes of the unmask, the time sync and the enables
 * follow and the failure is recorded, as in transceiver_pm_notifier_call. */
static void D0UnmaskFailureTest(void)
{
    SNS_SENSOR *Acc = &DeviceContext.Sensors[MtkWinAccelerometer], *Light = &DeviceContext.Sensors[MtkWinAmbientLight];
    for (unsigned Lost = 0; Lost < 2; ++Lost) {
        Running();
        CHECK(SnsD0Exit(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS && Scp.Masked && !Acc->Enabled && !SyncDue);
        Scp.LogCount = 0;
        if (Lost) Scp.DropAcks = SNS_ACK_ATTEMPTS;
        else { Scp.RefuseCommand = MtkHubUnmaskNotify; Scp.RefuseStatus = -16; }
        CHECK(EnterD0(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS && Logged(MtkHubUnmaskNotify) == SNS_ACK_ATTEMPTS);
        CHECK(Scp.Log[SNS_ACK_ATTEMPTS] == MtkHubTimeSync && Scp.LogCount == SNS_ACK_ATTEMPTS + 3);
        CHECK(!DeviceContext.Masked && Acc->Enabled && Light->Enabled && SyncDue);
        CHECK(Diag()->Stage == MtkSnsStageD0 &&
              Diag()->StageStatus == (Lost ? STATUS_IO_TIMEOUT : STATUS_DEVICE_PROTOCOL_ERROR));
        Scp.RefuseCommand = -1;
        CHECK(SnsD0Exit(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS && EnterD0(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS);
        CHECK(!Scp.Masked && Scp.Enabled[MtkHubLight] && Diag()->StageStatus == STATUS_SUCCESS);
        CHECK(Depth == 0 && BadAccess == 0);
    }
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
 * and is recorded; the next READY starts over and samples flow again. */
static void RestartShareFailureTest(void)
{
    SNS_SENSOR *Acc = &DeviceContext.Sensors[MtkWinAccelerometer], *Light = &DeviceContext.Sensors[MtkWinAmbientLight];
    Running();
    Scp.RefuseCommand = MtkHubShareMemory; Scp.RefuseStatus = -5;
    ReadyAgain();
    CHECK(Logged(MtkHubShareMemory) == SNS_ACK_ATTEMPTS && Logged(0x100U | MtkHubEnable) == 0);
    CHECK(Acc->Started && !Acc->Enabled && Light->Started && !Light->Enabled && DeviceContext.Diag.EnabledMask == 0);
    CHECK(Diag()->Stage == MtkSnsStageShare && Diag()->StageStatus == STATUS_DEVICE_PROTOCOL_ERROR);
    Scp.RefuseCommand = -1;
    ReadyAgain();
    CHECK(Logged(MtkHubShareMemory) == 2 && Logged(MtkHubTimeSync) == 1 && Scp.ListRequests == 2);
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

static void SyncAfter10s(void)
{
    CHECK(SyncDue);
    Tick += 10000;
    SyncDue = 0;
    SnsSyncTimer(SYNC_TIMER);
}

/* Exercise the production conversion path at the slowest useful hub
 * period with a longer client interval. Count work, not just outputs. */
static void EarlyIntervalTest(void)
{
    Fresh();
    CHECK(Prepare() == STATUS_SUCCESS && EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    SNS_SENSOR *S = &DeviceContext.Sensors[MtkWinOrientation];
    MTK_HUB_ITEM Item = {0};
    Item.Type = MtkHubRotationVector;
    Item.Action = MtkHubActionData;
    S->Report.IntervalMs = 1000;
    S->Report.Threshold[0] = 0;
    const uint64_t Period = MtkReportHubPeriodNs(S->Kind, S->Report.IntervalMs);
    CHECK(Period == 200000000ULL);
    ScaleCalls = ScaleWords = 0;
    unsigned ReportsDue = 0;
    for (unsigned I = 0; I < 1000; ++I) {
        Item.Timestamp = (I + 1) * Period;
        Item.Value[2] = (LONG)((I * 113777u) % 1600000u) - 800000;
        BOOLEAN Due = SnsConvert(&DeviceContext, S, &Item, 1);
        CHECK(Due == (I % 5U == 0));
        ReportsDue += Due;
    }
    CHECK(ReportsDue == 200 && ScaleCalls == 200 && ScaleWords == 600);
    MtkReportRestart(&S->Report);
    Item.Timestamp = 1;
    CHECK(SnsConvert(&DeviceContext, S, &Item, 1) && ScaleCalls == 201);
    /* Raw on-change input stays immediate, with no float divisions. */
    S = &DeviceContext.Sensors[MtkWinSimpleOrientation];
    Item.Type = MtkHubDeviceOrientation;
    Item.Value[0] = 1;
    CHECK(SnsConvert(&DeviceContext, S, &Item, 1));
    Item.Value[0] = 2;
    CHECK(SnsConvert(&DeviceContext, S, &Item, 2) && ScaleCalls == 201);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS);
}

static void DuplicateRequestTest(void)
{
    Fresh();
    RawRes[4].Flags = CM_RESOURCE_INTERRUPT_WAKE_HINT;
    CHECK(Prepare() == STATUS_SUCCESS && EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    SENSOROBJECT Step = Object(MtkWinStepDetector);
    SENSOROBJECT Acc = Object(MtkWinAccelerometer);
    CHECK(SnsStart(Acc) == STATUS_SUCCESS && SnsEnableWake(Step) == STATUS_SUCCESS);
    unsigned Ref = StopIdleCalls, Writes = DiagWrites, Controls = Scp.Controls;
    for (unsigned I = 0; I < 32; ++I) {
        CHECK(SnsStart(Acc) == STATUS_SUCCESS && SnsEnableWake(Step) == STATUS_SUCCESS);
        CHECK(SnsStop(Step) == STATUS_SUCCESS);
    }
    CHECK(StopIdleCalls == Ref && DiagWrites == Writes && Scp.Controls == Controls && IdleReferences == 1);
    CHECK(SnsStop(Acc) == STATUS_SUCCESS && SnsDisableWake(Step) == STATUS_SUCCESS);
    Ref = StopIdleCalls; Writes = DiagWrites; Controls = Scp.Controls;
    CHECK(SnsStop(Acc) == STATUS_SUCCESS && SnsDisableWake(Step) == STATUS_SUCCESS);
    CHECK(StopIdleCalls == Ref && DiagWrites == Writes && Scp.Controls == Controls && !IdleReferences);

    /* A retry after the SCP lost a subscription must still send ENABLE. */
    CHECK(SnsStart(Acc) == STATUS_SUCCESS);
    Scp.RefuseType = MtkHubAccelerometer;
    Scp.RefuseCommand = MtkHubEnable;
    Scp.RefuseStatus = -1;
    ReadyAgain();
    CHECK(!Scp.Enabled[MtkHubAccelerometer]);
    Scp.RefuseCommand = -1;
    CHECK(SnsStart(Acc) == STATUS_SUCCESS && Scp.Enabled[MtkHubAccelerometer] && IdleReferences == 1);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS && !IdleReferences);
}

/* The ISR cannot run while the control waiter holds Lock. */
static void ControlWithDataTest(void)
{
    Running();
    Scp.DelayReplies = Scp.NotifyBlocksAck = TRUE;
    Scp.LogCount = 0;
    const ULONGLONG Start = Tick;
    Scp.ScpNs += 1000000000LL;
    Item(MtkHubAccelerometer, MtkHubActionData, 3, Scp.ScpNs, 1000, 0, 0);
    Notify((LONG)Scp.DataWrite);
    SyncAfter10s();
    CHECK(Logged(MtkHubTimeSync) == 1 && !DeviceContext.Diag.AckTimeouts);
    CHECK(Tick - Start < 10000 + SNS_ACK_MS && !AwakeHeld && !Scp.Pending && WorkEnqueued);
    RunService();
    CHECK(Reports[Slot(MtkWinAccelerometer)] == 1 && DataMem[0] == Scp.DataWrite);

    /* An immediate reply may also arrive together with the last DATA. */
    Scp.DelayReplies = FALSE;
    Scp.ScpNs += 1000000000LL;
    Item(MtkHubAccelerometer, MtkHubActionData, 3, Scp.ScpNs, -1000, 0, 0);
    Notify((LONG)Scp.DataWrite);
    CHECK(SnsStart(Object(MtkWinGyrometer)) == STATUS_SUCCESS && !Scp.Pending && WorkEnqueued);
    RunService();
    CHECK(Reports[Slot(MtkWinAccelerometer)] == 2 && !Scp.SequenceErrors);

    /* A notification may hold up consumption of the previous transmit. */
    Scp.Busy = 1U << MTK_HUB_PIN_CONTROL;
    Notify((LONG)Scp.DataWrite);
    CHECK(SnsStart(Object(MtkWinMagnetometer)) == STATUS_SUCCESS && !Scp.Pending);
    Scp.Busy = 0;
    RunService();
    CHECK(SnsStop(Object(MtkWinMagnetometer)) == STATUS_SUCCESS);

    /* A lost DISABLE can leave the real producer running after close. */
    Scp.DropAcks = SNS_ACK_ATTEMPTS;
    const ULONGLONG CloseStart = Tick;
    CHECK(SnsStop(Object(MtkWinGyrometer)) == STATUS_SUCCESS && Scp.Enabled[MtkHubGyroscope]);
    CHECK(Tick - CloseStart == 2 * SNS_ACK_MS && DeviceContext.Diag.AckTimeouts == 2);
    /* No replay of the same clock packet or deferred stop on a silent hub. */
    const unsigned Before = Scp.Controls;
    SyncAfter10s();
    CHECK(Scp.Controls == Before + 1 && DeviceContext.Diag.AckTimeouts == 3 &&
          Scp.Enabled[MtkHubGyroscope] && !AwakeHeld && SyncDue);
    Scp.DropAcks = 0;
    SyncAfter10s();
    CHECK(!Scp.Enabled[MtkHubGyroscope] && Scp.Enabled[MtkHubAccelerometer]);

    /* Reopening before recovery must supersede a pending stop. */
    CHECK(SnsStart(Object(MtkWinGyrometer)) == STATUS_SUCCESS);
    Scp.DropAcks = 2;
    CHECK(SnsStop(Object(MtkWinGyrometer)) == STATUS_SUCCESS && Scp.Enabled[MtkHubGyroscope]);
    CHECK(SnsStart(Object(MtkWinGyrometer)) == STATUS_SUCCESS);
    SyncAfter10s();
    CHECK(Scp.Enabled[MtkHubGyroscope] && !DeviceContext.Sensors[MtkWinGyrometer].StopPending);
    CHECK(SnsStop(Object(MtkWinGyrometer)) == STATUS_SUCCESS);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS && !Depth && !BadAccess);
}

static void StopIsolationTest(void)
{
    Running();
    SENSOROBJECT Gyro = Object(MtkWinGyrometer);
    SENSOROBJECT Mag = Object(MtkWinMagnetometer);
    AwakeAcquireFailure = STATUS_IO_TIMEOUT;
    CHECK(SnsStart(Gyro) == STATUS_IO_TIMEOUT && !DeviceContext.Sensors[MtkWinGyrometer].StopPending);
    AwakeAcquireFailure = STATUS_SUCCESS;
    CHECK(SnsStart(Gyro) == STATUS_SUCCESS && SnsStart(Mag) == STATUS_SUCCESS);
    Scp.DropAcks = 4;
    CHECK(SnsStop(Gyro) == STATUS_SUCCESS && SnsStop(Mag) == STATUS_SUCCESS);
    CHECK(Scp.Enabled[MtkHubGyroscope] && Scp.Enabled[MtkHubMagnetometer]);
    SyncAfter10s();
    CHECK(Scp.Enabled[MtkHubGyroscope] != Scp.Enabled[MtkHubMagnetometer]);
    SyncAfter10s();
    CHECK(!Scp.Enabled[MtkHubGyroscope] && !Scp.Enabled[MtkHubMagnetometer]);
    CHECK(Scp.Enabled[MtkHubAccelerometer] && Scp.Enabled[MtkHubLight]);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS && !Depth && !BadAccess);
}

static void SharedMailboxStressTest(void)
{
    Running();
    Scp.DelayReplies = Scp.NotifyBlocksAck = TRUE;
    const unsigned Saves = DiagWrites;
    for (unsigned I = 0; I < 300; ++I) {
        Scp.ScpNs += 1000000000LL;
        Item(MtkHubAccelerometer, MtkHubActionData, 3, Scp.ScpNs, I & 1U ? -1000 : 1000, 0, 0);
        Notify((LONG)Scp.DataWrite);
        if (I % 3 == 0) Scp.StaleOnce = TRUE;
        SyncAfter10s();
        RunService();
        CHECK(!Scp.Pending && !AwakeHeld && !Scp.SequenceErrors && !DeviceContext.Diag.AckTimeouts);
    }
    CHECK(Reports[Slot(MtkWinAccelerometer)] == 300 && DiagWrites == Saves + 1);
    /* READY during the wait invalidates the old request, even when the
     * control ACK is in the same mailbox snapshot. */
    Scp.DelayReplies = FALSE;
    QueueNotify(0, MtkHubNotifyReady, NULL);
    CHECK(SnsStart(Object(MtkWinGyrometer)) == STATUS_DEVICE_NOT_READY &&
          !DeviceContext.Link.Pending && !AwakeHeld && WorkEnqueued);
    memset(Scp.Enabled, 0, sizeof(Scp.Enabled));
    Scp.DataWrite = 0;
    RunService();
    CHECK(!DeviceContext.RestartPending && !Scp.Enabled[MtkHubGyroscope] && Scp.Enabled[MtkHubAccelerometer]);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS && !Depth && !BadAccess);
}

/* timesync.c: every 10 s while awake, never while suspended. */
static void TimeSyncTest(void)
{
    Running();
    Scp.LogCount = 0;
    SyncAfter10s();
    CHECK(Scp.LogCount == 1 && Scp.Log[0] == MtkHubTimeSync && Scp.LastLength == MTK_HUB_TIME_SYNC_BYTES);
    CHECK(((ULONGLONG)Get(Scp.LastPayload + 4) << 32 | Get(Scp.LastPayload)) == Tick * 1000000ULL);
    Scp.RefuseCommand = MtkHubTimeSync; Scp.RefuseStatus = -5;
    SyncAfter10s();
    CHECK(Scp.LogCount == 1 + SNS_ACK_ATTEMPTS && SyncDue && Scp.Enabled[1] && Scp.Enabled[5]);
    Scp.RefuseCommand = -1;
    SyncAfter10s();
    CHECK(Scp.LogCount == 2 + SNS_ACK_ATTEMPTS && SyncDue);
    /* A callback that lost the race with D0 exit neither sends nor re-arms. */
    CHECK(SnsD0Exit(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS && !SyncDue);
    unsigned Controls = Scp.Controls;
    SnsSyncTimer(SYNC_TIMER);
    CHECK(!SyncDue && Scp.Controls == Controls);
    CHECK(EnterD0(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS && SyncDue);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS && !SyncDue && !BadAccess && !Depth);
}

/* D3, then the firmware boot after hibernation: a new SCP waits for READY. */
static void Hibernate(BOOLEAN Silent)
{
    const unsigned Readies = Scp.Readies;
    SystemAction = PowerActionHibernate;
    CHECK(SnsD0Exit(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS);
    memset(Scp.Enabled, 0, sizeof(Scp.Enabled));
    Scp.DataWrite = 0;
    Scp.LogCount = 0;
    Scp.NoReady = Silent;
    CHECK(EnterD0(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS && Scp.Readies == Readies + 1);
    SystemAction = PowerActionNone;
    CHECK(DeviceContext.HubUp == !Silent && DeviceContext.StartupPending == Silent && SyncDue);
    if (Silent) { CHECK(!Scp.LogCount && Diag()->FailedStage == MtkSnsStageReady); }
}

static void HibernateTest(void)
{
    /* READY answered at once, later by interrupt, or after another hibernation. */
    for (unsigned Case = 0; Case < 3; ++Case) {
        Running();
        Hibernate(Case != 0);
        if (Case == 1) ReadyAgain();
        if (Case == 2) Hibernate(FALSE);
        CHECK(Logged(MtkHubShareMemory) == 2 && Logged(MtkHubTimeSync) == 1 && SyncDue && DeviceContext.HubUp);
        CHECK(Scp.Enabled[MtkHubAccelerometer] && Scp.Enabled[MtkHubLight] && Diag()->StageStatus == STATUS_SUCCESS);
        Item(MtkHubAccelerometer, MtkHubActionData, 3, Scp.ScpNs, 1000, 0, 0);
        Notify((LONG)Scp.DataWrite);
        Fire();
        CHECK(Reports[Slot(MtkWinAccelerometer)] == 1 && SensorCount == MtkWinSensorCount);
        CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS && !BadAccess && !Depth);
    }
    /* The SCP before the hibernation had never answered. */
    Fresh();
    Scp.NoReady = TRUE;
    CHECK(Prepare() == STATUS_SUCCESS && EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS && !SensorCount);
    Hibernate(FALSE);
    CHECK(Logged(MtkHubShareMemory) == 2 && Scp.ListRequests == 1 && SensorCount == MtkWinSensorCount);
    CHECK(SnsStart(Object(MtkWinAmbientLight)) == STATUS_SUCCESS);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS && !BadAccess && !Depth);
    /* System sleep keeps the SCP running. */
    Running();
    SystemAction = PowerActionSleep;
    CHECK(SnsD0Exit(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS && EnterD0(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS);
    CHECK(Scp.Readies == 1 && Scp.Enabled[MtkHubLight]);
    SystemAction = PowerActionNone;
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS);
}

/* An asynchronous READY must still complete startup while the retry is armed. */
static void DelayedStartupTest(void)
{
    Fresh();
    Scp.NoReady = TRUE;
    CHECK(Prepare() == STATUS_SUCCESS && !SensorCount && Scp.Readies == 1);
    CHECK(EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS && SyncDue == WDF_REL_TIMEOUT_IN_MS(SNS_READY_RECHECK_MS));
    CHECK(DeviceContext.StartupPending && DeviceContext.ServiceReady && !DeviceContext.HubUp);
    /* A hub that refuses its shared memory waits for the next READY. */
    Scp.RefuseCommand = MtkHubShareMemory; Scp.RefuseStatus = -5;
    ReadyAgain();
    CHECK(DeviceContext.StartupPending && !DeviceContext.HubUp && !SensorCount && SyncDue);
    CHECK(Diag()->Stage == MtkSnsStageShare && Diag()->StageStatus == STATUS_DEVICE_PROTOCOL_ERROR &&
          Diag()->FailedStage == MtkSnsStageReady && Diag()->LastFirmwareStatus == -5);
    Scp.RefuseCommand = -1;
    ReadyAgain();
    CHECK(DeviceContext.HubUp && !DeviceContext.StartupPending && SyncDue && Scp.Readies == 1);
    CHECK(Logged(MtkHubShareMemory) == 2 && Logged(MtkHubTimeSync) == 1 && SensorCount == MtkWinSensorCount);
    CHECK(SnsStart(Object(MtkWinAccelerometer)) == STATUS_SUCCESS);
    Item(MtkHubAccelerometer, MtkHubActionData, 3, Scp.ScpNs, 1000, 0, 0);
    Notify((LONG)Scp.DataWrite);
    Fire();
    CHECK(Reports[Slot(MtkWinAccelerometer)] == 1);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS && Unmaps == 4);

    /* The device idled out: READY is the wake event and D0 entry continues. */
    Fresh();
    RawRes[4].Flags = CM_RESOURCE_INTERRUPT_WAKE_HINT;
    Scp.NoReady = TRUE;
    CHECK(Prepare() == STATUS_SUCCESS && EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS && !IdleReferences);
    CHECK(PowerPolicy.EvtDeviceArmWakeFromS0(DEV) == STATUS_SUCCESS && SnsD0Exit(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS);
    ReadyAgain();
    CHECK(!DeviceContext.HubUp && !Scp.Controls);
    CHECK(EnterD0(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS && DeviceContext.HubUp && SensorCount == MtkWinSensorCount);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS && !IdleReferences && Unmaps == 4);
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
    /* A wake request dropped while masked is disabled after the unmask. */
    CHECK(PowerPolicy.EvtDeviceArmWakeFromS0(DEV) == STATUS_SUCCESS);
    CHECK(SnsDisableWake(Step) == STATUS_SUCCESS && Scp.Enabled[MtkHubStepDetector]);
    PowerPolicy.EvtDeviceDisarmWakeFromS0(DEV);
    CHECK(!Scp.Masked && !Scp.Enabled[MtkHubStepDetector] && SnsEnableWake(Step) == STATUS_SUCCESS);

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
    CHECK(EnterD0(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS && !DeviceContext.Masked);
    CHECK(SnsDisableWake(Step) == STATUS_SUCCESS && !DeviceContext.Diag.RequestedWakeMask &&
          !Scp.Enabled[MtkHubStepDetector] && !IdleReferences);
    Scp.RefuseCommand = -1;
    CHECK(SnsD0Exit(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS && !Scp.Enabled[MtkHubStepDetector]);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS && !IdleReferences);
}

static void QuietWakeCyclesTest(void)
{
    Fresh();
    RawRes[4].Flags = CM_RESOURCE_INTERRUPT_WAKE_HINT;
    CHECK(Prepare() == STATUS_SUCCESS && EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    SENSOROBJECT Step = Object(MtkWinStepDetector);
    CHECK(SnsEnableWake(Step) == STATUS_SUCCESS);
    const ULONG Before = DiagWrites;
    for (unsigned N = 1; N <= 521; ++N) {
        CHECK(SnsArmWake(DEV) == STATUS_SUCCESS && Scp.Masked);
        CHECK(SnsD0Exit(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS && !SyncDue);
        CHECK(EnterD0(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS && !Scp.Masked);
        SnsWakeTriggered(DEV);
        SnsDisarmWake(DEV);
        CHECK(DeviceContext.Diag.Stage == MtkSnsStageD0 && Scp.Enabled[MtkHubStepDetector]);
    }
    /* First arm, first exit, and ten returns at 1,2,...,512. */
    CHECK(DiagWrites - Before == 12 && DeviceContext.Diag.WakeSignals == 521);
    CHECK(!Scp.SequenceErrors && DeviceContext.Diag.D0Exits == 521 && !AwakeHeld);
    /* An error on a non-sample cycle must still go to the registry. */
    CHECK(SnsArmWake(DEV) == STATUS_SUCCESS);
    CHECK(SnsD0Exit(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS);
    Scp.RefuseCommand = MtkHubUnmaskNotify;
    Scp.RefuseStatus = -1;
    CHECK(EnterD0(DEV, WdfPowerDeviceD3) == STATUS_SUCCESS);
    CHECK(Diag()->StageStatus == STATUS_DEVICE_PROTOCOL_ERROR && Diag()->D0Exits == 522);
    Scp.RefuseCommand = -1;
    SnsSyncTimer(SYNC_TIMER);
    CHECK(Diag()->StageStatus == STATUS_SUCCESS && !Scp.Masked);
    CHECK(SnsDisableWake(Step) == STATUS_SUCCESS);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS && !Depth && !BadAccess);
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

    // A rejected change leaves the accepted policy intact.
    Scp.RefuseType = MtkHubAccelerometer;
    Scp.RefuseCommand = MtkHubEnable;
    Scp.RefuseStatus = -1;
    CHECK(Controller.EvtSensorSetBatchLatency(Acc, 1000) == STATUS_DEVICE_PROTOCOL_ERROR &&
          DeviceContext.Sensors[MtkWinAccelerometer].BatchLatencyMs == 250 && Scp.Latency[1] == 250000000ULL);
    CHECK(SnsSetInterval(Acc, 10) == STATUS_DEVICE_PROTOCOL_ERROR &&
          DeviceContext.Sensors[MtkWinAccelerometer].Report.IntervalMs == 100);
    Scp.RefuseCommand = -1;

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
    Table[WdfDeviceGetSystemPowerActionTableIndex] = (WDFFUNC)MockPowerAction;
    Table[WdfObjectGetTypedContextWorkerTableIndex] = (WDFFUNC)MockContext;
    Table[WdfObjectDeleteTableIndex] = (WDFFUNC)MockDeleteSensor;
    Table[WdfIoTargetCreateTableIndex] = (WDFFUNC)MockAwakeTargetCreate;
    Table[WdfIoTargetOpenTableIndex] = (WDFFUNC)MockAwakeTargetOpen;
    Table[WdfIoTargetCloseTableIndex] = (WDFFUNC)MockAwakeTargetClose;
    Table[WdfIoTargetSendIoctlSynchronouslyTableIndex] = (WDFFUNC)MockAwakeIoctl;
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
    Table[WdfRegistryCloseTableIndex] = (WDFFUNC)MockClose;
    SensorscxFunctions[SensorsCxDeviceInitConfigTableIndex] = (PSENSORSCX_EXPORTED_INTERFACES)CxInitConfig;
    SensorscxFunctions[SensorsCxDeviceInitializeTableIndex] = (PSENSORSCX_EXPORTED_INTERFACES)CxInitialize;
    SensorscxFunctions[SensorsCxSensorCreateTableIndex] = (PSENSORSCX_EXPORTED_INTERFACES)CxCreate;
    SensorscxFunctions[SensorsCxSensorInitializeTableIndex] = (PSENSORSCX_EXPORTED_INTERFACES)CxSensorInit;
    SensorscxFunctions[SensorsCxSensorDataReadyTableIndex] = (PSENSORSCX_EXPORTED_INTERFACES)CxDataReady;
    SharedSequenceTest();
    BringUpTest();
    PropertyTest();
    DataTest();
    SimpleOrientationTest();
    PowerTest();
    RobustnessTest();
    AwakeTransportTest();
    StartupReadyTest();
    ReopenMaskedHubTest();
    AwakeReplyWindowTest();
    FailureTest();
    AckFloodTest();
    D0UnmaskFailureTest();
    D0EnableRefusedTest();
    RestartShareFailureTest();
    RestartEnableRefusedTest();
    DelayedStartupTest();
    HibernateTest();
    EarlyIntervalTest();
    DuplicateRequestTest();
    ControlWithDataTest();
    SharedMailboxStressTest();
    StopIsolationTest();
    TimeSyncTest();
    PartialOrientationListTest();
    LateOrientationListTest();
    LateOpticalSensorsTest();
    CatalogCoverageTest();
    ExtraHubTypesTest();
    NoDeviceOrientationTest();
    OrientationAfterScpRestartTest();
    MissingOnRestartTest();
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
    CHECK(Scp.ListRequests == 2 && SensorCount == MtkWinSensorCount);
    SnsSyncTimer(SYNC_TIMER);
    CHECK(Scp.ListRequests == 2 && SensorCount == MtkWinSensorCount);
    CHECK(Object(MtkWinBarometer) && Object(MtkWinPickup));
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS);
    Fresh();
    Scp.WrongPrivateNames = TRUE;
    CHECK(Prepare() == STATUS_SUCCESS && SensorCount == 26 && Object(MtkWinRgbw) == NULL &&
          Object(MtkWinGyroTemperature) == NULL && Object(MtkWinSar) == NULL);
    CHECK(EnterD0(DEV, WdfPowerDeviceD3Final) == STATUS_SUCCESS);
    for (unsigned Attempt = 0; Attempt < SNS_CATALOG_REFRESHES; ++Attempt) SnsSyncTimer(SYNC_TIMER);
    CHECK(SensorCount == MtkWinSensorCount && !(Diag()->CreatedMask & SnsBit(MtkWinSar)));
    CHECK(DeviceContext.Sensors[MtkWinSar].Kind == MtkWinHubCustom &&
          DeviceContext.Sensors[MtkWinSar].SubTypeGuid.Data4[6] == 0x43);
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
    ReadyAgain();
    CHECK(Scp.Enabled[57]);
    Item(57, MtkHubActionData, 3, Scp.ScpNs, 1, 0, 0);
    Notify((LONG)Scp.DataWrite);
    Fire();
    CHECK(Reports[Slot(MtkWinSar)] == 1);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS);
    Fresh();
    Scp.OnlyUnsupported = TRUE;
    CHECK(Prepare() == STATUS_SUCCESS && DeviceContext.HubUp && SensorCount == 1 && Scp.ListRequests == 1);
    CHECK(!Diag()->CreatedMask && Diag()->CreatedByType[1] == (1U << (34U - 32U)));
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS);
    Fresh();
    Scp.DropLists = 3;
    CHECK(Prepare() == STATUS_SUCCESS && SensorCount == MtkWinSensorCount && Scp.ListRequests == 4);
    CHECK(SnsReleaseHardware(DEV, TRANSLATED) == STATUS_SUCCESS);
    WakeLifecycleTest();
    QuietWakeCyclesTest();
    AccelerometerBatchTest();
    CHECK(Depth == 0);
    return (int)Failure;
}
