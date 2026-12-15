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

/* The interrupt lock protects the entire mask RMW. Interrupt routines never
 * acquire the transfer lock. The token is valid until interrupt rundown. */
static BOOLEAN FnSetL1(FN_DEVICE *D, ULONG Mask, ULONG Groups)
{
  ULONG Verify;
  return D->Peer.WriteL1(D->Peer.Header.Context, D->Lease.Token, FN_L1INTM,
                         (Mask & ~FN_L1_OWNED) | Groups) &&
         D->Peer.ReadL1(D->Peer.Header.Context, D->Lease.Token, FN_L1INTM, &Verify) &&
         Verify != MAXULONG && (Verify & FN_L1_OWNED) == Groups;
}

static BOOLEAN FnChangeL1(FN_DEVICE *D, ULONG Groups)
{
  ULONG Read;
  if (D->Peer.ReadL1(D->Peer.Header.Context, D->Lease.Token, FN_L1INTM, &Read) &&
      Read != MAXULONG && FnSetL1(D, Read, Groups)) return TRUE;

  InterlockedExchange(&D->IrqFault, 1);
  InterlockedExchange(&D->IrqLive, 0);
  return FALSE;
}

static BOOLEAN FnInterruptIsr(WDFINTERRUPT Interrupt, ULONG MessageId)
{
  FN_DEVICE *D = FnDeviceContext(WdfInterruptGetDevice(Interrupt));
  ULONG Status, Mask;
  UNREFERENCED_PARAMETER(MessageId);
  if (!D->IrqLive) return FALSE;
  if (!D->Peer.ReadL1(D->Peer.Header.Context, D->Lease.Token, FN_L1INTS, &Status) ||
      !D->Peer.ReadL1(D->Peer.Header.Context, D->Lease.Token, FN_L1INTM, &Mask) ||
      Status == MAXULONG || Mask == MAXULONG) {
    InterlockedExchange(&D->IrqFault, 1);
    (VOID)FnChangeL1(D, 0);
    InterlockedExchange(&D->IrqLive, 0);
    (VOID)WdfDpcEnqueue(D->IrqDpc);
    return FALSE;  /* No proof of an owned source. */
  }
  if (!(Status & Mask & FN_L1_OWNED)) return FALSE;
  InterlockedIncrement(&D->IrqEpoch);
  if (!FnSetL1(D, Mask, 0)) {
    InterlockedExchange(&D->IrqFault, 1);
    InterlockedExchange(&D->IrqLive, 0);
  }
  /* The core owns INTRUSB/INTRTX/INTRRX, including acknowledgement. */
  (VOID)WdfDpcEnqueue(D->IrqDpc);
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

static NTSTATUS FnInterruptDisable(WDFINTERRUPT Interrupt, WDFDEVICE Device)
{
  FN_DEVICE *D = FnDeviceContext(Device);
  UNREFERENCED_PARAMETER(Interrupt);
  if (InterlockedExchange(&D->IrqLive, 0) && D->Lease.Token)
    (VOID)FnChangeL1(D, 0);
  InterlockedExchange(&D->IrqEnabled, 0);
  /* A mask failure is sticky and is passed to Release as dirty. */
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
