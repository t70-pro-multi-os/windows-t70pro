/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Execute the production callbacks through the real executor against RAM. */
#include "../MdmData.h"

static unsigned Reads, Writes, PollReads, PollClearAt;
static volatile ULONG *PollClearRegister;
static ULONG FakeRead(volatile ULONG *Register)
{
    ++Reads;
    if (Register == PollClearRegister && PollClearAt && ++PollReads == PollClearAt)
        *Register &= ~0x80000000U;
    return *Register;
}
static void FakeWrite(volatile ULONG *Register, ULONG Value) { ++Writes; *Register = Value; }
#undef READ_REGISTER_ULONG
#undef WRITE_REGISTER_ULONG
#define READ_REGISTER_ULONG FakeRead
#define WRITE_REGISTER_ULONG FakeWrite
#include "../MdmDataIo.h"
#include "../MdmPowerLease.h"

#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)
static MDM_DATA Model;
static ULONG Pd[PAGE_SIZE / sizeof(ULONG)];

static int OldWriteConvention(void *Context, uint8_t Region, uint32_t Offset, uint32_t Value)
{
    return DpmaifWrite32(Context, Region, Offset, Value) ? 0 : -1;
}


static NTSTATUS ReleaseStatus;
static unsigned Acquires, Releases;
static NTSTATUS NTAPI AcquirePower(PVOID Context, PULONGLONG Token)
{
    (void)Context;
    ++Acquires;
    *Token = 7;
    return STATUS_SUCCESS;
}
static NTSTATUS NTAPI ReleasePower(PVOID Context, ULONGLONG Token)
{
    (void)Context;
    if (Token != 7)
        return STATUS_INVALID_PARAMETER;
    ++Releases;
    return ReleaseStatus;
}
static int CheckLease(void)
{
    const MTK_MD_POWER_INTERFACE Provider = {.Acquire=AcquirePower, .Release=ReleasePower};
    ULONGLONG Token = 0;
    CHECK(MdmLeaseAcquire(&Provider, &Token) == STATUS_SUCCESS && Token == 7 && Acquires == 1);
    ReleaseStatus = STATUS_DEVICE_BUSY;
    CHECK(MdmLeaseRelease(&Provider, &Token) == STATUS_DEVICE_BUSY && Token == 7 && Releases == 1);
    CHECK(MdmLeaseAcquire(&Provider, &Token) == STATUS_DEVICE_BUSY && Token == 7 && Acquires == 1);
    ReleaseStatus = STATUS_PENDING;
    CHECK(MdmLeaseRelease(&Provider, &Token) == STATUS_UNSUCCESSFUL && Token == 7 && Releases == 2);
    ReleaseStatus = STATUS_SUCCESS;
    CHECK(MdmLeaseRelease(&Provider, &Token) == STATUS_SUCCESS && !Token && Releases == 3);
    CHECK(MdmLeaseRelease(&Provider, &Token) == STATUS_SUCCESS && Releases == 3);
    return 0;
}

int TestMain(void)
{
    MDM_DATA *D = &Model;
    const MTK_DPMAIF_HW_IO Io = {D, DpmaifRead32, DpmaifWrite32, PollStep};
    const MTK_DPMAIF_HW_OP Ops[] = {
        { .Region=MtkDpmaifHwRegionPdUl, .Kind=MtkDpmaifHwWrite,
          .Offset=PD_DRB_ADD, .Mask=UINT32_MAX, .Value=0x30 },
        { .Region=MtkDpmaifHwRegionPdUl, .Kind=MtkDpmaifHwUpdate,
          .Offset=PD_DRB_ADD, .Mask=0x0f, .Value=0x02 },
        { .Region=MtkDpmaifHwRegionPdUl, .Kind=MtkDpmaifHwPollMaskedEqual,
          .Offset=PD_DRB_ADD, .Mask=0xff, .Value=0x32, .PollLimit=1 },
    };
    MTK_DPMAIF_HW_EXEC_DIAG Diag;
    uint32_t Value = 0;
    D->Registers[MtkDpmaifHwRegionPdUl] = Pd;
    const MTK_DPMAIF_HW_IO OldIo = {D, DpmaifRead32, OldWriteConvention, PollStep};
    CHECK(MtkDpmaifApplyQueueInitPlanDiag(Ops, RTL_NUMBER_OF(Ops), &OldIo, &Diag)
          == MtkDpmaifHwExecIoError);
    CHECK(Diag.Index == 1 && Reads == 0 && Writes == 1);
    Pd[PD_DRB_ADD / 4] = 0;
    Writes = 0;
    CHECK(MtkDpmaifApplyQueueInitPlanDiag(Ops, RTL_NUMBER_OF(Ops), &Io, &Diag)
          == MtkDpmaifHwExecSuccess);
    CHECK(Reads == 2 && Writes == 2 && Pd[PD_DRB_ADD / 4] == 0x32);
    CHECK(Diag.Index == 3 && Diag.LastValueValid && Diag.LastValue == 0x32);
    /* Production PollStep must not cancel a stock per-operation 1.6M poll
       at the old aggregate 100K boundary. The fake BAT bit clears at 100001. */
    const MTK_DPMAIF_HW_OP LongPoll = {
        .Region=MtkDpmaifHwRegionPdUl, .Kind=MtkDpmaifHwPollClear,
        .Offset=PD_DRB_ADD, .Mask=0x80000000U, .Value=0, .PollLimit=150000U,
    };
    Pd[PD_DRB_ADD / 4] = 0x80000000U;
    PollClearRegister = &Pd[PD_DRB_ADD / 4]; PollClearAt = 100001U; PollReads = 0;
    CHECK(MtkDpmaifApplyQueueInitPlanDiag(&LongPoll,1,&Io,&Diag)==MtkDpmaifHwExecSuccess);
    CHECK(PollReads==100001U && Diag.Index==1U && Diag.LastValueValid && Diag.LastValue==0U);
    PollClearRegister = NULL; PollClearAt = PollReads = 0;
    CHECK(!DpmaifRead32(D, MtkDpmaifHwRegionAoUl, 0, &Value));
    CHECK(!DpmaifRead32(D, MtkDpmaifHwRegionPdUl, 1, &Value));
    CHECK(!DpmaifWrite32(D, MtkDpmaifHwRegionPdUl, PAGE_SIZE, 1));
    Pd[PD_DRB_ADD / 4] = MAXULONG;
    CHECK(MtkDpmaifApplyQueueInitPlanDiag(Ops + 1, 1, &Io, &Diag) == MtkDpmaifHwExecIoError);
    CHECK(!Diag.LastValueValid && Writes == 2);
    Pd[PD_DRB_ADD / 4] = 0;
    CHECK(Doorbell(D, PD_DRB_ADD, 4, 0));
    CHECK(Pd[PD_DRB_ADD / 4] == (ADD_BUSY | 4) && Writes == 3);
    CHECK(!Doorbell(D, PD_DRB_ADD, 6, 0) && Writes == 3);
    Pd[PD_DRB_CONSUMER / 4] = 8;
    D->TxWrite = 4;
    BOOLEAN Advanced = FALSE;
    CHECK(ReclaimTx(D, &Advanced) && Advanced && D->TxRead == 4);
    Pd[PD_DRB_CONSUMER / 4] = MAXULONG;
    CHECK(!ReclaimTx(D, &Advanced));
    return CheckLease();
}
