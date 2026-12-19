/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "UsbFunction.h"

#define FN_GSIV 160U
#define FN_L1INTS 0xa0U
#define FN_L1INTM 0xa4U
#define FN_L1_OWNED 0x07U  /* TX, RX, USB common */

static EVT_WDF_INTERRUPT_ISR FnInterruptIsr;
EVT_WDF_DPC FnInterruptDpc;
static EVT_WDF_INTERRUPT_ENABLE FnInterruptEnable;
static EVT_WDF_INTERRUPT_DISABLE FnInterruptDisable;
static EVT_WDF_INTERRUPT_SYNCHRONIZE FnInterruptSync;

static BOOLEAN FnReadL1(FN_DEVICE *D, ULONG Offset, PULONG Value)
{
  return D->Peer.ReadL1(D->Peer.Header.Context, D->Lease.Token, Offset, Value) && *Value != MAXULONG;
}

/* The interrupt lock protects the entire mask write. Interrupt routines never
 * acquire the transfer lock. The token is valid until interrupt rundown.
 * L1INTM holds exactly Groups afterwards: a level-1 group this child does not
 * own (DMA, QMU, ...) has nobody to acknowledge it, so every write drops it,
 * as MtkUsb does. The provider refuses values outside the PIO groups. */
static BOOLEAN FnSetL1(FN_DEVICE *D, ULONG Groups)
{
  ULONG Verify;
  return D->Peer.WriteL1(D->Peer.Header.Context, D->Lease.Token, FN_L1INTM, Groups) &&
         FnReadL1(D, FN_L1INTM, &Verify) && Verify == Groups;
}

static BOOLEAN FnChangeL1(FN_DEVICE *D, ULONG Groups)
{
  if (FnSetL1(D, Groups)) return TRUE;
  InterlockedExchange(&D->IrqFault, 1);
  InterlockedExchange(&D->IrqLive, 0);
  return FALSE;
}

/* GSIV160 is an exclusive level line driven by L1INTS & L1INTM. The GIC
 * re-delivers a line the ISR refuses at once, so a FALSE return while the
 * controller still asserts it keeps the CPU at DIRQL for good (0x133 with a
 * random victim, a black screen or a hang). Whenever the lease's registers
 * answer and an enabled group is pending, every group is masked and the
 * interrupt claimed, whatever the state: before EvtInterruptEnable, after the
 * D0 exit mask, after a fault, and for groups this child does not own. The
 * core owns INTRUSB/INTRTX/INTRRX and their acknowledgement, so only a live
 * child queues the DPC that runs its worker; the worker rearms the owned
 * groups. FALSE means nothing enabled was pending (nothing was masked), or
 * the registers did not answer at all, which a live child treats as a fault. */
static BOOLEAN FnInterruptIsr(WDFINTERRUPT Interrupt, ULONG MessageId)
{
  FN_DEVICE *D = FnDeviceContext(WdfInterruptGetDevice(Interrupt));
  ULONG Status, Mask;
  UNREFERENCED_PARAMETER(MessageId);
  BOOLEAN Live = FnInterruptUsable(D);
  if (!FnReadL1(D, FN_L1INTS, &Status) || !FnReadL1(D, FN_L1INTM, &Mask)) {
    /* No proof of any source. Try a blind mask; a live worker fails the link. */
    (VOID)D->Peer.WriteL1(D->Peer.Header.Context, D->Lease.Token, FN_L1INTM, 0);
    InterlockedExchange(&D->IrqFault, 1);
    if (InterlockedExchange(&D->IrqLive, 0)) (VOID)WdfDpcEnqueue(D->IrqDpc);
    return FALSE;
  }
  if (!(Status & Mask)) return FALSE;
  if (Live) InterlockedIncrement(&D->IrqEpoch);
  (VOID)FnChangeL1(D, 0);
  /* A failed mask also ends Live; the worker then fails the link. */
  if (Live) (VOID)WdfDpcEnqueue(D->IrqDpc);
  return TRUE;
}

VOID FnInterruptDpc(WDFDPC Dpc)
{
  FnKick(FnDeviceContext(WdfDpcGetParentObject(Dpc)));
}

static NTSTATUS FnInterruptEnable(WDFINTERRUPT Interrupt, WDFDEVICE Device)
{
  FN_DEVICE *D = FnDeviceContext(Device);
  UNREFERENCED_PARAMETER(Interrupt);
  if (!D->Lease.Token) return STATUS_DEVICE_NOT_READY;
  InterlockedExchange(&D->IrqFault, 0);
  if (!FnChangeL1(D, 0)) return STATUS_IO_DEVICE_ERROR;
  InterlockedExchange(&D->IrqLive, 1);
  InterlockedExchange(&D->IrqEnabled, 1);
  return STATUS_SUCCESS;
}

/* KMDF calls this under the interrupt lock before it disconnects the line,
 * in D0 exit and in a post-interrupt D0 entry failure. Mask every group while
 * the lease still holds the registers, live or not, so the line cannot be
 * left asserted for the next role's child. A mask failure is sticky and is
 * passed to Release as dirty. */
static NTSTATUS FnInterruptDisable(WDFINTERRUPT Interrupt, WDFDEVICE Device)
{
  FN_DEVICE *D = FnDeviceContext(Device);
  UNREFERENCED_PARAMETER(Interrupt);
  InterlockedExchange(&D->IrqLive, 0);
  if (D->Lease.Token) (VOID)FnChangeL1(D, 0);
  InterlockedExchange(&D->IrqEnabled, 0);
  return STATUS_SUCCESS;
}

typedef struct {
  ULONG Groups;
  LONG Epoch;
  BOOLEAN Close;
} FN_IRQ_UPDATE;

static BOOLEAN FnInterruptSync(WDFINTERRUPT Interrupt, WDFCONTEXT Context)
{
  FN_DEVICE *D = FnDeviceContext(WdfInterruptGetDevice(Interrupt));
  FN_IRQ_UPDATE *Update = Context;
  if (!D->IrqLive) return FALSE;
  if (Update->Groups && (D->IrqFault || Update->Epoch != D->IrqEpoch))
    return D->IrqFault == 0;  /* A newer ISR owns the mask and queued its DPC. */
  BOOLEAN Clean = FnChangeL1(D, Update->Groups);
  if (Update->Close) InterlockedExchange(&D->IrqLive, 0);
  return Clean;
}

BOOLEAN FnInterruptUsable(FN_DEVICE *D)
{
  return InterlockedCompareExchange(&D->IrqLive, 0, 0) != 0 &&
         InterlockedCompareExchange(&D->IrqFault, 0, 0) == 0;
}

BOOLEAN FnArmInterruptLocked(FN_DEVICE *D, LONG Epoch)
{
  FN_IRQ_UPDATE Update = {FN_L1_OWNED, Epoch, FALSE};
  return D->Irq && FnInterruptUsable(D) && WdfInterruptSynchronize(D->Irq, FnInterruptSync, &Update);
}

VOID FnMaskInterruptLocked(FN_DEVICE *D, BOOLEAN Close)
{
  FN_IRQ_UPDATE Update = {0, 0, Close};
  if (D->Irq && InterlockedCompareExchange(&D->IrqLive, 0, 0))
    (VOID)WdfInterruptSynchronize(D->Irq, FnInterruptSync, &Update);
}

static BOOLEAN FnExclusiveLine(const CM_PARTIAL_RESOURCE_DESCRIPTOR *R)
{
  return R && R->Type == CmResourceTypeInterrupt &&
         !(R->Flags & (CM_RESOURCE_INTERRUPT_MESSAGE | CM_RESOURCE_INTERRUPT_LATCHED)) &&
         (R->ShareDisposition == CmResourceShareDeviceExclusive ||
          R->ShareDisposition == CmResourceShareDriverExclusive);
}

NTSTATUS FnPrepareInterrupt(FN_DEVICE *D, WDFCMRESLIST Raw, WDFCMRESLIST Translated)
{
  PCM_PARTIAL_RESOURCE_DESCRIPTOR RawIrq = NULL, TranslatedIrq = NULL;
  ULONG Count = WdfCmResourceListGetCount(Raw);
  if (Count != WdfCmResourceListGetCount(Translated)) return STATUS_DEVICE_CONFIGURATION_ERROR;
  for (ULONG I = 0; I < Count; ++I) {
    PCM_PARTIAL_RESOURCE_DESCRIPTOR R = WdfCmResourceListGetDescriptor(Raw, I);
    PCM_PARTIAL_RESOURCE_DESCRIPTOR T = WdfCmResourceListGetDescriptor(Translated, I);
    if (!R || !T) return STATUS_DEVICE_CONFIGURATION_ERROR;
    if (R->Type != CmResourceTypeInterrupt && T->Type != CmResourceTypeInterrupt) continue;
    if (RawIrq || !FnExclusiveLine(R) || !FnExclusiveLine(T) || R->u.Interrupt.Vector != FN_GSIV)
      return STATUS_DEVICE_CONFIGURATION_ERROR;
    RawIrq = R;
    TranslatedIrq = T;
  }
  if (!RawIrq) return STATUS_DEVICE_CONFIGURATION_ERROR;

  WDF_INTERRUPT_CONFIG Config;
  WDF_INTERRUPT_CONFIG_INIT(&Config, FnInterruptIsr, NULL);
  Config.AutomaticSerialization = FALSE;
  Config.EvtInterruptEnable = FnInterruptEnable;
  Config.EvtInterruptDisable = FnInterruptDisable;
  Config.InterruptRaw = RawIrq;
  Config.InterruptTranslated = TranslatedIrq;
  return WdfInterruptCreate(D->Device, &Config, WDF_NO_OBJECT_ATTRIBUTES, &D->Irq);
}
