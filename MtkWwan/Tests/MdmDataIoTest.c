/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Execute the production callbacks through the real executor against RAM. */
#include "../MdmData.h"

static unsigned Reads, Writes;
static ULONG FakeRead(volatile ULONG *Register) { ++Reads; return *Register; }
static void FakeWrite(volatile ULONG *Register, ULONG Value) { ++Writes; *Register = Value; }
#undef READ_REGISTER_ULONG
#undef WRITE_REGISTER_ULONG
#define READ_REGISTER_ULONG FakeRead
#define WRITE_REGISTER_ULONG FakeWrite
#include "../MdmDataIo.h"

#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)
static MDM_DATA Model;
static ULONG Pd[PAGE_SIZE / sizeof(ULONG)];

static int OldWriteConvention(void *Context, uint8_t Region, uint32_t Offset, uint32_t Value)
{
    return DpmaifWrite32(Context, Region, Offset, Value) ? 0 : -1;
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
    return 0;
}
