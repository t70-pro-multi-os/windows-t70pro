// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * MtkFm: UMDF 2 driver for the FM receiver in the MT6631/MT6635 A-die.
 *
 * The driver binds to MTK\MT6789_FM, a child of the CONN owner. It opens
 * its local I/O target by file, so every request to the supplier carries
 * the driver's own file object (MtkConnRadioIo.h). The receiver protocol of
 * FmCore.c runs over STP channel 1 of that target. The app controls the
 * receiver through MtkFmIo.h.
 *
 * Gate serialises the receiver and the default queue is sequential. Every
 * supplier request is synchronous with a deadline, so every path is bounded;
 * a long search ends early when its request is cancelled, the handle is
 * cleaned up or the device leaves D0. App WAIT_EVENT requests wait in a
 * manual queue and are completed outside Gate. A timer drains RDS and
 * samples the signal while the receiver is on.
 */
#define WIN32_NO_STATUS
#include <windows.h>
#define T70_TRACE_DRIVER "MtkFm"
#define T70_TRACE_FAILURES_ONLY
#define T70_TRACE_UMDF
#include "../Tools/T70DriverTrace.h"
#undef T70_TRACE_UMDF
#undef WIN32_NO_STATUS
#include <wdf.h>
#include <initguid.h>
#include "MtkConnRadioIo.h"
#include "MtkFmIo.h"
#include "FmCore.h"
#include "Diagnostics.h"

EVT_WDF_DRIVER_DEVICE_ADD FmDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE FmPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE FmReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY FmD0Entry;
EVT_WDF_DEVICE_D0_EXIT FmD0Exit;
EVT_WDF_DEVICE_FILE_CREATE FmFileCreate;
EVT_WDF_FILE_CLEANUP FmFileCleanup;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL FmIoctl;
EVT_WDF_TIMER FmTick;

#define FM_CHIP_MT6789 0x6789U
#define FM_CONNAC_MT6789 6U          /* stock CONNAC code of MT6789 */
#define FM_TOP_BANK 5U               /* CONN top registers in CSPI commands */
#define FM_SLACK_MS 1000U            /* added to the supplier deadlines */
#define FM_QUERY_MS 1000U
#define FM_POWER_BUDGET_MS 8000U
#define FM_TUNE_BUDGET_MS 3000U
#define FM_READY_MS 6000U            /* wait for READY after a reset */
#define FM_READY_STEP_MS 50U
#define FM_POLL_MS 150U              /* RDS drain period */
#define FM_POLL_READ_MS 20U
#define FM_SIGNAL_MS 1000U
#define FM_SIGNAL_STEP_DBM 3
#define FM_SEEK_DEFAULT_MS 10000U
#define FM_SEEK_MAX_MS 60000U
#define FM_SCAN_DEFAULT_MS 30000U
#define FM_SCAN_MAX_MS 120000U
#define FM_BAND_MIN_KHZ 76000U
#define FM_BAND_MAX_KHZ 108000U
#define FM_EVENT_SLOTS 16U
#define FM_FOLDER_MAX 260U

typedef struct {
    WDFDEVICE Device;
    WDFIOTARGET Lower;
    WDFWAITLOCK Gate;
    WDFQUEUE Waiters;
    WDFTIMER Timer;
    WDFKEY Key;
    WDFFILEOBJECT Owner;
    WDFREQUEST Current;          /* app request being served, for cancellation */
    volatile LONG Abort;         /* cleanup or D0 exit is waiting for Gate */
    BOOLEAN TargetOpen, Started, SessionOpen, SignalKnown;
    NTSTATUS LostStatus;         /* supplier status that ended the session */
    MTK_RADIO_INFO Info;
    MTK_RADIO_HANDLE Handle;
    ULONG MaxWrite;
    FM_BAND Band;
    ULONG PowerFlags;
    ULONGLONG CommandStart;
    ULONG CommandBudget;        /* whole power-on or tune, protected by Gate */
    ULONGLONG Generation;
    ULONGLONG Sequence;
    MTK_FM_EVENT Events[FM_EVENT_SLOTS];
    ULONG EventHead, EventCount;
    LONG SignalDbm;
    ULONG SignalStereo;
    ULONGLONG SignalMs;
    MTK_FM_DIAG Diag;
    UCHAR WriteBuffer[sizeof(MTK_RADIO_WRITE_HEADER) + MTK_RADIO_MAX_WRITE];
    FM_CORE Core;
} FM_DEVICE;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(FM_DEVICE, FmContext)

static HINSTANCE FmInstance;
static WCHAR FmFolder[FM_FOLDER_MAX];
static ULONG FmFolderLength;

/* ---- status --------------------------------------------------------------- */

static NTSTATUS FmNt(FM_STATUS S)
{
    switch (S) {
    case FmOk: return STATUS_SUCCESS;
    case FmTimeout: return STATUS_IO_TIMEOUT;
    case FmLinkFailed: return STATUS_IO_DEVICE_ERROR;
    case FmReset: return STATUS_CONNECTION_RESET;
    case FmProtocol: return STATUS_DEVICE_PROTOCOL_ERROR;
    case FmWrongChip: return STATUS_DEVICE_CONFIGURATION_ERROR;
    case FmNoClock: return STATUS_DEVICE_POWER_FAILURE;
    case FmNoFirmware: return STATUS_NO_SUCH_FILE;
    case FmBadFirmware: return STATUS_FILE_CORRUPT_ERROR;
    case FmCancelled: return STATUS_CANCELLED;
    case FmInvalid: return STATUS_INVALID_PARAMETER;
    case FmNotFound: return STATUS_NOT_FOUND;
    case FmNotPowered: return STATUS_INVALID_DEVICE_STATE;
    case FmDeadline: return STATUS_IO_TIMEOUT;
    default: return STATUS_INTERNAL_ERROR;
    }
}

/* The supplier ended the session: a CONN reset, a stale handle after one, or
 * a receive overflow that only CLOSE and OPEN clear. */
static BOOLEAN FmSessionLost(NTSTATUS S)
{
    return S == STATUS_CONNECTION_RESET || S == STATUS_INVALID_HANDLE || S == STATUS_DATA_OVERRUN;
}

/* ---- diagnostics ----------------------------------------------------------- */

static VOID FmDiagCollect(FM_DEVICE *D)
{
    MTK_FM_DIAG *G = &D->Diag;
    const FM_CORE *C = &D->Core;
    ULONG I;
    G->Magic = MTK_FM_DIAG_MAGIC; G->Version = MTK_FM_DIAG_VERSION; G->Size = MTK_FM_DIAG_BYTES;
    G->RomVersion = C->RomVersion; G->PatchVersion = C->PatchVersion;
    G->PatchBytes = C->PatchBytes; G->CoeffBytes = C->CoeffBytes;
    G->ReceiverId = C->ChipId; G->TopId = C->TopId; G->ConnHwId = C->ConnHwId;
    G->FrequencyKHz = C->Powered ? C->Frequency * 10U : 0;
    for (I = 0; I < FM_CORE_CLOCK_SNAPSHOT; I++) G->Clock[I] = C->Clock[I];
    G->Flags = (C->Powered ? MTK_FM_DIAG_POWERED : 0) | (C->Muted ? MTK_FM_DIAG_MUTED : 0) |
               (C->Mono ? MTK_FM_DIAG_MONO : 0) | (C->RdsOn ? MTK_FM_DIAG_RDS : 0) |
               (C->Hopped ? MTK_FM_DIAG_HOPPED : 0) | (C->Deemphasis75 ? MTK_FM_DIAG_DEEMPHASIS_75 : 0) |
               (D->SessionOpen ? MTK_FM_DIAG_SESSION : 0) | (D->TargetOpen ? MTK_FM_DIAG_TARGET : 0) |
               (D->Started ? MTK_FM_DIAG_STARTED : 0) | (D->Owner ? MTK_FM_DIAG_OWNER : 0);
    G->Commands = C->Stats.Commands; G->Timeouts = C->Stats.Timeouts;
    G->Malformed = C->Stats.Malformed; G->Oversize = C->Stats.Oversize; G->JunkBytes = C->Stats.JunkBytes;
    G->LastOpcode = C->Stats.LastOpcode; G->LastCoreStatus = C->Stats.LastStatus;
    G->RdsGroups = C->Rds.Groups; G->RdsBadBlocks = C->Rds.BadBlocks;
}

static VOID FmDiagSave(FM_DEVICE *D, BOOLEAN Flush)
{
    DECLARE_CONST_UNICODE_STRING(AttemptName, L"Attempt");
    DECLARE_CONST_UNICODE_STRING(StageName, L"Stage");
    DECLARE_CONST_UNICODE_STRING(StatusName, L"Status");
    DECLARE_CONST_UNICODE_STRING(DetailName, L"Detail");
    DECLARE_CONST_UNICODE_STRING(DiagName, L"Diag");
    FmDiagCollect(D);
    D->Diag.Writes++;
    D->Diag.TickMs = (uint32_t)GetTickCount64();
    if (!D->Key) return;
    (VOID)WdfRegistryAssignULong(D->Key, &AttemptName, D->Diag.Attempt);
    (VOID)WdfRegistryAssignULong(D->Key, &StageName, D->Diag.Stage);
    (VOID)WdfRegistryAssignULong(D->Key, &StatusName, D->Diag.Status);
    (VOID)WdfRegistryAssignULong(D->Key, &DetailName, D->Diag.Detail);
    if (NT_SUCCESS(WdfRegistryAssignValue(D->Key, &DiagName, REG_BINARY, sizeof(D->Diag), &D->Diag)) && Flush)
        (VOID)RegFlushKey((HKEY)WdfRegistryWdmGetHandle(D->Key));
}

/* A stage is about to start. The previous attempt, if still open, ended well. */
static VOID FmAttempt(FM_DEVICE *D, ULONG Stage, BOOLEAN Flush)
{
    if (D->Diag.Attempt && (D->Diag.Attempt & 0xFFU) != D->Diag.Stage) {
        D->Diag.Stage = D->Diag.Attempt & 0xFFU; D->Diag.Status = 0; D->Diag.Detail = 0;
    }
    D->Diag.Attempt = 0x100U | Stage;
    if (Flush) FmDiagSave(D, TRUE);
}

static VOID FmFinish(FM_DEVICE *D, ULONG Stage, NTSTATUS Status, ULONG Detail)
{
    D->Diag.Stage = Stage; D->Diag.Status = (uint32_t)Status; D->Diag.Detail = Detail;
    if (!NT_SUCCESS(Status) && !D->Diag.FailedStage) {
        D->Diag.FailedStage = Stage; D->Diag.FailedStatus = (uint32_t)Status; D->Diag.FailedDetail = Detail;
    }
    FmDiagSave(D, TRUE);
}

static ULONG FmCoreDetail(const FM_DEVICE *D, FM_STATUS S)
{
    return ((ULONG)S << 24) | ((D->Core.Stats.LastOpcode & 0xFFU) << 16) | D->Core.Frequency;
}

/* ---- events ---------------------------------------------------------------- */

static VOID FmQueueEvent(FM_DEVICE *D, ULONG Type)
{
    MTK_FM_EVENT *E;
    if (!D->Owner) return;
    if (D->EventCount == FM_EVENT_SLOTS) {
        D->EventHead = (D->EventHead + 1U) % FM_EVENT_SLOTS; D->EventCount--; D->Diag.EventsDropped++;
    }
    E = &D->Events[(D->EventHead + D->EventCount) % FM_EVENT_SLOTS];
    E->Size = sizeof(*E); E->Type = Type; E->Sequence = ++D->Sequence;
    D->EventCount++;
}

/* Complete waiting WAIT_EVENT requests with queued events; call without Gate. */
static VOID FmDeliver(FM_DEVICE *D)
{
    for (;;) {
        WDFREQUEST R = NULL;
        MTK_FM_EVENT E;
        PVOID Out;
        NTSTATUS S;
        WdfWaitLockAcquire(D->Gate, NULL);
        if (D->EventCount && NT_SUCCESS(WdfIoQueueRetrieveNextRequest(D->Waiters, &R))) {
            E = D->Events[D->EventHead];
            D->EventHead = (D->EventHead + 1U) % FM_EVENT_SLOTS; D->EventCount--;
        } else {
            R = NULL;
        }
        WdfWaitLockRelease(D->Gate);
        if (!R) return;
        S = WdfRequestRetrieveOutputBuffer(R, sizeof(E), &Out, NULL);
        if (NT_SUCCESS(S)) {
            RtlCopyMemory(Out, &E, sizeof(E));
            WdfRequestCompleteWithInformation(R, S, sizeof(E));
        } else {
            WdfRequestComplete(R, S);
        }
    }
}

static VOID FmDrainWaiters(FM_DEVICE *D, NTSTATUS Status)
{
    for (;;) {
        WDFREQUEST R = NULL;
        WdfWaitLockAcquire(D->Gate, NULL);
        if (!NT_SUCCESS(WdfIoQueueRetrieveNextRequest(D->Waiters, &R))) R = NULL;
        WdfWaitLockRelease(D->Gate);
        if (!R) return;
        WdfRequestComplete(R, Status);
    }
}

/* ---- supplier -------------------------------------------------------------- */

static BOOLEAN FmExpired(FM_DEVICE *D)
{
    return D->CommandBudget && GetTickCount64() - D->CommandStart >= D->CommandBudget;
}

static NTSTATUS FmLower(FM_DEVICE *D, ULONG Code, PVOID In, ULONG InBytes, PVOID Out, ULONG OutBytes,
                        ULONG TimeoutMs, ULONG_PTR *Bytes)
{
    WDF_MEMORY_DESCRIPTOR I, O;
    WDF_REQUEST_SEND_OPTIONS Options;
    ULONG_PTR Done = 0;
    NTSTATUS S = STATUS_DEVICE_NOT_READY;
    if (D->CommandBudget && Code != IOCTL_MTK_RADIO_CLOSE) {
        ULONGLONG Elapsed = GetTickCount64() - D->CommandStart;
        if (Elapsed >= D->CommandBudget) {
            if (Bytes) *Bytes = 0;
            return STATUS_IO_TIMEOUT;
        }
        if (TimeoutMs > D->CommandBudget - (ULONG)Elapsed) TimeoutMs = D->CommandBudget - (ULONG)Elapsed;
    }
    if (In) WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&I, In, InBytes);
    if (Out) WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&O, Out, OutBytes);
    WDF_REQUEST_SEND_OPTIONS_INIT(&Options, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&Options, WDF_REL_TIMEOUT_IN_MS(TimeoutMs));
    if (D->TargetOpen)
        S = WdfIoTargetSendIoctlSynchronously(D->Lower, WDF_NO_HANDLE, Code, In ? &I : NULL, Out ? &O : NULL,
                                              &Options, &Done);
    if (Bytes) *Bytes = Done;
    if (!NT_SUCCESS(S) && !(Code == IOCTL_MTK_RADIO_READ && (S == STATUS_IO_TIMEOUT || S == STATUS_CANCELLED))) {
        D->Diag.LowerFailures++;
        D->Diag.LastLowerFunction = (Code >> 2) & 0xFFFU;
        D->Diag.LastLowerStatus = (uint32_t)S;
    }
    return S;
}

static NTSTATUS FmQuery(FM_DEVICE *D)
{
    ULONG_PTR Bytes = 0;
    NTSTATUS S;
    RtlZeroMemory(&D->Info, sizeof(D->Info));
    S = FmLower(D, IOCTL_MTK_RADIO_QUERY_INFO, NULL, 0, &D->Info, sizeof(D->Info), FM_QUERY_MS, &Bytes);
    if (NT_SUCCESS(S) && (Bytes != sizeof(D->Info) || D->Info.Size != sizeof(D->Info) ||
                          D->Info.Version != MTK_RADIO_IO_VERSION || !D->Info.Generation)) {
        S = STATUS_DEVICE_PROTOCOL_ERROR;
        RtlZeroMemory(&D->Info, sizeof(D->Info));
    }
    D->Diag.State = D->Info.State; D->Diag.Functions = D->Info.Functions; D->Diag.InfoFlags = D->Info.Flags;
    D->Diag.ChipId = D->Info.ChipId; D->Diag.AdieId = D->Info.AdieId; D->Diag.RadioGeneration = D->Info.Generation;
    return S;
}

static BOOLEAN FmAborted(FM_DEVICE *D)
{
    return D->Abort != 0 || (D->Current && WdfRequestIsCanceled(D->Current));
}

/* Wait until CONN is READY and offers FM. A reset in progress counts as not
 * yet ready; FAILED or READY without FM is final. */
static NTSTATUS FmWaitReady(FM_DEVICE *D)
{
    ULONGLONG Start = GetTickCount64();
    NTSTATUS S;
    FmAttempt(D, FmDiagQuery, TRUE);
    for (;;) {
        if (FmAborted(D)) { S = STATUS_CANCELLED; break; }
        S = FmQuery(D);
        if (!NT_SUCCESS(S)) break;
        if (D->Info.State == MTK_RADIO_STATE_READY) {
            if (!(D->Info.Functions & (1U << MTK_RADIO_FUNCTION_FM))) S = STATUS_DEVICE_NOT_READY;
            else if (D->Info.ChipId != FM_CHIP_MT6789 || (D->Info.AdieId != 0x6631 && D->Info.AdieId != 0x6635))
                S = STATUS_DEVICE_CONFIGURATION_ERROR;
            break;
        }
        if (D->Info.State == MTK_RADIO_STATE_FAILED) { S = STATUS_DEVICE_NOT_READY; break; }
        if (GetTickCount64() - Start >= FM_READY_MS) { S = STATUS_IO_TIMEOUT; break; }
        Sleep(FM_READY_STEP_MS);
    }
    D->Diag.ReadyWaitMs = (uint32_t)(GetTickCount64() - Start);
    FmFinish(D, FmDiagQuery, S, (D->Info.AdieId << 16) | ((D->Info.State & 0xFFU) << 8) | (D->Info.Functions & 0xFFU));
    return S;
}

static NTSTATUS FmCloseSession(FM_DEVICE *D)
{
    ULONG Session = D->Handle.Session;
    NTSTATUS S;
    if (!D->SessionOpen) return STATUS_SUCCESS;
    FmAttempt(D, FmDiagClose, TRUE);
    /* CLOSE ignores Generation, so a session from before a reset still closes.
     * INVALID_HANDLE: the supplier already ended this session. */
    S = FmLower(D, IOCTL_MTK_RADIO_CLOSE, &D->Handle, sizeof(D->Handle), NULL, 0,
                MTK_RADIO_CLOSE_TIMEOUT_MS + FM_SLACK_MS, NULL);
    FmFinish(D, FmDiagClose, S, Session);
    if (NT_SUCCESS(S) || S == STATUS_INVALID_HANDLE) {
        D->SessionOpen = FALSE;
        RtlZeroMemory(&D->Handle, sizeof(D->Handle));
        D->Diag.Closes++;
        S = STATUS_SUCCESS;
    }
    return S;
}

static NTSTATUS FmOpenSession(FM_DEVICE *D)
{
    MTK_RADIO_OPEN_PARAM P;
    MTK_RADIO_SESSION Session;
    ULONG_PTR Bytes = 0;
    NTSTATUS S;
    RtlZeroMemory(&P, sizeof(P));
    RtlZeroMemory(&Session, sizeof(Session));
    P.Size = sizeof(P); P.Version = MTK_RADIO_IO_VERSION; P.Function = MTK_RADIO_FUNCTION_FM;
    FmAttempt(D, FmDiagOpen, TRUE);
    S = FmLower(D, IOCTL_MTK_RADIO_OPEN, &P, sizeof(P), &Session, sizeof(Session),
                MTK_RADIO_OPEN_TIMEOUT_MS + FM_SLACK_MS, &Bytes);
    if (NT_SUCCESS(S)) {
        D->Diag.Opens++;
        if (Bytes == sizeof(Session) && Session.Handle.Session) {
            D->Handle = Session.Handle; D->Handle.Function = MTK_RADIO_FUNCTION_FM; D->SessionOpen = TRUE;
        }
        if (Bytes != sizeof(Session) || Session.Handle.Function != MTK_RADIO_FUNCTION_FM || !Session.Handle.Session ||
            !Session.Handle.Generation || !Session.MaxWrite || Session.MaxWrite > MTK_RADIO_MAX_WRITE) {
            FmFinish(D, FmDiagOpen, STATUS_DEVICE_PROTOCOL_ERROR, Session.Handle.Session);
            (VOID)FmCloseSession(D);
            return STATUS_DEVICE_PROTOCOL_ERROR;
        }
        D->MaxWrite = Session.MaxWrite;
        if (D->Info.MaxWrite && D->Info.MaxWrite < D->MaxWrite) D->MaxWrite = D->Info.MaxWrite;
        D->Diag.MaxWrite = D->MaxWrite;
    }
    FmFinish(D, FmDiagOpen, S, Session.Handle.Session);
    return S;
}

/* ---- link for the protocol core ---------------------------------------------- */

/* Sent once: stock fm_cmd_tx (fmradio core/fm_link.c:161-167) fails the
 * command when STP takes no data; the supplier already waited for a window. */
static FM_STATUS FmLinkWrite(void *Context, const uint8_t *Data, uint32_t Length)
{
    FM_DEVICE *D = Context;
    MTK_RADIO_WRITE_HEADER *H = (MTK_RADIO_WRITE_HEADER *)D->WriteBuffer;
    ULONG Accepted = 0;
    ULONG_PTR Bytes = 0;
    NTSTATUS S;
    if (!Length || Length > D->MaxWrite) return FmInvalid;
    RtlZeroMemory(H, sizeof(*H));
    H->Handle = D->Handle; H->Length = Length;
    RtlCopyMemory(D->WriteBuffer + sizeof(*H), Data, Length);
    if (D->CommandBudget && (FmAborted(D) || FmExpired(D))) return FmCancelled;
    S = FmLower(D, IOCTL_MTK_RADIO_WRITE, H, (ULONG)sizeof(*H) + Length, &Accepted, sizeof(Accepted),
                MTK_RADIO_WRITE_TIMEOUT_MS + FM_SLACK_MS, &Bytes);
    if (NT_SUCCESS(S)) return Bytes == sizeof(Accepted) && Accepted == Length ? FmOk : FmLinkFailed;
    if (FmSessionLost(S)) { D->LostStatus = S; return FmReset; }
    return FmLinkFailed;
}

static FM_STATUS FmLinkRead(void *Context, uint8_t *Data, uint32_t Capacity, uint32_t TimeoutMs, uint32_t *Got)
{
    FM_DEVICE *D = Context;
    MTK_RADIO_HANDLE H = D->Handle;
    ULONG_PTR Bytes = 0;
    NTSTATUS S;
    *Got = 0;
    if (D->Info.MaxRead && Capacity > D->Info.MaxRead) Capacity = D->Info.MaxRead;
    S = FmLower(D, IOCTL_MTK_RADIO_READ, &H, sizeof(H), Data, Capacity, TimeoutMs ? TimeoutMs : 1U, &Bytes);
    if (NT_SUCCESS(S)) {
        if (Bytes > Capacity) return FmProtocol;
        *Got = (uint32_t)Bytes;
        return Bytes ? FmOk : FmTimeout;
    }
    if (S == STATUS_IO_TIMEOUT || S == STATUS_CANCELLED) return FmTimeout;
    if (FmSessionLost(S)) { D->LostStatus = S; return FmReset; }
    return FmLinkFailed;
}

static void FmLinkDelay(void *Context, uint32_t Us)
{
    UNREFERENCED_PARAMETER(Context);
    Sleep((Us + 999U) / 1000U);
}

static uint64_t FmLinkNow(void *Context)
{
    UNREFERENCED_PARAMETER(Context);
    return GetTickCount64();
}

/* Firmware files sit next to the driver DLL (DIRID 13). */
static FM_STATUS FmLinkLoad(void *Context, const char *Name, uint8_t *Buffer, uint32_t Capacity, uint32_t *Length)
{
    WCHAR Path[FM_FOLDER_MAX];
    LARGE_INTEGER Size;
    HANDLE File;
    DWORD Read = 0;
    ULONG I, N = FmFolderLength;
    FM_STATUS Result = FmBadFirmware;
    UNREFERENCED_PARAMETER(Context);
    *Length = 0;
    if (!N) return FmNoFirmware;
    for (I = 0; I < N; I++) Path[I] = FmFolder[I];
    for (I = 0; Name[I] && N + 1U < FM_FOLDER_MAX; I++) Path[N++] = (WCHAR)(UCHAR)Name[I];
    if (Name[I]) return FmNoFirmware;
    Path[N] = 0;
    File = CreateFileW(Path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (File == INVALID_HANDLE_VALUE) return FmNoFirmware;
    if (GetFileSizeEx(File, &Size) && Size.QuadPart > 0 && Size.QuadPart <= (LONGLONG)Capacity &&
        ReadFile(File, Buffer, (DWORD)Size.QuadPart, &Read, NULL) && Read == (DWORD)Size.QuadPart) {
        *Length = Read;
        Result = FmOk;
    }
    CloseHandle(File);
    return Result;
}

static int FmLinkCancelled(void *Context)
{
    FM_DEVICE *D = Context;
    return FmAborted(D) || FmExpired(D);
}

static void FmLinkStage(void *Context, FM_STAGE Stage)
{
    FM_DEVICE *D = Context;
    /* Power stages are flushed; tune, search and RDS are frequent and only
     * reach the registry when they fail. */
    FmAttempt(D, (ULONG)Stage, Stage <= FmStageReady || Stage == FmStagePowerDown);
}

/* ---- receiver --------------------------------------------------------------- */

static VOID FmArm(FM_DEVICE *D)
{
    if (D->Core.Powered && D->Started) {
        /* With RDS disabled only the signal monitor needs a periodic
         * receive pass. Tune and seek still wait for their own replies. */
        ULONG Period = D->Core.RdsOn ? FM_POLL_MS : FM_SIGNAL_MS;
        WdfTimerStart(D->Timer, WDF_REL_TIMEOUT_IN_MS(Period));
    }
}

static VOID FmLost(FM_DEVICE *D)
{
    D->Diag.Resets++;
    FmFinish(D, FmDiagReset, D->LostStatus ? D->LostStatus : STATUS_CONNECTION_RESET, D->Diag.LastLowerFunction);
    FmCoreForget(&D->Core);
    (VOID)FmCloseSession(D);
    FmQueueEvent(D, MTK_FM_EVENT_RESET);
}

/* Map a core result; a lost session turns the receiver off and tells the app. */
static NTSTATUS FmResult(FM_DEVICE *D, FM_STATUS F)
{
    if (F == FmReset) FmLost(D);
    else if (F != FmOk && F != FmNotFound && F != FmCancelled && F != FmInvalid && F != FmNotPowered)
        FmFinish(D, D->Diag.Attempt & 0xFFU, FmNt(F), FmCoreDetail(D, F));
    return FmNt(F);
}

static NTSTATUS FmPowerOff(FM_DEVICE *D)
{
    FM_STATUS F = FmOk;
    NTSTATUS S;
    if (D->Core.Powered) {
        F = FmCorePowerDown(&D->Core);
        D->Diag.PowerDowns++;
        FmFinish(D, FmDiagPowerDown, FmNt(F), FmCoreDetail(D, F));
    }
    FmCoreForget(&D->Core);
    S = FmCloseSession(D);
    /* After a reset the receiver is off already. */
    if (F != FmOk && F != FmReset) S = FmNt(F);
    return S;
}

static NTSTATUS FmPowerOn(FM_DEVICE *D, const FM_BAND *Band, ULONG Flags, uint16_t Frequency)
{
    FM_LINK L;
    FM_STATUS F = FmOk;
    NTSTATUS S;
    if (D->Core.Powered || D->SessionOpen) {
        S = FmPowerOff(D);
        if (!NT_SUCCESS(S) && D->SessionOpen) goto Failed;
    }
    D->CommandStart = GetTickCount64();
    D->CommandBudget = FM_POWER_BUDGET_MS;
    S = FmWaitReady(D);
    if (!NT_SUCCESS(S)) goto Failed;
    if (FmAborted(D)) { S = STATUS_CANCELLED; goto Failed; }
    S = FmOpenSession(D);
    if (!NT_SUCCESS(S)) goto Failed;
    RtlZeroMemory(&L, sizeof(L));
    L.Context = D; L.MaxWrite = D->MaxWrite;
    L.Write = FmLinkWrite; L.Read = FmLinkRead; L.Delay = FmLinkDelay; L.NowMs = FmLinkNow;
    L.LoadFile = FmLinkLoad; L.Cancelled = FmLinkCancelled; L.Stage = FmLinkStage;
    D->LostStatus = STATUS_SUCCESS;
    F = FmCoreInit(&D->Core, &L, (uint16_t)D->Info.AdieId, FM_TOP_BANK, FM_CONNAC_MT6789);
    if (F == FmOk) F = FmCorePowerUp(&D->Core, (Flags & MTK_FM_POWER_DEEMPHASIS_75) != 0);
    D->Core.Interruptible = 1;
    if (F == FmOk) F = FmCoreSetVolume(&D->Core, FM_CORE_MAX_VOLUME);
    if (F == FmOk) F = FmCoreSetMute(&D->Core, 0);
    if (F == FmOk) F = FmCoreSetMono(&D->Core, (Flags & MTK_FM_POWER_MONO) != 0);
    if (F == FmOk) F = FmCoreTune(&D->Core, Frequency);
    if (F == FmOk && (Flags & MTK_FM_POWER_RDS)) F = FmCoreSetRds(&D->Core, 1);
    D->Core.Interruptible = 0;
    if (FmExpired(D) && F != FmReset) F = FmDeadline;
    D->CommandBudget = 0;
    FmFinish(D, D->Diag.Attempt & 0xFFU, FmNt(F), FmCoreDetail(D, F));
    if (F != FmOk) { S = FmNt(F); goto Failed; }
    D->Band = *Band; D->PowerFlags = Flags; D->Generation++; D->Diag.PowerUps++;
    D->Core.Notify = 0; D->SignalKnown = FALSE; D->SignalMs = 0;
    FmQueueEvent(D, MTK_FM_EVENT_TUNED);
    FmArm(D);
    return STATUS_SUCCESS;
Failed:
    D->CommandBudget = 0;
    D->Diag.PowerFailures++;
    /* A cancelled command may have only a partial packet on the wire. */
    if (F != FmReset && F != FmCancelled && F != FmDeadline && F != FmTimeout && D->Core.Powered)
        (VOID)FmCorePowerDown(&D->Core);
    FmCoreForget(&D->Core);
    (VOID)FmCloseSession(D);
    return S;
}

/* Send a SIGNAL event on the first sample after a tune and on a change. */
static VOID FmSignal(FM_DEVICE *D, int32_t Dbm, int Stereo, ULONGLONG Now)
{
    ULONG St = Stereo && !D->Core.Mono;
    D->SignalMs = Now;
    if (D->SignalKnown && St == D->SignalStereo &&
        Dbm - D->SignalDbm < FM_SIGNAL_STEP_DBM && D->SignalDbm - Dbm < FM_SIGNAL_STEP_DBM) return;
    D->SignalKnown = TRUE; D->SignalDbm = Dbm; D->SignalStereo = St;
    FmQueueEvent(D, MTK_FM_EVENT_SIGNAL);
}

static VOID FmStatus(FM_DEVICE *D, MTK_FM_STATUS *Out)
{
    int32_t Dbm;
    int Stereo;
    FM_STATUS F;
    MTK_FM_STATUS St;
    RtlZeroMemory(&St, sizeof(St));
    St.Size = sizeof(St);
    if (D->Core.Powered) {
        F = FmCoreSignal(&D->Core, &Dbm, &Stereo);
        if (F == FmOk) FmSignal(D, Dbm, Stereo, GetTickCount64());
        else (VOID)FmResult(D, F);
    }
    if (D->Core.Powered) {
        St.Powered = 1;
        St.FrequencyKHz = D->Core.Frequency * 10U;
        St.RssiDbm = D->SignalDbm;
        St.Stereo = D->SignalStereo;
        St.Muted = D->Core.Muted;
        St.Volume = D->Core.Volume;
        St.RdsSync = FmCoreRdsSync(&D->Core) != 0;
    }
    St.Generation = D->Generation;
    RtlCopyMemory(Out, &St, sizeof(St));
}

/* ---- requests ----------------------------------------------------------------- */

static BOOLEAN FmOnBand(const FM_BAND *B, ULONG KHz)
{
    ULONG F = KHz / 10U;
    return KHz % 10U == 0 && F >= B->Min && F <= B->Max && (F - B->Min) % B->Spacing == 0;
}

static BOOLEAN FmPowerValid(const MTK_FM_POWER_PARAM *P, FM_BAND *B)
{
    if (P->Size != sizeof(*P) || P->On > 1U || P->Reserved ||
        (P->Flags & ~(MTK_FM_POWER_RDS | MTK_FM_POWER_MONO | MTK_FM_POWER_DEEMPHASIS_75))) return FALSE;
    if (!P->On) return TRUE;
    if ((P->SpacingKHz != 50U && P->SpacingKHz != 100U && P->SpacingKHz != 200U) ||
        P->BandMinKHz < FM_BAND_MIN_KHZ || P->BandMaxKHz > FM_BAND_MAX_KHZ || P->BandMinKHz >= P->BandMaxKHz ||
        P->BandMinKHz % 10U || (P->BandMaxKHz - P->BandMinKHz) % P->SpacingKHz) return FALSE;
    B->Min = (uint16_t)(P->BandMinKHz / 10U);
    B->Max = (uint16_t)(P->BandMaxKHz / 10U);
    B->Spacing = (uint16_t)(P->SpacingKHz / 10U);
    return FmOnBand(B, P->FrequencyKHz);
}

static NTSTATUS FmLengths(size_t In, size_t WantIn, size_t Out, size_t WantOut)
{
    if (In != WantIn) return STATUS_INVALID_PARAMETER;
    if (Out == WantOut) return STATUS_SUCCESS;
    return Out < WantOut ? STATUS_BUFFER_TOO_SMALL : STATUS_INVALID_PARAMETER;
}

static VOID FmInfo(FM_DEVICE *D, MTK_FM_INFO *Out)
{
    MTK_FM_INFO I;
    if (!D->Core.Powered && !D->SessionOpen) (VOID)FmQuery(D);
    RtlZeroMemory(&I, sizeof(I));
    I.Size = sizeof(I); I.Version = MTK_FM_IO_VERSION;
    I.Capabilities = MTK_FM_CAP_RDS | MTK_FM_CAP_STEREO | MTK_FM_CAP_SEEK | MTK_FM_CAP_SCAN | MTK_FM_CAP_SPACING_50 |
                     MTK_FM_CAP_AF;
    I.ChipId = (D->Info.AdieId == 0x6631 || D->Info.AdieId == 0x6635) ? D->Info.AdieId : 0;
    I.BandMinKHz = FM_BAND_MIN_KHZ; I.BandMaxKHz = FM_BAND_MAX_KHZ;
    I.MaxVolume = FM_CORE_MAX_VOLUME;
    RtlCopyMemory(Out, &I, sizeof(I));
}

static VOID FmRds(FM_DEVICE *D, MTK_FM_RDS *Out)
{
    MTK_FM_RDS R;
    const FM_RDS_STATE *S = &D->Core.Rds;
    ULONG I;
    RtlZeroMemory(&R, sizeof(R));
    R.Size = sizeof(R);
    R.Flags = S->Valid & (MTK_FM_RDS_PI | MTK_FM_RDS_PTY | MTK_FM_RDS_PS | MTK_FM_RDS_RT | MTK_FM_RDS_AF);
    R.Pi = S->Pi; R.Pty = S->Pty;
    for (I = 0; I < 8 && S->Ps[I]; I++) R.Ps[I] = S->Ps[I];
    for (I = 0; I < 64 && S->Rt[I]; I++) R.Rt[I] = S->Rt[I];
    RtlCopyMemory(Out, &R, sizeof(R));
}

static VOID FmAf(FM_DEVICE *D, MTK_FM_AF *Out)
{
    MTK_FM_AF A;
    const FM_RDS_STATE *S = &D->Core.Rds;
    ULONG I;
    RtlZeroMemory(&A, sizeof(A));
    A.Size = sizeof(A);
    if (S->Valid & FM_RDS_AF)
        for (I = 0; I < S->AfCount && I < MTK_FM_AF_MAX; I++) A.FrequencyKHz[A.Count++] = S->Af[I] * 10U;
    RtlCopyMemory(Out, &A, sizeof(A));
}

VOID FmIoctl(WDFQUEUE Queue, WDFREQUEST R, size_t OutputLength, size_t InputLength, ULONG Code)
{
    FM_DEVICE *D = FmContext(WdfIoQueueGetDevice(Queue));
    union {
        MTK_FM_POWER_PARAM Power;
        MTK_FM_TUNE_PARAM Tune;
        MTK_FM_SEEK_PARAM Seek;
        MTK_FM_AUDIO_PARAM Audio;
    } P;
    uint16_t List[MTK_FM_SCAN_MAX], Found = 0;
    PVOID In = NULL, Out = NULL;
    ULONG_PTR Bytes = 0;
    ULONG Queued = 0, I, Timeout;
    uint32_t Count = 0;
    FM_BAND Band;
    FM_STATUS F;
    NTSTATUS S;

    RtlZeroMemory(&P, sizeof(P));
    WdfWaitLockAcquire(D->Gate, NULL);
    if (!D->Owner || WdfRequestGetFileObject(R) != D->Owner) { S = STATUS_INVALID_HANDLE; goto Done; }
    if (!D->Started) { S = STATUS_DEVICE_NOT_READY; goto Done; }
    if (InputLength > sizeof(P)) { S = STATUS_INVALID_PARAMETER; goto Done; }
    /* Buffered input and output share memory: copy the input first. */
    if (InputLength) {
        S = WdfRequestRetrieveInputBuffer(R, InputLength, &In, NULL);
        if (!NT_SUCCESS(S)) goto Done;
        RtlCopyMemory(&P, In, InputLength);
    }
    if (OutputLength) {
        S = WdfRequestRetrieveOutputBuffer(R, OutputLength, &Out, NULL);
        if (!NT_SUCCESS(S)) goto Done;
    }
    D->Current = R;
    switch (Code) {
    case IOCTL_MTK_FM_GET_INFO:
        S = FmLengths(InputLength, 0, OutputLength, sizeof(MTK_FM_INFO));
        if (NT_SUCCESS(S)) { FmInfo(D, Out); Bytes = sizeof(MTK_FM_INFO); }
        break;
    case IOCTL_MTK_FM_POWER:
        S = FmLengths(InputLength, sizeof(P.Power), OutputLength, 0);
        if (!NT_SUCCESS(S)) break;
        if (!FmPowerValid(&P.Power, &Band)) { S = STATUS_INVALID_PARAMETER; break; }
        S = P.Power.On ? FmPowerOn(D, &Band, P.Power.Flags, (uint16_t)(P.Power.FrequencyKHz / 10U)) : FmPowerOff(D);
        break;
    case IOCTL_MTK_FM_TUNE:
        S = FmLengths(InputLength, sizeof(P.Tune), OutputLength, 0);
        if (!NT_SUCCESS(S)) break;
        if (P.Tune.Size != sizeof(P.Tune)) { S = STATUS_INVALID_PARAMETER; break; }
        if (!D->Core.Powered) { S = STATUS_INVALID_DEVICE_STATE; break; }
        if (!FmOnBand(&D->Band, P.Tune.FrequencyKHz)) { S = STATUS_INVALID_PARAMETER; break; }
        D->Diag.Tunes++;
        D->CommandStart = GetTickCount64();
        D->CommandBudget = FM_TUNE_BUDGET_MS;
        F = FmCoreTune(&D->Core, (uint16_t)(P.Tune.FrequencyKHz / 10U));
        if (FmExpired(D) && F != FmReset) F = FmDeadline;
        D->CommandBudget = 0;
        S = FmResult(D, F);
        if (F == FmCancelled || F == FmDeadline || F == FmTimeout) {
            /* No sequence IDs. A late reply could satisfy the next tune. */
            FmCoreForget(&D->Core);
            (VOID)FmCloseSession(D);
            FmQueueEvent(D, MTK_FM_EVENT_STOPPED);
        }
        if (!NT_SUCCESS(S)) break;
        D->SignalKnown = FALSE;
        FmQueueEvent(D, MTK_FM_EVENT_TUNED);
        break;
    case IOCTL_MTK_FM_SEEK:
    case IOCTL_MTK_FM_SCAN:
        S = FmLengths(InputLength, sizeof(P.Seek), OutputLength,
                      Code == IOCTL_MTK_FM_SEEK ? sizeof(MTK_FM_STATUS) : sizeof(MTK_FM_SCAN_RESULT));
        if (!NT_SUCCESS(S)) break;
        if (P.Seek.Size != sizeof(P.Seek) || P.Seek.Up > 1U || P.Seek.Wrap > 1U ||
            (Code == IOCTL_MTK_FM_SCAN && (P.Seek.Up || P.Seek.Wrap)) ||
            P.Seek.TimeoutMs > (Code == IOCTL_MTK_FM_SEEK ? FM_SEEK_MAX_MS : FM_SCAN_MAX_MS)) {
            S = STATUS_INVALID_PARAMETER; break;
        }
        if (!D->Core.Powered) { S = STATUS_INVALID_DEVICE_STATE; break; }
        Timeout = P.Seek.TimeoutMs ? P.Seek.TimeoutMs : (Code == IOCTL_MTK_FM_SEEK ? FM_SEEK_DEFAULT_MS : FM_SCAN_DEFAULT_MS);
        if (Code == IOCTL_MTK_FM_SEEK) {
            D->Diag.Seeks++;
            F = FmCoreSeek(&D->Core, &D->Band, (int)P.Seek.Up, (int)P.Seek.Wrap, Timeout, &Found);
            S = FmResult(D, F);
            if (F == FmOk || F == FmNotFound || F == FmCancelled || F == FmDeadline) D->SignalKnown = FALSE;
            if (!NT_SUCCESS(S)) break;
            FmQueueEvent(D, MTK_FM_EVENT_TUNED);
            FmStatus(D, Out); Bytes = sizeof(MTK_FM_STATUS);
        } else {
            MTK_FM_SCAN_RESULT *Result = Out;
            D->Diag.Scans++;
            F = FmCoreScan(&D->Core, &D->Band, Timeout, List, MTK_FM_SCAN_MAX, &Count);
            S = FmResult(D, F);
            if (!NT_SUCCESS(S)) break;
            RtlZeroMemory(Result, sizeof(*Result));
            Result->Size = sizeof(*Result);
            Result->Count = Count;
            for (I = 0; I < Count && I < MTK_FM_SCAN_MAX; I++) Result->FrequencyKHz[I] = List[I] * 10U;
            Bytes = sizeof(*Result);
        }
        break;
    case IOCTL_MTK_FM_GET_STATUS:
        S = FmLengths(InputLength, 0, OutputLength, sizeof(MTK_FM_STATUS));
        if (NT_SUCCESS(S)) { FmStatus(D, Out); Bytes = sizeof(MTK_FM_STATUS); }
        break;
    case IOCTL_MTK_FM_SET_AUDIO:
        S = FmLengths(InputLength, sizeof(P.Audio), OutputLength, 0);
        if (!NT_SUCCESS(S)) break;
        if (P.Audio.Size != sizeof(P.Audio) || P.Audio.Mute > 1U || P.Audio.Volume > FM_CORE_MAX_VOLUME ||
            P.Audio.Mono > 1U) { S = STATUS_INVALID_PARAMETER; break; }
        if (!D->Core.Powered) { S = STATUS_INVALID_DEVICE_STATE; break; }
        F = FmCoreSetVolume(&D->Core, P.Audio.Volume);
        if (F == FmOk) F = FmCoreSetMute(&D->Core, (int)P.Audio.Mute);
        if (F == FmOk && (ULONG)D->Core.Mono != P.Audio.Mono) {
            F = FmCoreSetMono(&D->Core, (int)P.Audio.Mono);
            D->SignalKnown = FALSE;
        }
        S = FmResult(D, F);
        break;
    case IOCTL_MTK_FM_GET_RDS:
        S = FmLengths(InputLength, 0, OutputLength, sizeof(MTK_FM_RDS));
        if (!NT_SUCCESS(S)) break;
        if (!D->Core.Powered) { S = STATUS_INVALID_DEVICE_STATE; break; }
        FmRds(D, Out); Bytes = sizeof(MTK_FM_RDS);
        break;
    case IOCTL_MTK_FM_GET_AF:
        S = FmLengths(InputLength, 0, OutputLength, sizeof(MTK_FM_AF));
        if (!NT_SUCCESS(S)) break;
        if (!D->Core.Powered) { S = STATUS_INVALID_DEVICE_STATE; break; }
        FmAf(D, Out); Bytes = sizeof(MTK_FM_AF);
        break;
    case IOCTL_MTK_FM_WAIT_EVENT:
        S = FmLengths(InputLength, 0, OutputLength, sizeof(MTK_FM_EVENT));
        if (!NT_SUCCESS(S)) break;
        (VOID)WdfIoQueueGetState(D->Waiters, &Queued, NULL);
        if (Queued) { S = STATUS_DEVICE_BUSY; break; }
        if (D->EventCount) {
            RtlCopyMemory(Out, &D->Events[D->EventHead], sizeof(MTK_FM_EVENT));
            D->EventHead = (D->EventHead + 1U) % FM_EVENT_SLOTS; D->EventCount--;
            Bytes = sizeof(MTK_FM_EVENT);
            break;
        }
        S = WdfRequestForwardToIoQueue(R, D->Waiters);
        if (NT_SUCCESS(S)) {
            D->Current = NULL;
            WdfWaitLockRelease(D->Gate);
            return;
        }
        break;
    default:
        S = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }
    D->Current = NULL;
Done:
    WdfWaitLockRelease(D->Gate);
    WdfRequestCompleteWithInformation(R, S, Bytes);
    FmDeliver(D);
}

VOID FmTick(WDFTIMER Timer)
{
    FM_DEVICE *D = FmContext(WdfTimerGetParentObject(Timer));
    FM_STATUS F;
    int32_t Dbm;
    int Stereo;
    ULONGLONG Now;
    WdfWaitLockAcquire(D->Gate, NULL);
    if (!D->Started || !D->Core.Powered || D->Abort) goto Done;
    F = FmCorePoll(&D->Core, FM_POLL_READ_MS);
    if (F == FmOk) {
        if (D->Core.Notify & FM_NOTIFY_RDS) FmQueueEvent(D, MTK_FM_EVENT_RDS);
        D->Core.Notify = 0;
        Now = GetTickCount64();
        if (!D->SignalKnown || Now - D->SignalMs >= FM_SIGNAL_MS) {
            F = FmCoreSignal(&D->Core, &Dbm, &Stereo);
            if (F == FmOk) FmSignal(D, Dbm, Stereo, Now);
        }
    }
    if (F != FmOk) (VOID)FmResult(D, F);
    FmArm(D);
Done:
    WdfWaitLockRelease(D->Gate);
    FmDeliver(D);
}

/* ---- PnP, power and files --------------------------------------------------------- */

NTSTATUS FmPrepareHardware(WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Translated)
{
    T70_TRACE_ENTRY();
    FM_DEVICE *D = FmContext(Device);
    WDF_IO_TARGET_OPEN_PARAMS Open;
    NTSTATUS S;
    UNREFERENCED_PARAMETER(Raw);
    UNREFERENCED_PARAMETER(Translated);
    WdfWaitLockAcquire(D->Gate, NULL);
    FmAttempt(D, FmDiagTarget, TRUE);
    /* Opened by file: the supplier binds sessions to this file object. */
    WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_FILE(&Open, NULL);
    S = D->TargetOpen ? STATUS_SUCCESS : WdfIoTargetOpen(D->Lower, &Open);
    if (NT_SUCCESS(S)) D->TargetOpen = TRUE;
    FmFinish(D, FmDiagTarget, S, 0);
    WdfWaitLockRelease(D->Gate);
    return (NTSTATUS)T70_TRACE_RESULT(S);
}

NTSTATUS FmReleaseHardware(WDFDEVICE Device, WDFCMRESLIST Translated)
{
    T70_TRACE_ENTRY();
    FM_DEVICE *D = FmContext(Device);
    BOOLEAN Close;
    UNREFERENCED_PARAMETER(Translated);
    WdfWaitLockAcquire(D->Gate, NULL);
    Close = D->TargetOpen;
    /* Closing our file closes any session the supplier still holds for it. */
    D->TargetOpen = FALSE; D->SessionOpen = FALSE;
    RtlZeroMemory(&D->Handle, sizeof(D->Handle));
    FmCoreForget(&D->Core);
    WdfWaitLockRelease(D->Gate);
    if (Close) WdfIoTargetClose(D->Lower);
    return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

NTSTATUS FmD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Previous)
{
    T70_TRACE_POWER(Previous);
    FM_DEVICE *D = FmContext(Device);
    UNREFERENCED_PARAMETER(Previous);
    WdfWaitLockAcquire(D->Gate, NULL);
    D->Started = TRUE;
    FmArm(D);
    WdfWaitLockRelease(D->Gate);
    return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

/* A failed power-down is recorded, not returned: the framework removes a
 * device whose callback fails (MSDN "Reporting Device Failures"), while stock
 * fm_powerdown (core/fm_main.c:591-627) switches the function off all the same.
 * A session left open is closed at the next power-on or with the target in
 * FmReleaseHardware. */
NTSTATUS FmD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Target)
{
    T70_TRACE_POWER(Target);
    FM_DEVICE *D = FmContext(Device);
    BOOLEAN WasOn;
    InterlockedIncrement(&D->Abort);
    WdfWaitLockAcquire(D->Gate, NULL);
    WasOn = D->Core.Powered;
    if (Target != WdfPowerDevicePrepareForHibernation) (VOID)FmPowerOff(D);
    D->Started = FALSE;
    if (WasOn && !D->Core.Powered) FmQueueEvent(D, MTK_FM_EVENT_STOPPED);
    WdfWaitLockRelease(D->Gate);
    InterlockedDecrement(&D->Abort);
    WdfTimerStop(D->Timer, TRUE);
    FmDeliver(D);
    return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

VOID FmFileCreate(WDFDEVICE Device, WDFREQUEST R, WDFFILEOBJECT File)
{
    FM_DEVICE *D = FmContext(Device);
    NTSTATUS S = STATUS_SUCCESS;
    WdfWaitLockAcquire(D->Gate, NULL);
    if (D->Owner) S = STATUS_SHARING_VIOLATION;
    else if (!D->Started) S = STATUS_DEVICE_NOT_READY;
    else { D->Owner = File; D->EventHead = D->EventCount = 0; }
    WdfWaitLockRelease(D->Gate);
    WdfRequestComplete(R, S);
}

VOID FmFileCleanup(WDFFILEOBJECT File)
{
    FM_DEVICE *D = FmContext(WdfFileObjectGetDevice(File));
    BOOLEAN Mine;
    InterlockedIncrement(&D->Abort);
    WdfWaitLockAcquire(D->Gate, NULL);
    Mine = D->Owner == File;
    if (Mine) {
        (VOID)FmPowerOff(D);
        D->Owner = NULL; D->EventHead = D->EventCount = 0;
    }
    WdfWaitLockRelease(D->Gate);
    InterlockedDecrement(&D->Abort);
    if (!Mine) return;
    WdfTimerStop(D->Timer, TRUE);
    FmDrainWaiters(D, STATUS_CANCELLED);
}

NTSTATUS FmDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT Init)
{
    T70_TRACE_ENTRY();
    WDF_PNPPOWER_EVENT_CALLBACKS Pnp;
    WDF_FILEOBJECT_CONFIG File;
    WDF_OBJECT_ATTRIBUTES A;
    WDF_IO_QUEUE_CONFIG Q;
    WDF_TIMER_CONFIG T;
    WDFDEVICE Device;
    FM_DEVICE *D;
    NTSTATUS S;
    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&Pnp);
    Pnp.EvtDevicePrepareHardware = FmPrepareHardware;
    Pnp.EvtDeviceReleaseHardware = FmReleaseHardware;
    Pnp.EvtDeviceD0Entry = FmD0Entry;
    Pnp.EvtDeviceD0Exit = FmD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &Pnp);
    WDF_FILEOBJECT_CONFIG_INIT(&File, FmFileCreate, NULL, FmFileCleanup);
    WdfDeviceInitSetFileObjectConfig(Init, &File, WDF_NO_OBJECT_ATTRIBUTES);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&A, FM_DEVICE);
    A.ExecutionLevel = WdfExecutionLevelPassive;
    A.SynchronizationScope = WdfSynchronizationScopeNone;
    S = WdfDeviceCreate(&Init, &A, &Device);
    if (!NT_SUCCESS(S)) return (NTSTATUS)T70_TRACE_RESULT(S);
    D = FmContext(Device);
    D->Device = Device;
    (VOID)WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DEVICE | WDF_REGKEY_DEVICE_SUBKEY,
                                   KEY_READ | KEY_SET_VALUE, WDF_NO_OBJECT_ATTRIBUTES, &D->Key);
    FmAttempt(D, FmDiagAdd, TRUE);

    WDF_OBJECT_ATTRIBUTES_INIT(&A);
    A.ParentObject = Device;
    S = WdfWaitLockCreate(&A, &D->Gate);
    if (NT_SUCCESS(S)) S = WdfIoTargetCreate(Device, WDF_NO_OBJECT_ATTRIBUTES, &D->Lower);
    if (NT_SUCCESS(S)) {
        WDF_IO_QUEUE_CONFIG_INIT(&Q, WdfIoQueueDispatchManual);
        Q.PowerManaged = WdfFalse;
        S = WdfIoQueueCreate(Device, &Q, WDF_NO_OBJECT_ATTRIBUTES, &D->Waiters);
    }
    if (NT_SUCCESS(S)) {
        WDF_TIMER_CONFIG_INIT(&T, FmTick);
        T.AutomaticSerialization = FALSE;
        WDF_OBJECT_ATTRIBUTES_INIT(&A);
        A.ParentObject = Device;
        A.ExecutionLevel = WdfExecutionLevelPassive;
        S = WdfTimerCreate(&T, &A, &D->Timer);
    }
    if (NT_SUCCESS(S)) {
        WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&Q, WdfIoQueueDispatchSequential);
        Q.PowerManaged = WdfFalse;
        Q.EvtIoDeviceControl = FmIoctl;
        S = WdfIoQueueCreate(Device, &Q, WDF_NO_OBJECT_ATTRIBUTES, NULL);
    }
    if (NT_SUCCESS(S)) S = WdfDeviceCreateDeviceInterface(Device, &GUID_DEVINTERFACE_MTK_FM_RADIO, NULL);
    FmFinish(D, FmDiagAdd, S, 0);
    return (NTSTATUS)T70_TRACE_RESULT(S);
}

static VOID FmFindFolder(VOID)
{
    DWORD N = GetModuleFileNameW(FmInstance, FmFolder, FM_FOLDER_MAX);
    if (!N || N >= FM_FOLDER_MAX) N = 0;
    while (N && FmFolder[N - 1U] != L'\\') N--;
    FmFolder[N] = 0;
    FmFolderLength = N;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT Driver, PUNICODE_STRING Path)
{
    T70_TRACE_ENTRY();
    WDF_DRIVER_CONFIG Config;
    FmFindFolder();
    WDF_DRIVER_CONFIG_INIT(&Config, FmDeviceAdd);
    return (NTSTATUS)T70_TRACE_RESULT(WdfDriverCreate(Driver, Path, WDF_NO_OBJECT_ATTRIBUTES, &Config, WDF_NO_HANDLE));
}

void __cdecl __security_init_cookie(void);
BOOL WINAPI FmDllMain(HINSTANCE Instance, DWORD Reason, LPVOID Reserved)
{
    UNREFERENCED_PARAMETER(Reserved);
    if (Reason == DLL_PROCESS_ATTACH) {
        __security_init_cookie();
        FmInstance = Instance;
    }
    return TRUE;
}

#undef T70_TRACE_FAILURES_ONLY
#undef T70_TRACE_DRIVER
