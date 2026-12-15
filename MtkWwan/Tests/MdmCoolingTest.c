/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* ARM64 production callbacks and queue-0 path, with memory-backed CCIF. */
#include "../MdmDeviceContext.h"

static MDM_DEVICE Model;
static uint64_t Normal[100000], Exception[18000];
static unsigned Writes, Fail;

static int Read(void *Context, uint32_t Offset, uint32_t *Value)
{
    UNREFERENCED_PARAMETER(Context);
    if (Fail || Offset != 4) return 1;
    *Value = 0;
    return 0;
}

static int Write(void *Context, uint32_t Offset, uint32_t Value)
{
    UNREFERENCED_PARAMETER(Context);
    if ((Offset != 4 || Value != 1) && (Offset != 12 || Value)) return 1;
    ++Writes;
    return 0;
}

#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)
int TestMain(void)
{
    MDM_DEVICE *D = &Model;
    MTK_CCIF_HIF *H = &D->Control.Hif;
    CHECK(MtkCcifHifInitialize(H, Normal, sizeof(Normal), Exception, sizeof(Exception)) == MtkCcifHifOk);
    D->Control.Ap = (MTK_CCCI_CCIF_IO){D, Read, Write};
    MdmPassiveCooling(D, 50);
    MdmPassiveCooling(D, 101);
    CHECK(!H->TxPackets && D->CoolingReduction == 50);
    ServiceCooling(D, 10);
    CHECK(!Writes);
    D->Active = 1;
    D->Ready = 1;
    ServiceCooling(D, 20);
    CHECK(!Writes);
    D->Control.Boot.State = MtkMdBootReady;
    D->Control.Stopping = 1;
    ServiceCooling(D, 30);
    CHECK(!Writes);
    D->Control.Stopping = 0;
    ServiceCooling(D, 40);
    CHECK(Writes == 2 && H->TxPackets == 1 && D->Cooling.SentState == 4);
    ServiceCooling(D, 50);
    CHECK(Writes == 2 && H->TxPackets == 1);
    D->Removed = 1;
    MdmPassiveCooling(D, 0);
    ServiceCooling(D, 60);
    CHECK(Writes == 2 && H->TxPackets == 1);
    D->Removed = 0;
    Fail = 1;
    ServiceCooling(D, 70);
    CHECK(D->Cooling.NotifyPending && H->TxPackets == 2 && D->Cooling.SentState == 7);
    Fail = 0;
    ServiceCooling(D, 169);
    CHECK(Writes == 2 && H->TxPackets == 2);
    ServiceCooling(D, 170);
    CHECK(Writes == 4 && H->TxPackets == 2 && !D->Cooling.NotifyPending);
    MdmPassiveCooling(D, 100);
    ServiceCooling(D, 180);
    CHECK(Writes == 6 && H->TxPackets == 3 && !D->Cooling.SentState);
    return 0;
}
