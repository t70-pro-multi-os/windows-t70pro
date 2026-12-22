// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "SdPower.h"
#include <Library/MtkPmicBroker.h>

static ULONG Failure;
__declspec(dllexport) volatile ULONG MtkSdPowerAssertionCount;
#define CHECK(Condition) do { \
    ++MtkSdPowerAssertionCount; \
    if (!(Condition) && !Failure) { Failure = __LINE__; } \
} while (0)

static NTSTATUS TestGetInterface(ULONG Version, PPRM_INTERFACE Interface);
static KIRQL TestIrql(VOID);
static ULONGLONG TestNow(PULONG64 Counter);
static VOID TestStall(ULONG Microseconds);
static NTSTATUS TestDelay(KPROCESSOR_MODE Mode, BOOLEAN Alertable, PLARGE_INTEGER Interval);
#define ExGetPrmInterface TestGetInterface
#define KeGetCurrentIrql TestIrql
#define KeQueryInterruptTimePrecise TestNow
#define KeStallExecutionProcessor TestStall
#define KeDelayExecutionThread TestDelay
#include "SdPower.c"

static MTK_SD_POWER Power;
static MTK_PMIC_BROKER Broker;
static ULONGLONG Time, AcquireAck;
static KIRQL Irql;
static ULONG LockCount, UnlockCount, GetCount, Writes, Delays, ReadCommands, Invocations, PollSleeps;
static ULONG IoBusy[MtkPmicBrokerReleaseSdPower + 1];
static USHORT FailOperation, CorruptOperation;
static BOOLEAN Found, Locked, RejectV3, PermanentBusy, LoseReply, StaleStep, FailUnlock, DelayShort;
static BOOLEAN FailWrite, DropWrite, Reenter;
/* Firmware from before CAP_SD_POWER_CUT. */
static BOOLEAN NoCut;
static NTSTATUS DelayStatus;
/* PRM answers that did not run, RefuseStatus (the PRM interface closed, or
 * another caller in the module), given before a call reaches the model
 * (MAXULONG: always); InvokeHandler only for RefuseOperation. */
static ULONG RefuseGet, RefuseLock, RefuseQuery, RefuseInvoke, RefuseUnlock, Refusals, PrmPauses;
static USHORT RefuseOperation;
static NTSTATUS RefuseStatus, PrmPauseStatus;
static BOOLEAN Refused;
static ULONG Fsm, WriteData, Response;
static const uint32_t RailAddresses[] = {0x1E48U, 0x1E4CU, 0x1D70U, 0x1CD8U, 0x1CC4U};
static uint32_t Rails[RTL_NUMBER_OF(RailAddresses)];

static MTK_PMIC_BROKER_IO_STATUS
ModelRead(void *Context, uint32_t Offset, uint32_t *Value)
{
    CHECK(Context == Rails);
    switch (Offset) {
    case 0:
        *Value = 1;
        return MtkPmicBrokerIoOk;
    case 0x8A8:
        /* WACS2 status with INIT_DONE1 (bit 15): the stock MT6789 pwrap probe
         * refuses to start without it (mtk-pmic-wrap.ko, pwrap_mt6789 mask 0x8000
         * on register 0x8A8), so a running channel always reports it. */
        *Value = (1U << 15) | (Fsm << 1);
        return MtkPmicBrokerIoOk;
    case 0x894:
        *Value = Response;
        return MtkPmicBrokerIoOk;
    default:
        CHECK(FALSE);
        return MtkPmicBrokerIoFailed;
    }
}

static MTK_PMIC_BROKER_IO_STATUS
ModelWrite(void *Context, uint32_t Offset, uint32_t Value)
{
    CHECK(Context == Rails && MtkPmicBrokerWacsWriteAllowed(&Broker, Offset, Value));
    if (Offset == 0x884) {
        WriteData = Value;
        return MtkPmicBrokerIoOk;
    }
    if (Offset == 0x8A4) {
        CHECK(Fsm == 6 && Value == 1);
        Fsm = 0;
        return MtkPmicBrokerIoOk;
    }
    CHECK(Offset == 0x880 && Fsm == 0);
    for (ULONG Index = 0; Index < RTL_NUMBER_OF(Rails); ++Index) {
        if (RailAddresses[Index] == (Value & 0xFFFFU)) {
            if (Value & 0x20000000U) {
                if (!DropWrite) {
                    Rails[Index] = WriteData;
                }
                ++Writes;
                return FailWrite ? MtkPmicBrokerIoFailed : MtkPmicBrokerIoOk;
            }
            ++ReadCommands;
            Fsm = 6;
            Response = Rails[Index];
            return MtkPmicBrokerIoOk;
        }
    }
    CHECK(FALSE);
    return MtkPmicBrokerIoFailed;
}

static uint64_t
ModelTime(void *Context)
{
    CHECK(Context == Rails);
    return Time / 10U;
}

/* The PRM driver not attached yet: the call ends in the kernel, unseen. */
static BOOLEAN
Refuse(ULONG *Count)
{
    BOOLEAN Hit = *Count != 0;
    if (Hit) {
        if (*Count != MAXULONG) {
            --*Count;
        }
        ++Refusals;
    }
    Refused = Hit && SdPrmIsBusy(RefuseStatus);
    return Hit;
}

static NTSTATUS
ModelLock(LPGUID Guid)
{
    CHECK(!Locked && RtlEqualMemory(Guid, &SdPowerHandler, sizeof(*Guid)));
    ++LockCount;
    if (Refuse(&RefuseLock)) {
        return RefuseStatus;
    }
    Locked = TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS
ModelUnlock(LPGUID Guid)
{
    CHECK(Locked && RtlEqualMemory(Guid, &SdPowerHandler, sizeof(*Guid)));
    ++UnlockCount;
    if (Refuse(&RefuseUnlock)) {
        return RefuseStatus;
    }
    if (FailUnlock) {
        return STATUS_TIMEOUT;
    }
    Locked = FALSE;
    return STATUS_SUCCESS;
}

static NTSTATUS
ModelQuery(LPGUID Guid, PBOOLEAN Present)
{
    CHECK(Locked && RtlEqualMemory(Guid, &SdPowerHandler, sizeof(*Guid)));
    if (Refuse(&RefuseQuery)) {
        return RefuseStatus;
    }
    *Present = Found;
    return STATUS_SUCCESS;
}

static NTSTATUS
ModelInvoke(LPGUID Guid, PVOID Buffer, ULONG Reserved, PULONG64 EfiStatus)
{
    MTK_PMIC_BROKER_REQUEST *Request = Buffer;
    MTK_PMIC_BROKER_REQUEST Input = *Request;
    const MTK_PMIC_BROKER_IO Io = {Rails, ModelRead, ModelWrite, ModelTime};
    CHECK(Locked && RtlEqualMemory(Guid, &SdPowerHandler, sizeof(*Guid)) && !Reserved);
    CHECK(Request->Operation <= MtkPmicBrokerReleaseSdPower && Request->Flags == 0 &&
          Request->State == 0 && Request->Result == 0 && !Request->Address &&
          Request->Value == (Request->Operation == MtkPmicBrokerReleaseSdPower && Power.Cut ? 1U : 0U));
    ULONG NoRefusal = 0;
    if (Refuse(Request->Operation == RefuseOperation ? &RefuseInvoke : &NoRefusal)) {
        /* A wire Busy for the poll loop, not a session pause. */
        Refused = FALSE;
        return RefuseStatus;
    }
    ++Invocations;
    *EfiStatus = 0;
    if (IoBusy[Request->Operation] || (PermanentBusy && FailOperation == Request->Operation)) {
        if (IoBusy[Request->Operation]) {
            --IoBusy[Request->Operation];
        }
        Request->Result = MtkPmicBrokerResultBusy;
        return STATUS_SUCCESS;
    }
    if (RejectV3) {
        Request->Result = MtkPmicBrokerResultInvalid;
        return STATUS_SUCCESS;
    }
    CHECK(!Request->Value || !NoCut);
    MTK_PMIC_BROKER_RESULT Result = MtkPmicBrokerHandle(&Broker, &Io, 0, Request);
    if (Result == MtkPmicBrokerResultBusy) {
        *Request = Input;
        Request->Result = MtkPmicBrokerResultBusy;
    }
    if (NoCut && Input.Operation == MtkPmicBrokerQuery) {
        Request->Flags &= ~MTK_PMIC_BROKER_CAP_SD_POWER_CUT;
    }
    if (Input.Operation == MtkPmicBrokerAck && Result == MtkPmicBrokerResultSuccess && Broker.SdPowerToken) {
        AcquireAck = Time;
    }
    if (LoseReply && Input.Operation == FailOperation) {
        return STATUS_DEVICE_BUSY;
    }
    if (Input.Operation == CorruptOperation) {
        Request->Reserved0 = 1;
    }
    if (StaleStep && Input.Operation == MtkPmicBrokerStep) {
        ++Request->Generation;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
TestGetInterface(ULONG Version, PPRM_INTERFACE Interface)
{
    CHECK(Version == PRM_INTERFACE_V1 && Irql == PASSIVE_LEVEL);
    ++GetCount;
    if (Refuse(&RefuseGet)) {
        return RefuseStatus;
    }
    *Interface = (PRM_INTERFACE){PRM_INTERFACE_V1, ModelUnlock, ModelLock, ModelInvoke, ModelQuery};
    return STATUS_SUCCESS;
}

static KIRQL
TestIrql(VOID)
{
    return Irql;
}

static ULONGLONG
TestNow(PULONG64 Counter)
{
    CHECK(Counter != NULL);
    *Counter = Time;
    return Time;
}

static VOID
TestStall(ULONG Microseconds)
{
    CHECK(Microseconds == SD_POWER_POLL_US);
    Time += Microseconds * 10ULL;
    if (Reenter) {
        Reenter = FALSE;
        CHECK(MtkSdPowerSet(&Power, FALSE) == STATUS_DEVICE_BUSY);
    }
}

static NTSTATUS
TestDelay(KPROCESSOR_MODE Mode, BOOLEAN Alertable, PLARGE_INTEGER Interval)
{
    if (Refused) {
        /* The 1 ms pause after a session call another caller kept out. */
        CHECK(Mode == KernelMode && !Alertable && Interval->QuadPart == -SD_PRM_CONTENDED_PAUSE_100NS &&
              Irql <= APC_LEVEL && SdPrmIsBusy(RefuseStatus));
        Refused = FALSE;
        ++PrmPauses;
        Time += SD_PRM_CONTENDED_PAUSE_100NS;
        return PrmPauseStatus;
    }
    if (Locked) {
        /* A broker poll after about 1 ms of 10 us polls. */
        CHECK(Mode == KernelMode && !Alertable && Interval->QuadPart == -SD_POWER_SLEEP_100NS &&
              Irql <= APC_LEVEL);
        ++PollSleeps;
        Time += SD_POWER_SLEEP_100NS;
        return STATUS_SUCCESS;
    }
    CHECK(Mode == KernelMode && !Alertable && Interval->QuadPart < 0 && !Power.Settled &&
          Irql <= APC_LEVEL && Broker.State == MtkPmicBrokerStateIdle && Broker.SdPowerToken == Power.Lease);
    ++Delays;
    ULONGLONG Delay = (ULONGLONG)-Interval->QuadPart;
    Time += DelayShort ? Delay / 2 : Delay;
    DelayShort = FALSE;
    return DelayStatus;
}

static VOID
Reset(VOID)
{
    RtlZeroMemory(&Power, sizeof(Power));
    MtkPmicBrokerInitialize(&Broker);
    RtlZeroMemory(Rails, sizeof(Rails));
    RtlZeroMemory(IoBusy, sizeof(IoBusy));
    Time = AcquireAck = 0;
    LockCount = UnlockCount = GetCount = Writes = Delays = ReadCommands = Invocations = PollSleeps = 0;
    Fsm = WriteData = Response = 0;
    Irql = PASSIVE_LEVEL;
    FailOperation = CorruptOperation = MAXUSHORT;
    Locked = RejectV3 = PermanentBusy = LoseReply = StaleStep = FailUnlock = DelayShort = FALSE;
    FailWrite = DropWrite = Reenter = NoCut = FALSE;
    RefuseGet = RefuseLock = RefuseQuery = RefuseInvoke = RefuseUnlock = Refusals = PrmPauses = 0;
    RefuseOperation = MAXUSHORT;
    RefuseStatus = STATUS_PRM_INTERFACE_INACCESSIBLE;
    PrmPauseStatus = STATUS_SUCCESS;
    Refused = FALSE;
    Found = TRUE;
    DelayStatus = STATUS_SUCCESS;
    Rails[0] = 0x3200U;
    Rails[1] = 0x3400U;
    Rails[2] = 0x2004U;
    Rails[3] = 0x0100U;
    Rails[4] = 0x1000U;
    CHECK(MtkSdPowerInitialize(&Power) == STATUS_SUCCESS && GetCount == 1);
}

static VOID
TestPowerCycle(VOID)
{
    Reset();
    CHECK(MtkSdPowerInitialize(&Power) == STATUS_INVALID_PARAMETER && GetCount == 1);
    Irql = DISPATCH_LEVEL;
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_INVALID_PARAMETER && !Writes && !LockCount);
    Irql = APC_LEVEL;
    IoBusy[MtkPmicBrokerQuery] = 1;
    IoBusy[MtkPmicBrokerAcquireSdPower] = 2;
    IoBusy[MtkPmicBrokerStep] = 2;
    IoBusy[MtkPmicBrokerAck] = 1;
    DelayShort = Reenter = TRUE;
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_SUCCESS);
    CHECK(Power.Lease && Power.Lease == Broker.SdPowerToken && Broker.State == MtkPmicBrokerStateIdle &&
          Power.Settled && !Power.ModuleLocked && !Locked && Delays == 2 &&
          Time - AcquireAck >= SD_POWER_SETTLE_100NS);
    CHECK(LockCount == 1 && UnlockCount == 1 && Writes == 6 && ReadCommands == 17);
    CHECK(Rails[0] == 0x3500 && Rails[1] == 0x3D00 && Rails[2] == 0x2001 &&
          Rails[3] == 0x0101 && Rails[4] == 0x1001);
    ULONG Calls = Invocations;
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_SUCCESS && Invocations == Calls);
    Rails[4] |= 0x4000;
    CHECK(MtkSdPowerSet(&Power, FALSE) == STATUS_SUCCESS);
    CHECK(!Power.Lease && !Power.Settled && !Power.ModuleLocked &&
          !Broker.SdPowerToken && !Locked && LockCount == UnlockCount);
    CHECK(Writes == 11 && Rails[0] == 0x3200 && Rails[1] == 0x3400 &&
          Rails[2] == 0x2004 && Rails[3] == 0x0100 && Rails[4] == 0x5000);
    Calls = Invocations;
    CHECK(MtkSdPowerSet(&Power, FALSE) == STATUS_SUCCESS && Invocations == Calls);
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_SUCCESS && Power.Lease > 1);
    CHECK(MtkSdPowerSet(&Power, FALSE) == STATUS_SUCCESS && LockCount == 4 && UnlockCount == 4);
}

static VOID
TestKnownFailures(VOID)
{
    Reset();
    Found = FALSE;
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_NOT_SUPPORTED && !Locked && !Invocations);
    Found = TRUE;
    RejectV3 = TRUE;
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_NOT_SUPPORTED && !Locked && !ReadCommands);
    RejectV3 = FALSE;
    FailOperation = MtkPmicBrokerAcquireSdPower;
    PermanentBusy = TRUE;
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_DEVICE_BUSY && !Locked && !ReadCommands && !Power.Faulted);
    PermanentBusy = FALSE;
    /* Since d3e24f2 (11-29) the broker takes rails left on, as Linux
     * regulator_set_voltage does; it refuses only a VMCH enable that disagrees
     * with VMCH_EINT_LOW (enable on, EINT bit 0 off): not ours to take. */
    Rails[3] |= 1;
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_INVALID_DEVICE_STATE && !Locked && !Power.Faulted && !Writes);
    CHECK(Broker.State == MtkPmicBrokerStateIdle && !Broker.SdPowerToken);
    Rails[3] &= ~1U;
    /* VMC left on by the firmware is taken over and settled; release gives
     * every rail back as found (the broker restores its baseline), so VMC
     * stays on and VMCH, off before, goes off again. */
    Rails[4] |= 1;
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_SUCCESS && Power.Lease && Power.Settled && !Locked &&
          !Power.ModuleLocked && !Power.Faulted && Broker.SdPowerToken == Power.Lease);
    CHECK((Rails[3] & 1) && (Rails[4] & 1));
    CHECK(MtkSdPowerSet(&Power, FALSE) == STATUS_SUCCESS && !Power.Lease && !Locked && !Broker.SdPowerToken);
    CHECK(!(Rails[3] & 1) && (Rails[4] & 1));
    Rails[4] &= ~1U;
    Writes = 0;
    DelayStatus = STATUS_ALERTED;
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_UNSUCCESSFUL && Power.Lease && !Power.Settled && !Locked);
    ULONG SavedWrites = Writes;
    DelayStatus = STATUS_SUCCESS;
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_SUCCESS && Writes == SavedWrites && Power.Settled && !Locked);
    FailOperation = MtkPmicBrokerReleaseSdPower;
    PermanentBusy = TRUE;
    CHECK(MtkSdPowerSet(&Power, FALSE) == STATUS_DEVICE_BUSY && Power.Lease && !Power.Settled && !Locked);
    PermanentBusy = FALSE;
    CHECK(MtkSdPowerSet(&Power, FALSE) == STATUS_SUCCESS && !Power.Lease && !Locked);
}

static const MTK_PMIC_BROKER_IO TestIo = {Rails, ModelRead, ModelWrite, ModelTime};

static BOOLEAN
RailsOn(VOID)
{
    return Rails[0] == 0x3500 && Rails[1] == 0x3D00 && Rails[2] == 0x2001 &&
           Rails[3] == 0x0101 && Rails[4] == 0x1001;
}

static BOOLEAN
RailsAsReset(VOID)
{
    return Rails[0] == 0x3200 && Rails[1] == 0x3400 && Rails[2] == 0x2004 &&
           Rails[3] == 0x0100 && Rails[4] == 0x1000;
}

/* Another PRM caller in the module, long after the SD owner went quiet. */
static VOID
OtherClientServices(VOID)
{
    Time += 10ULL * (MTK_PMIC_BROKER_STALE_US + 1000U);
    for (ULONG Pass = 0; Pass < 64 && Broker.State != MtkPmicBrokerStateIdle; ++Pass) {
        (VOID)MtkPmicBrokerService(&Broker, &TestIo, 0);
        Time += 10000;
    }
}

/* Lost replies, a job past its time, a faulted job and a failed unlock do
 * not fault the slot or keep the module locked: the next call settles what
 * was left and goes on. */
static VOID
TestTransientOutcomes(VOID)
{
    /* The acquire's reply is lost: the broker finishes it once the owner is
     * gone, and the next acquire is given its rails. */
    Reset();
    FailOperation = MtkPmicBrokerAcquireSdPower;
    LoseReply = TRUE;
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_IO_DEVICE_ERROR && !Locked && !Power.ModuleLocked &&
          !Power.Faulted && !Power.Lease && !Power.Outstanding);
    CHECK(Broker.State == MtkPmicBrokerStatePending && !ReadCommands);
    LoseReply = FALSE;
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_SUCCESS && Power.Lease && Power.Lease == Broker.SdPowerToken &&
          !Broker.SdTokenOrphaned && Power.Settled && !Locked && PollSleeps && RailsOn());
    CHECK(Broker.State == MtkPmicBrokerStateIdle && !MtkPmicBrokerBlocksUfs(&Broker));
    CHECK(MtkSdPowerSet(&Power, FALSE) == STATUS_SUCCESS && !Power.Lease && !Broker.SdPowerToken && RailsAsReset());

    /* Steps never answered within the job's 250 ms: left outstanding, the
     * module unlocked; the next call settles it and powers on. */
    Reset();
    FailOperation = MtkPmicBrokerStep;
    PermanentBusy = TRUE;
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_IO_TIMEOUT && !Locked && !Power.ModuleLocked &&
          !Power.Faulted && !Power.Lease && Power.Outstanding == Broker.Generation && Power.OutstandingEnable);
    CHECK(Time >= SD_POWER_JOB_100NS && Time < SD_POWER_JOB_100NS + 2 * SD_POWER_SLEEP_100NS && PollSleeps);
    CHECK(Broker.State == MtkPmicBrokerStatePending && MtkPmicBrokerBlocksUfs(&Broker));
    PermanentBusy = FALSE;
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_SUCCESS && Power.Lease == Broker.SdPowerToken &&
          !Power.Outstanding && Power.Settled && !Locked && RailsOn());
    CHECK(MtkSdPowerSet(&Power, FALSE) == STATUS_SUCCESS && !Power.Lease && RailsAsReset());

    /* Malformed Step replies: asked again, then left to the next call. */
    Reset();
    StaleStep = TRUE;
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_DEVICE_DATA_ERROR && !Locked && !Power.Faulted &&
          Power.Outstanding && !Power.Lease);
    StaleStep = FALSE;
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_SUCCESS && Power.Lease == Broker.SdPowerToken &&
          !Power.Outstanding && Power.Settled && RailsOn());
    CHECK(MtkSdPowerSet(&Power, FALSE) == STATUS_SUCCESS && !Power.Lease && RailsAsReset());

    /* The acquire ran but its Ack replies are malformed: the lease counts
     * once the next call has the Ack through. */
    Reset();
    CorruptOperation = MtkPmicBrokerAck;
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_DEVICE_DATA_ERROR && !Locked && !Power.Faulted &&
          !Power.Lease && Broker.SdPowerToken && Power.Outstanding == Broker.SdPowerToken &&
          Power.OutstandingOutcome == MtkSdOutcomeCompleted && !Delays);
    CorruptOperation = MAXUSHORT;
    ULONG RailWrites = Writes;
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_SUCCESS && Power.Lease == Broker.SdPowerToken &&
          !Power.Outstanding && Power.Settled && Writes == RailWrites && Delays == 1);

    /* A WACS2 write failure faults the job; its Ack closes it once WACS2 is
     * idle. The slot is not faulted, and release later gives back the rails
     * found before the failed acquire. */
    Reset();
    FailWrite = TRUE;
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_IO_DEVICE_ERROR && !Locked && !Power.Faulted && Writes == 1 &&
          !Power.Outstanding && !Power.Lease);
    CHECK(Broker.State == MtkPmicBrokerStateIdle && !MtkPmicBrokerBlocksUfs(&Broker) && Broker.SdBaselineHeld);
    FailWrite = FALSE;
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_SUCCESS && Power.Lease && RailsOn());
    CHECK(MtkSdPowerSet(&Power, FALSE) == STATUS_SUCCESS && !Power.Lease && RailsAsReset() &&
          !Broker.SdBaselineHeld);

    /* A rail that does not take its value is a slot fault, not a PRM one. */
    Reset();
    DropWrite = TRUE;
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_IO_DEVICE_ERROR && !Locked && Power.Faulted && Writes == 1);
    CHECK(Broker.State == MtkPmicBrokerStateIdle && Broker.SdPowerFault && !MtkPmicBrokerBlocksUfs(&Broker));

    /* A failed unlock keeps the pin, which the next call unlocks again; the
     * slot is not faulted. */
    Reset();
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_SUCCESS && !Locked && LockCount == 1 && UnlockCount == 1);
    FailUnlock = TRUE;
    CHECK(MtkSdPowerSet(&Power, FALSE) == STATUS_UNSUCCESSFUL);
    CHECK(!Power.Faulted && Power.UnlockUncertain && Locked && Power.ModuleLocked && !Power.Lease &&
          !Broker.SdPowerToken && !Power.Settled && Power.UnlockRawStatus == STATUS_TIMEOUT);
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_UNSUCCESSFUL && LockCount == 2 && UnlockCount == 3);
    FailUnlock = FALSE;
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_SUCCESS && Power.Lease && !Locked && !Power.ModuleLocked &&
          !Power.UnlockUncertain && LockCount == 3 && UnlockCount == 5);
    FailUnlock = TRUE;
    CHECK(MtkSdPowerSet(&Power, FALSE) == STATUS_UNSUCCESSFUL && Locked && !Power.Lease);
    FailUnlock = FALSE;
    CHECK(MtkSdPowerDrain(&Power) == STATUS_SUCCESS && !Locked && !Power.ModuleLocked);
}

/* Jobs left outstanding are settled through the broker's record of them,
 * also after another caller has finished them for the absent owner. */
static VOID
TestLeftJobs(VOID)
{
    /* An acquire finished by takeover: the late Step and Ack are answered
     * from the broker's record and the lease is taken. */
    Reset();
    FailOperation = MtkPmicBrokerStep;
    PermanentBusy = TRUE;
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_IO_TIMEOUT && Power.Outstanding && !Power.Lease);
    PermanentBusy = FALSE;
    ULONGLONG Job = Power.Outstanding;
    OtherClientServices();
    CHECK(Broker.State == MtkPmicBrokerStateIdle && Broker.SdPowerToken == Job && Broker.SdTokenOrphaned &&
          RailsOn());
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_SUCCESS && Power.Lease == Job && !Power.Outstanding &&
          !Broker.SdTokenOrphaned && Power.Event == MtkSdPowerLeased && Power.Settled && !Locked);
    CHECK(MtkSdPowerSet(&Power, FALSE) == STATUS_SUCCESS && !Power.Lease && !Broker.SdPowerToken && RailsAsReset());

    /* A power-off asked while that acquire is still left: settled, then
     * released. */
    Reset();
    FailOperation = MtkPmicBrokerStep;
    PermanentBusy = TRUE;
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_IO_TIMEOUT && Power.Outstanding);
    PermanentBusy = FALSE;
    OtherClientServices();
    CHECK(MtkSdPowerSet(&Power, FALSE) == STATUS_SUCCESS && !Power.Lease && !Power.Outstanding &&
          Power.Event == MtkSdPowerReleased && !Broker.SdPowerToken && RailsAsReset() && !Locked);

    /* A release left outstanding while the card is powered on again: the
     * release is settled first, then the rails are taken again. */
    Reset();
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_SUCCESS && Power.Lease);
    ULONGLONG Lease = Power.Lease;
    FailOperation = MtkPmicBrokerStep;
    PermanentBusy = TRUE;
    CHECK(MtkSdPowerSet(&Power, FALSE) == STATUS_IO_TIMEOUT && Power.Lease == Lease &&
          Power.Outstanding && !Power.OutstandingEnable && !Locked && !Power.Faulted);
    PermanentBusy = FALSE;
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_SUCCESS && Power.Lease && Power.Lease != Lease &&
          Power.Lease == Broker.SdPowerToken && !Power.Outstanding && Power.Event == MtkSdPowerLeased &&
          Power.Settled && RailsOn());
    CHECK(MtkSdPowerSet(&Power, FALSE) == STATUS_SUCCESS && !Power.Lease && RailsAsReset());

    /* The same release finished by takeover: the next power-off only
     * collects it. */
    Reset();
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_SUCCESS && Power.Lease);
    FailOperation = MtkPmicBrokerStep;
    PermanentBusy = TRUE;
    CHECK(MtkSdPowerSet(&Power, FALSE) == STATUS_IO_TIMEOUT && Power.Outstanding);
    PermanentBusy = FALSE;
    OtherClientServices();
    CHECK(Broker.State == MtkPmicBrokerStateIdle && !Broker.SdPowerToken && RailsAsReset());
    ULONG RailWrites = Writes;
    CHECK(MtkSdPowerSet(&Power, FALSE) == STATUS_SUCCESS && !Power.Lease && !Power.Outstanding &&
          Writes == RailWrites && !Locked);
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_SUCCESS && Power.Lease && RailsOn());
}

/* Firmware rails at the handoff: UEFI MsdcDxe leaves VMCH and VMC on at
 * 3.3 V, VMCH through VMCH_EINT_LOW (PcdSdVmchEint 1). */
static VOID
FirmwareRails(VOID)
{
    Rails[0] = 0x3500U;
    Rails[1] = 0x3D00U;
    Rails[2] = 0x2001U;
    Rails[3] = 0x0101U;
    Rails[4] = 0x1001U;
}

/*
 * STATUS_PRM_INTERFACE_INACCESSIBLE (the PRM interface not open, during boot
 * until after IoInitSystem) and STATUS_PRM_CONCURRENT_OPERATION (another
 * caller inside the module) mean the call did not run. Nothing waits for PRM
 * and neither faults the slot. While PRM is closed the firmware rails are
 * used; the first power operation with PRM open takes them under a lease.
 */
static VOID
TestPrmNotRun(VOID)
{
    /* ExGetPrmInterface only at PASSIVE_LEVEL. */
    Reset();
    RtlZeroMemory(&Power, sizeof(Power));
    Irql = APC_LEVEL;
    CHECK(MtkSdPowerInitialize(&Power) == STATUS_INVALID_PARAMETER && GetCount == 1);
    Irql = PASSIVE_LEVEL;
    CHECK(MtkSdPowerInitialize(&Power) == STATUS_SUCCESS && GetCount == 2);

    /* Boot, PRM closed: power-on adopts the firmware rails at once. */
    Reset();
    FirmwareRails();
    RefuseLock = MAXULONG;
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_SUCCESS && Power.Settled && !Power.Lease &&
          !Locked && !Power.ModuleLocked && !Power.Faulted && Power.Firmware == MtkSdFirmwareOn);
    CHECK(Power.Event == MtkSdPowerAdopted && Power.Cause == STATUS_PRM_INTERFACE_INACCESSIBLE &&
          LockCount == 1 && !PrmPauses && !Delays && !Time && !Writes && !ReadCommands && !Invocations);
    /* sdport's power-off after identification is deferred, rails untouched. */
    CHECK(MtkSdPowerSet(&Power, FALSE) == STATUS_SUCCESS && !Power.Settled && !Power.Faulted &&
          Power.Firmware == MtkSdFirmwareOffDeferred && Power.Event == MtkSdPowerOffDeferred &&
          Power.Cause == STATUS_PRM_INTERFACE_INACCESSIBLE && !Writes && (Rails[3] & 1) && (Rails[4] & 1));
    /* The card's START powers on again: adopted again. */
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_SUCCESS && Power.Settled &&
          Power.Firmware == MtkSdFirmwareOn && Power.Event == MtkSdPowerAdopted && LockCount == 3);
    /* PRM open: the first power-on takes the firmware rails under a lease
     * with nothing to write, then the usual 20 ms settle. */
    RefuseLock = 0;
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_SUCCESS && Power.Lease && Power.Settled && !Locked &&
          Power.Firmware == MtkSdFirmwareNone && Power.Event == MtkSdPowerAdoptionLeased &&
          Power.Cause == STATUS_SUCCESS && Broker.SdPowerToken == Power.Lease && !Writes && Delays == 1);
    /* From here the usual rules. Release restores the rails the broker found:
     * the firmware's, still on. */
    CHECK(MtkSdPowerSet(&Power, FALSE) == STATUS_SUCCESS && !Power.Lease && !Locked &&
          Power.Event == MtkSdPowerReleased && !Writes && (Rails[3] & 1) && (Rails[4] & 1));
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_SUCCESS && Power.Lease && Power.Event == MtkSdPowerLeased);

    /* Power-off after adoption with PRM open: lease taken and given back. */
    Reset();
    FirmwareRails();
    RefuseLock = 1;
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_SUCCESS && Power.Event == MtkSdPowerAdopted);
    CHECK(MtkSdPowerSet(&Power, FALSE) == STATUS_SUCCESS && !Power.Lease && !Locked && !Power.Settled &&
          Power.Firmware == MtkSdFirmwareNone && Power.Event == MtkSdPowerAdoptionReleased &&
          LockCount == 2 && UnlockCount == 1 && !Writes && (Rails[3] & 1) && (Rails[4] & 1) &&
          Broker.State == MtkPmicBrokerStateIdle && !Broker.SdPowerToken);

    /* A deferred power-off is finished the same way at the first call with
     * PRM open; after that a power-off has nothing to do. */
    Reset();
    FirmwareRails();
    RefuseLock = 2;
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_SUCCESS && Power.Event == MtkSdPowerAdopted);
    CHECK(MtkSdPowerSet(&Power, FALSE) == STATUS_SUCCESS && Power.Event == MtkSdPowerOffDeferred);
    CHECK(MtkSdPowerSet(&Power, FALSE) == STATUS_SUCCESS && Power.Event == MtkSdPowerAdoptionReleased &&
          Power.Firmware == MtkSdFirmwareNone && !Locked && !Writes);
    ULONG Calls = Invocations;
    CHECK(MtkSdPowerSet(&Power, FALSE) == STATUS_SUCCESS && Power.Event == MtkSdPowerNoChange &&
          Invocations == Calls);

    /* Rails the firmware did not turn on: power-on is still reported, and
     * the card cannot answer sdport's first commands. */
    Reset();
    RefuseLock = MAXULONG;
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_SUCCESS && Power.Event == MtkSdPowerAdopted &&
          !(Rails[3] & 1) && !(Rails[4] & 1) && !Writes);

    /* A one-off inaccessible unlock receives one immediate close-only retry. */
    Reset();
    RefuseUnlock = 1;
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_SUCCESS && Power.Lease && !Locked &&
          !Power.ModuleLocked && !Power.Faulted && LockCount == 1 && UnlockCount == 2 &&
          Power.Settled && Power.UnlockRawStatus == STATUS_SUCCESS);

    /* Both attempts refused: never report success with the global pin held.
     * A close-only teardown releases it without any extra firmware request. */
    Reset();
    RefuseUnlock = MAXULONG;
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_DEVICE_NOT_READY && Power.Lease && Locked &&
          Power.ModuleLocked && !Power.Faulted && !Power.Settled && UnlockCount == 2 &&
          Power.UnlockRawStatus == STATUS_PRM_INTERFACE_INACCESSIBLE);
    ULONG Accepted = Invocations, RailWrites = Writes;
    CHECK(MtkSdPowerSet(&Power, FALSE) == STATUS_DEVICE_NOT_READY && Power.Lease &&
          Invocations == Accepted && Writes == RailWrites && UnlockCount == 4 && LockCount == 1);
    RefuseUnlock = 0;
    CHECK(MtkSdPowerDrain(&Power) == STATUS_SUCCESS && Power.Lease && !Locked &&
          !Power.ModuleLocked && LockCount == 1 && UnlockCount == 5 &&
          Invocations == Accepted && Writes == RailWrites);
    CHECK(MtkSdPowerSet(&Power, FALSE) == STATUS_SUCCESS && !Power.Lease && !Locked &&
          LockCount == 2 && UnlockCount == 6);

    /* Terminal contention and a subsequent drain do not repeat release. */
    Reset();
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_SUCCESS);
    RefuseStatus = STATUS_PRM_MODULE_ALREADY_LOCKED;
    RefuseUnlock = MAXULONG;
    CHECK(MtkSdPowerSet(&Power, FALSE) == STATUS_DEVICE_BUSY && !Power.Lease && Locked &&
          !Power.Faulted && Power.ModuleLocked && UnlockCount == 52 &&
          PrmPauses == 50 && Power.UnlockRawStatus == STATUS_PRM_MODULE_ALREADY_LOCKED);
    Accepted = Invocations;
    RefuseUnlock = 0;
    CHECK(MtkSdPowerSet(&Power, FALSE) == STATUS_SUCCESS && !Locked && !Power.ModuleLocked &&
          Invocations == Accepted && LockCount == 2 && UnlockCount == 53);
    Irql = DISPATCH_LEVEL;
    CHECK(MtkSdPowerDrain(&Power) == STATUS_INVALID_PARAMETER && UnlockCount == 53);
    Irql = PASSIVE_LEVEL;

    /* A release that did not run keeps the lease and unlocks cleanly: not ready, no fault. */
    Reset();
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_SUCCESS && Power.Lease && !Locked);
    RefuseOperation = MtkPmicBrokerReleaseSdPower;
    RefuseInvoke = 1;
    CHECK(MtkSdPowerSet(&Power, FALSE) == STATUS_DEVICE_NOT_READY && Power.Lease && !Locked &&
          !Power.Faulted && Broker.SdPowerToken == Power.Lease);
    CHECK(MtkSdPowerSet(&Power, FALSE) == STATUS_SUCCESS && !Power.Lease && !Locked);

    /* Contention on a session call: 1 ms pauses at PASSIVE_LEVEL, then on. */
    Reset();
    RefuseStatus = STATUS_PRM_CONCURRENT_OPERATION;
    RefuseLock = 3;
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_SUCCESS && Power.Lease && Power.Event == MtkSdPowerLeased &&
          LockCount == 4 && PrmPauses == 3 && !Power.Faulted);
    /* Up to 50 ms, then busy: nothing held, nothing faulted. */
    Reset();
    RefuseStatus = STATUS_PRM_CONCURRENT_OPERATION;
    RefuseLock = MAXULONG;
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_DEVICE_BUSY && !Power.Lease && !Locked && !Power.Faulted &&
          Power.Firmware == MtkSdFirmwareNone && Power.Event == MtkSdPowerNoChange);
    CHECK(PrmPauses == 50 && LockCount == 51 && Time == SD_PRM_CONTENDED_LIMIT_100NS);
    RefuseLock = 0;
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_SUCCESS && Power.Lease);
    /* A failed pause ends it at once. */
    Reset();
    RefuseStatus = STATUS_PRM_CONCURRENT_OPERATION;
    RefuseLock = 3;
    PrmPauseStatus = STATUS_ALERTED;
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_DEVICE_BUSY && LockCount == 1 && PrmPauses == 1 &&
          !Power.Faulted);
    /* APC_LEVEL also pauses on contention (KeDelayExecutionThread is valid <= APC_LEVEL). */
    Reset();
    Irql = APC_LEVEL;
    RefuseStatus = STATUS_PRM_MODULE_ALREADY_LOCKED;
    RefuseLock = 2;
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_SUCCESS && Power.Lease && !Locked &&
          LockCount == 3 && PrmPauses == 2 && !Power.Faulted);
    /* Persistent STATUS_PRM_MODULE_ALREADY_LOCKED: up to 50 ms, then busy, nothing held. */
    Reset();
    RefuseStatus = STATUS_PRM_MODULE_ALREADY_LOCKED;
    RefuseLock = MAXULONG;
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_DEVICE_BUSY && !Power.Lease && !Locked && !Power.Faulted &&
          PrmPauses == 50 && LockCount == 51 && Time == SD_PRM_CONTENDED_LIMIT_100NS);
    /* Above APC_LEVEL (DISPATCH_LEVEL), SdPrmContended never pauses. */
    {
        SD_PRM_CONTENTION C = {0};
        Irql = DISPATCH_LEVEL;
        CHECK(!SdPrmContended(&C, STATUS_PRM_CONCURRENT_OPERATION) && !C.Started);
        CHECK(!SdPrmContended(&C, STATUS_PRM_MODULE_ALREADY_LOCKED) && !C.Started);
        Irql = PASSIVE_LEVEL;
    }

    /* Contention on an invocation is a wire Busy, at any IRQL and inside the
     * job too; no pause. */
    Reset();
    RefuseStatus = STATUS_PRM_CONCURRENT_OPERATION;
    RefuseOperation = MtkPmicBrokerQuery;
    RefuseInvoke = 3;
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_SUCCESS && Power.Lease && Refusals == 3 && !PrmPauses);
    Reset();
    Irql = APC_LEVEL;
    RefuseStatus = STATUS_PRM_CONCURRENT_OPERATION;
    RefuseOperation = MtkPmicBrokerStep;
    RefuseInvoke = 5;
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_SUCCESS && Power.Lease && !Power.Faulted && !PrmPauses);
    /* An accepted job kept out past its 250 ms is left to the next call,
     * with the module unlocked and the slot not faulted. */
    Reset();
    RefuseStatus = STATUS_PRM_CONCURRENT_OPERATION;
    RefuseOperation = MtkPmicBrokerStep;
    RefuseInvoke = MAXULONG;
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_IO_TIMEOUT && !Power.Faulted && !Locked && !PrmPauses &&
          PollSleeps && Power.Outstanding && Broker.State == MtkPmicBrokerStatePending);
    RefuseInvoke = 0;
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_SUCCESS && Power.Lease == Broker.SdPowerToken &&
          !Power.Outstanding && !Locked);

    /* Firmware rails in use and the first call kept out: they stay in use. */
    Reset();
    FirmwareRails();
    RefuseLock = 1;
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_SUCCESS && Power.Event == MtkSdPowerAdopted);
    RefuseStatus = STATUS_PRM_CONCURRENT_OPERATION;
    RefuseLock = MAXULONG;
    CHECK(MtkSdPowerSet(&Power, FALSE) == STATUS_SUCCESS && Power.Event == MtkSdPowerOffDeferred &&
          Power.Cause == STATUS_DEVICE_BUSY && !Power.Faulted && PrmPauses == 50);
    RefuseLock = 0;
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_SUCCESS && Power.Lease &&
          Power.Event == MtkSdPowerAdoptionLeased);
}

/* Hibernation starts the firmware, and with it the broker, again. SDPORT does
 * not power the card down for it, so the slot still has its lease. */
static VOID
FirmwareRestart(VOID)
{
    MtkPmicBrokerInitialize(&Broker);
    Fsm = 0;
    FirmwareRails();
}

static VOID
TestHibernate(VOID)
{
    Reset();
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_SUCCESS && Power.Lease);
    FirmwareRestart();
    /* D0 after the resume uses the rails the firmware left on. */
    ULONG Calls = Invocations;
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_SUCCESS && Power.Settled && Invocations == Calls);
    /* The next D3 gives up a lease this broker does not know: no fault, the
     * rails stay as the firmware set them, and D0 takes them under a lease. */
    CHECK(MtkSdPowerSet(&Power, FALSE) == STATUS_SUCCESS && !Power.Faulted && !Power.Lease &&
          !Power.Settled && !Locked && Power.Firmware == MtkSdFirmwareOffDeferred &&
          Power.Event == MtkSdPowerReleased && RailsOn());
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_SUCCESS && Power.Lease &&
          Power.Lease == Broker.SdPowerToken && Power.Settled && !Locked && RailsOn() &&
          Power.Firmware == MtkSdFirmwareNone && Power.Event == MtkSdPowerAdoptionLeased);
    CHECK(MtkSdPowerSet(&Power, FALSE) == STATUS_SUCCESS && !Power.Lease && !Broker.SdPowerToken &&
          Power.Event == MtkSdPowerReleased);
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_SUCCESS && Power.Lease == Broker.SdPowerToken);

    /* A power-on asked for twice over the same restart. */
    FirmwareRestart();
    CHECK(MtkSdPowerSet(&Power, FALSE) == STATUS_SUCCESS && !Power.Lease && !Power.Faulted);
    FirmwareRestart();
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_SUCCESS && Power.Lease == Broker.SdPowerToken);

    /* Jobs that were left when the firmware went: both are made again, and
     * the release ends like any stale lease. */
    for (ULONG Pass = 0; Pass < 3; ++Pass) {
        Reset();
        if (Pass != 0) {
            CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_SUCCESS && Power.Lease);
        }
        FailOperation = MtkPmicBrokerStep;
        PermanentBusy = TRUE;
        CHECK(MtkSdPowerSet(&Power, Pass == 0) == STATUS_IO_TIMEOUT && Power.Outstanding);
        PermanentBusy = FALSE;
        FirmwareRestart();
        CHECK(MtkSdPowerSet(&Power, Pass != 2) == STATUS_SUCCESS && !Power.Outstanding &&
              !Power.Faulted && !Locked && Power.Settled == (Pass != 2) && RailsOn());
        CHECK(Power.Lease == Broker.SdPowerToken && (Power.Lease != 0) == (Pass != 2) &&
              Power.Firmware == (Pass != 2 ? MtkSdFirmwareNone : MtkSdFirmwareOffDeferred));
        CHECK(MtkSdPowerSet(&Power, FALSE) == STATUS_SUCCESS && !Power.Lease);
        CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_SUCCESS && Power.Lease == Broker.SdPowerToken);
    }

    /* A rail the broker found faulty is refused at the next power-on. */
    Reset();
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_SUCCESS && Power.Lease);
    Broker.SdPowerFault = 1;
    CHECK(MtkSdPowerSet(&Power, FALSE) == STATUS_SUCCESS);
    ULONG RailWrites = Writes;
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_INVALID_DEVICE_STATE && !Power.Lease && !Power.Settled &&
          Writes == RailWrites && !Locked);
}

/* The last step for a card that no longer answers: the rails go down and up,
 * and a card found at 1.8 V starts again at 3.3 V. */
static VOID
TestCut(VOID)
{
    /* Firmware that cannot do it says so, and nothing changed. */
    Reset();
    NoCut = TRUE;
    FirmwareRails();
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_SUCCESS && Power.Lease);
    ULONGLONG Lease = Power.Lease;
    ULONG RailWrites = Writes;
    Power.Cut = TRUE;
    CHECK(MtkSdPowerSet(&Power, FALSE) == STATUS_NOT_SUPPORTED && Power.Lease == Lease && Power.Settled &&
          !Power.Faulted && !Locked && Writes == RailWrites && RailsOn() && Broker.SdPowerToken == Lease);
    /* While PRM is closed there is no other way to the rails either. */
    Reset();
    FirmwareRails();
    RefuseLock = MAXULONG;
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_SUCCESS && Power.Event == MtkSdPowerAdopted);
    Power.Cut = TRUE;
    CHECK(MtkSdPowerSet(&Power, FALSE) == STATUS_DEVICE_NOT_READY && Power.Settled &&
          Power.Firmware == MtkSdFirmwareOn && !Power.Faulted && RailsOn());

    /* The card in 1.8 V signalling keeps VMC there until the cut. */
    for (ULONG Stale = 0; Stale < 2; ++Stale) {
        Reset();
        FirmwareRails();
        Rails[1] = 0x3400U;
        CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_SUCCESS && Power.Lease && Rails[1] == 0x3400U);
        if (Stale) {
            FirmwareRestart();
            Rails[1] = 0x3400U;
        }
        Power.Cut = TRUE;
        IoBusy[MtkPmicBrokerReleaseSdPower] = 2;
        if (Stale) {
            /* The rails are taken again first, at the call after this one. */
            CHECK(MtkSdPowerSet(&Power, FALSE) == STATUS_DEVICE_BUSY && !Power.Lease && !Power.Faulted &&
                  (Rails[3] & 1) && (Rails[4] & 1));
        }
        CHECK(MtkSdPowerSet(&Power, FALSE) == STATUS_SUCCESS && !Power.Lease && !Power.Settled && !Locked &&
              Power.Event == MtkSdPowerCut && !(Rails[3] & 1) && !(Rails[4] & 1) && !(Rails[2] & 1));
        Power.Cut = FALSE;
        CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_SUCCESS && Power.Lease == Broker.SdPowerToken &&
              Power.Settled && Power.Event == MtkSdPowerLeased && RailsOn());
    }

    /* A release left the rails on: without a lease they are taken again first. */
    Reset();
    FirmwareRails();
    CHECK(MtkSdPowerSet(&Power, TRUE) == STATUS_SUCCESS && MtkSdPowerSet(&Power, FALSE) == STATUS_SUCCESS &&
          !Power.Lease && RailsOn());
    Power.Cut = TRUE;
    for (ULONG Again = 0; Again < 2; ++Again) {
        CHECK(MtkSdPowerSet(&Power, FALSE) == STATUS_SUCCESS && !Power.Lease && !Power.Settled && !Locked &&
              Power.Event == MtkSdPowerCut && !(Rails[3] & 1) && !(Rails[4] & 1));
    }
}

ULONG
TestMain(VOID)
{
    TestPowerCycle();
    TestKnownFailures();
    TestTransientOutcomes();
    TestLeftJobs();
    TestPrmNotRun();
    TestHibernate();
    TestCut();
    return Failure;
}
