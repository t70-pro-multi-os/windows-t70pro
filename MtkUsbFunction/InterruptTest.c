/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* ARM64 offline test of the GSIV160 interrupt callbacks in Interrupt.c. The
 * provider's L1 accessors are modeled as MtkUsbRole implements them: the
 * token must be the live function lease, reads at 0xa0/0xa4, writes at 0xa4
 * with the PIO groups only. The level line is L1INTS & L1INTM. */
#include "UsbFunction.h"

/* Unmodeled WDF functions must never execute in this probe. */
static WDFFUNC Unmodeled[WdfFunctionTableNumEntries];
const WDFFUNC *WdfFunctions = Unmodeled;
PWDF_DRIVER_GLOBALS WdfDriverGlobals;
BOOLEAN WdfClientVersionHigherThanFramework;
ULONG WdfStructureCount;
WDF_STRUCT_INFO WdfStructures;

#define TEST_DEVICE ((WDFDEVICE)(ULONG_PTR)0x100)
#define TEST_IRQ ((WDFINTERRUPT)(ULONG_PTR)0x200)
#define TEST_DPC ((WDFDPC)(ULONG_PTR)0x300)
#define TEST_TOKEN 7ULL

static FN_DEVICE Device;
static ULONGLONG ProviderToken;
static ULONG L1Status, L1Mask;
static ULONG Reads, Writes, Dpcs, Kicks, Syncs;
static BOOLEAN ReadFails, ReadAllOnes, DropWrites, InLock, Misuse;

static BOOLEAN NTAPI ModelReadL1(PVOID Context, ULONGLONG Token, ULONG Offset, PULONG Value)
{
  if (Context != &Device || !Value) Misuse = TRUE;
  if (!Token || Token != ProviderToken || (Offset != 0xa0 && Offset != 0xa4) || ReadFails) return FALSE;
  ++Reads;
  *Value = ReadAllOnes ? MAXULONG : Offset == 0xa0 ? L1Status : L1Mask;
  return TRUE;
}

static BOOLEAN NTAPI ModelWriteL1(PVOID Context, ULONGLONG Token, ULONG Offset, ULONG Value)
{
  if (Context != &Device) Misuse = TRUE;
  if (!Token || Token != ProviderToken || Offset != 0xa4 || (Value & ~0x07U)) return FALSE;
  ++Writes;
  if (!DropWrites) L1Mask = Value;
  return TRUE;
}

static BOOLEAN LineAsserted(VOID) { return (L1Status & L1Mask) != 0; }

static WDFDEVICE ProbeGetDevice(WDFINTERRUPT Interrupt)
{
  if (Interrupt != TEST_IRQ) Misuse = TRUE;
  return TEST_DEVICE;
}
static FN_DEVICE *ProbeDeviceContext(WDFOBJECT Object)
{
  if (Object != (WDFOBJECT)TEST_DEVICE) Misuse = TRUE;
  return &Device;
}
static BOOLEAN ProbeDpcEnqueue(WDFDPC Dpc)
{
  if (Dpc != TEST_DPC) Misuse = TRUE;
  ++Dpcs;
  return TRUE;
}
static WDFOBJECT ProbeDpcParent(WDFDPC Dpc)
{
  if (Dpc != TEST_DPC) Misuse = TRUE;
  return (WDFOBJECT)TEST_DEVICE;
}
static BOOLEAN ProbeSynchronize(WDFINTERRUPT Interrupt, PFN_WDF_INTERRUPT_SYNCHRONIZE Callback, WDFCONTEXT Context)
{
  if (Interrupt != TEST_IRQ || InLock) Misuse = TRUE;
  ++Syncs;
  InLock = TRUE;
  BOOLEAN Result = Callback(Interrupt, Context);
  InLock = FALSE;
  return Result;
}
VOID NTAPI FnKick(PVOID Context)
{
  if (Context != &Device) Misuse = TRUE;
  ++Kicks;
}

static CM_PARTIAL_RESOURCE_DESCRIPTOR Resources[2];
static ULONG ResourceCount, Creates;
static WDF_INTERRUPT_CONFIG Created;
static ULONG ProbeResourceCount(WDFCMRESLIST List)
{
  UNREFERENCED_PARAMETER(List);
  return ResourceCount;
}
static PCM_PARTIAL_RESOURCE_DESCRIPTOR ProbeResource(WDFCMRESLIST List, ULONG Index)
{
  UNREFERENCED_PARAMETER(List);
  return Index < ResourceCount ? &Resources[Index] : NULL;
}
static NTSTATUS ProbeInterruptCreate(WDFDEVICE Owner, PWDF_INTERRUPT_CONFIG Config,
                                     PWDF_OBJECT_ATTRIBUTES Attributes, WDFINTERRUPT *Interrupt)
{
  if (Owner != TEST_DEVICE || Attributes != WDF_NO_OBJECT_ATTRIBUTES || !Config || !Interrupt) Misuse = TRUE;
  ++Creates;
  Created = *Config;
  *Interrupt = TEST_IRQ;
  return STATUS_SUCCESS;
}

#define WdfInterruptGetDevice ProbeGetDevice
#define FnDeviceContext ProbeDeviceContext
#define WdfDpcEnqueue ProbeDpcEnqueue
#define WdfDpcGetParentObject ProbeDpcParent
#define WdfInterruptSynchronize ProbeSynchronize
#define WdfCmResourceListGetCount ProbeResourceCount
#define WdfCmResourceListGetDescriptor ProbeResource
#define WdfInterruptCreate ProbeInterruptCreate
#include "Interrupt.c"

#define CHECK(X) do { if (!(X)) return __LINE__; } while (0)

/* KMDF runs the ISR and EvtInterruptEnable/Disable at DIRQL under the lock. */
static BOOLEAN Isr(VOID)
{
  InLock = TRUE;
  BOOLEAN Claimed = FnInterruptIsr(TEST_IRQ, 0);
  InLock = FALSE;
  return Claimed;
}
static NTSTATUS Enable(VOID)
{
  InLock = TRUE;
  NTSTATUS Status = FnInterruptEnable(TEST_IRQ, TEST_DEVICE);
  InLock = FALSE;
  return Status;
}
static NTSTATUS Disable(VOID)
{
  InLock = TRUE;
  NTSTATUS Status = FnInterruptDisable(TEST_IRQ, TEST_DEVICE);
  InLock = FALSE;
  return Status;
}

/* D0 entry took the lease; KMDF connected the line, nothing enabled yet. */
static VOID Start(VOID)
{
  RtlZeroMemory(&Device, sizeof(Device));
  Device.Device = TEST_DEVICE;
  Device.Irq = TEST_IRQ;
  Device.IrqDpc = TEST_DPC;
  Device.Peer.Header.Context = &Device;
  Device.Peer.ReadL1 = ModelReadL1;
  Device.Peer.WriteL1 = ModelWriteL1;
  Device.Lease.Token = ProviderToken = TEST_TOKEN;
  L1Status = L1Mask = 0;
  Reads = Writes = Dpcs = Kicks = Syncs = 0;
  ReadFails = ReadAllOnes = DropWrites = InLock = Misuse = FALSE;
}

/* Connected before EvtInterruptEnable: an enable left by a previous owner or
 * the firmware is masked and claimed, without a DPC; then nothing is ours. */
static ULONG TestBeforeEnable(VOID)
{
  Start();
  L1Mask = 0x07; L1Status = 0x04;
  CHECK(LineAsserted() && Isr() && !LineAsserted() && L1Mask == 0);
  CHECK(!Dpcs && !Device.IrqEpoch && !Device.IrqLive && !Device.IrqFault);
  const ULONG Before = Writes;
  CHECK(!Isr() && Writes == Before && !Dpcs);

  /* Groups this child does not own (QMU 0x20, DMA 0x08) are dropped by the
   * enable mask instead of failing D0 entry. */
  L1Mask = 0x2f; L1Status = 0x20;
  CHECK(Enable() == STATUS_SUCCESS && L1Mask == 0 && !LineAsserted());
  CHECK(Device.IrqLive && Device.IrqEnabled && !Device.IrqFault && FnInterruptUsable(&Device));

  /* Without a lease the enable refuses and touches nothing. */
  Start();
  Device.Lease.Token = 0;
  CHECK(Enable() == STATUS_DEVICE_NOT_READY && !Device.IrqLive && !Writes && !Reads);
  return Misuse ? __LINE__ : 0;
}

static ULONG TestLive(VOID)
{
  Start();
  CHECK(Enable() == STATUS_SUCCESS);
  LONG Epoch = Device.IrqEpoch;
  CHECK(FnArmInterruptLocked(&Device, Epoch) && L1Mask == 0x07 && Syncs == 1);

  /* An owned event: every group masked, the DPC runs the worker. */
  L1Status = 0x04;
  CHECK(Isr() && L1Mask == 0 && !LineAsserted() && Dpcs == 1 && Device.IrqEpoch == Epoch + 1);
  FnInterruptDpc(TEST_DPC);
  CHECK(Kicks == 1);
  /* The worker's rearm from before the ISR is stale; the current one arms. */
  CHECK(FnArmInterruptLocked(&Device, Epoch) && L1Mask == 0);
  L1Status = 0;
  CHECK(FnArmInterruptLocked(&Device, Device.IrqEpoch) && L1Mask == 0x07);

  /* Nothing enabled pending (the worker acknowledged it first): not ours. */
  const ULONG Before = Writes;
  CHECK(!Isr() && Writes == Before && Dpcs == 1);

  /* A group this child does not own, enabled behind its back and asserting,
   * used to be refused forever. It is masked and claimed now, and the rearm
   * leaves only the PIO groups. */
  L1Mask = 0x27; L1Status = 0x20;
  CHECK(Isr() && L1Mask == 0 && !LineAsserted() && Dpcs == 2);
  CHECK(FnArmInterruptLocked(&Device, Device.IrqEpoch) && L1Mask == 0x07 && !LineAsserted());
  CHECK(FnInterruptUsable(&Device));
  return Misuse ? __LINE__ : 0;
}

/* The mask write does not take: the child faults, its worker is told once,
 * and later interrupts keep retrying the mask, claimed, until it takes. */
static ULONG TestMaskFault(VOID)
{
  Start();
  CHECK(Enable() == STATUS_SUCCESS && FnArmInterruptLocked(&Device, Device.IrqEpoch) && L1Mask == 0x07);
  DropWrites = TRUE;
  L1Status = 0x01;
  CHECK(Isr() && LineAsserted() && Device.IrqFault && !Device.IrqLive && Dpcs == 1);
  CHECK(!FnInterruptUsable(&Device) && !FnArmInterruptLocked(&Device, Device.IrqEpoch));
  const ULONG Before = Writes;
  CHECK(Isr() && LineAsserted() && Writes == Before + 1 && Dpcs == 1);
  DropWrites = FALSE;
  CHECK(Isr() && !LineAsserted() && L1Mask == 0 && Dpcs == 1);
  CHECK(!Isr() && Dpcs == 1);
  return Misuse ? __LINE__ : 0;
}

/* Registers that do not answer give no proof of a source: unclaimed, with a
 * blind mask, and a live child faults and kicks its worker exactly once. */
static ULONG TestUnreadable(VOID)
{
  for (ULONG Case = 0; Case < 2; ++Case) {
    Start();
    CHECK(Enable() == STATUS_SUCCESS && FnArmInterruptLocked(&Device, Device.IrqEpoch) && L1Mask == 0x07);
    L1Status = 0x02;
    if (Case) ReadAllOnes = TRUE; else ReadFails = TRUE;
    CHECK(!Isr() && Device.IrqFault && !Device.IrqLive && Dpcs == 1 && Writes == 3);
    CHECK(L1Mask == 0 && !LineAsserted());
    CHECK(!Isr() && Dpcs == 1);
  }
  return Misuse ? __LINE__ : 0;
}

/* D0 exit: the pre-interrupt close masks under the lock, EvtInterruptDisable
 * masks again whether or not the child is still live, and an interrupt in
 * between is still claimed. After Release the ISR leaves the MMIO alone. */
static ULONG TestStop(VOID)
{
  Start();
  CHECK(Enable() == STATUS_SUCCESS && FnArmInterruptLocked(&Device, Device.IrqEpoch) && L1Mask == 0x07);
  FnMaskInterruptLocked(&Device, TRUE);
  CHECK(!Device.IrqLive && L1Mask == 0 && !Device.IrqFault);
  L1Mask = 0x04; L1Status = 0x04;
  CHECK(Isr() && !LineAsserted() && !Dpcs);
  L1Mask = 0x07;
  CHECK(Disable() == STATUS_SUCCESS && L1Mask == 0 && !Device.IrqEnabled && !Device.IrqFault);

  /* A child whose interrupt already faulted still masks at disable. */
  Start();
  CHECK(Enable() == STATUS_SUCCESS);
  InterlockedExchange(&Device.IrqFault, 1);
  InterlockedExchange(&Device.IrqLive, 0);
  L1Mask = 0x07; L1Status = 0x04;
  CHECK(Disable() == STATUS_SUCCESS && L1Mask == 0 && !LineAsserted());

  /* After the lease is returned the controller may belong to the host child. */
  RtlZeroMemory(&Device.Lease, sizeof(Device.Lease));
  ProviderToken = 9;
  L1Mask = 0x07;
  const ULONG R = Reads, W = Writes;
  CHECK(!Isr() && Reads == R && Writes == W && L1Mask == 0x07 && !Dpcs);
  CHECK(Disable() == STATUS_SUCCESS && Writes == W);
  return Misuse ? __LINE__ : 0;
}

/* Only the exclusive level GSIV160 is connected, with these callbacks. */
static ULONG TestPrepare(VOID)
{
  static const struct { USHORT Flags; UCHAR Share; ULONG Vector; BOOLEAN Valid; } Cases[] = {
    {CM_RESOURCE_INTERRUPT_LEVEL_SENSITIVE, CmResourceShareDeviceExclusive, 160, TRUE},
    {CM_RESOURCE_INTERRUPT_LATCHED, CmResourceShareDeviceExclusive, 160, FALSE},
    {CM_RESOURCE_INTERRUPT_LEVEL_SENSITIVE, CmResourceShareShared, 160, FALSE},
    {CM_RESOURCE_INTERRUPT_LEVEL_SENSITIVE, CmResourceShareDeviceExclusive, 161, FALSE},
  };
  for (ULONG I = 0; I < RTL_NUMBER_OF(Cases); ++I) {
    Start();
    Device.Irq = NULL;
    Creates = 0;
    RtlZeroMemory(Resources, sizeof(Resources));
    Resources[0].Type = CmResourceTypeMemory;
    Resources[1].Type = CmResourceTypeInterrupt;
    Resources[1].Flags = Cases[I].Flags;
    Resources[1].ShareDisposition = Cases[I].Share;
    Resources[1].u.Interrupt.Vector = Cases[I].Vector;
    ResourceCount = 2;
    NTSTATUS Status = FnPrepareInterrupt(&Device, (WDFCMRESLIST)1, (WDFCMRESLIST)1);
    if (!Cases[I].Valid) {
      CHECK(Status == STATUS_DEVICE_CONFIGURATION_ERROR && !Creates && !Device.Irq);
      continue;
    }
    CHECK(Status == STATUS_SUCCESS && Creates == 1 && Device.Irq == TEST_IRQ);
    CHECK(Created.EvtInterruptIsr == FnInterruptIsr && !Created.EvtInterruptDpc &&
          Created.EvtInterruptEnable == FnInterruptEnable &&
          Created.EvtInterruptDisable == FnInterruptDisable && !Created.AutomaticSerialization &&
          Created.InterruptRaw == &Resources[1] && Created.InterruptTranslated == &Resources[1]);
  }
  return Misuse ? __LINE__ : 0;
}

ULONG TestMain(VOID)
{
  ULONG Result = TestPrepare();
  if (!Result) Result = TestBeforeEnable();
  if (!Result) Result = TestLive();
  if (!Result) Result = TestMaskFault();
  if (!Result) Result = TestUnreadable();
  if (!Result) Result = TestStop();
  return Result;
}
