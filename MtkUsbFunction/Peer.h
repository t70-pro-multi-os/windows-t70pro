/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once

#include <ntddk.h>
#include "FunctionCore.h"

/* Provided below the UFX child, by the owner of the controller and connector.
 * The child owns its translated interrupt. The provider retains the MMIO. */
static const GUID GUID_MTK_USB_FUNCTION_PEER_V1 =
  {0xc1de3983,0x1854,0x4e48,{0xac,0xa0,0xc8,0xdc,0xde,0xc0,0x34,0x5b}};

#define MTK_USB_FUNCTION_PEER_VERSION 2
enum {
  MtkUsbFnExclusive = 1U << 0,
  MtkUsbFnPhyReady = 1U << 1,
  MtkUsbFnUfp = 1U << 2,
  MtkUsbFnDirectMux = 1U << 3,
  MtkUsbFnExternalVbus = 1U << 4,
  MtkUsbFnDataLinesReleased = 1U << 5,
  MtkUsbFnSourceOff = 1U << 6,
  MtkUsbFnReady = 0x7fU
};

typedef VOID (NTAPI MTK_USB_FN_KICK)(PVOID Context);
typedef struct {
  ULONGLONG Token;
  MTK_MUSB_FUNCTION_IO Io;
} MTK_USB_FN_LEASE;

typedef struct {
  INTERFACE Header;
  /* PASSIVE. Transfer sole controller ownership with the old role drained.
   * Registers/clock remain usable until Release, even after Ready goes false.
   * Kick on readiness changes at IRQL <= DISPATCH_LEVEL. Latch revocation
   * through Release; the child owns interrupt notification. */
  NTSTATUS (NTAPI *Acquire)(PVOID Context, MTK_USB_FN_KICK *Kick, PVOID KickContext,
                            MTK_USB_FN_LEASE *Lease);
  /* DISPATCH-safe, bounded, never calls Kick inline. Revalidate all flags. */
  ULONG (NTAPI *Ready)(PVOID Context, ULONGLONG Token);
  /* Reserved legacy slot. Version 2 consumers may receive NULL. */
  VOID (NTAPI *Rearm)(PVOID Context, ULONGLONG Token);
  /* PASSIVE. Drain all Kick calls. If Clean is false the peer must isolate
   * the controller and prove pull-up off before it gives anyone the MMIO. */
  VOID (NTAPI *Release)(PVOID Context, ULONGLONG Token, BOOLEAN Clean);
  /* DIRQL-safe ordered 32-bit reads at 0xa0/0xa4 and writes at 0xa4 only.
   * A write carries only the PIO groups (0x07); the provider refuses others.
   * The token and mapping stay valid until Release, including revocation. */
  BOOLEAN (NTAPI *ReadL1)(PVOID Context, ULONGLONG Token, ULONG Offset, PULONG Value);
  BOOLEAN (NTAPI *WriteL1)(PVOID Context, ULONGLONG Token, ULONG Offset, ULONG Value);
  /* PASSIVE. Confirm the connector and data-line release for Token. The
   * provider serializes setting POWER.SOFTCONN with lease revocation.
   * Clearing POWER.SOFTCONN stays legal through Release. */
  NTSTATUS (NTAPI *ConfirmAttach)(PVOID Context, ULONGLONG Token);
} MTK_USB_FN_PEER;
