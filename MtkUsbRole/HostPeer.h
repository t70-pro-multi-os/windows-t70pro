/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once
#include <ntddk.h>

static const GUID GUID_MTK_USB_ROLE_HOST_PEER =
  {0xeb3ec667,0x33eb,0x4a78,{0xa3,0x29,0xe1,0x24,0x5f,0x2a,0x74,0xb9}};

#define MTK_USB_ROLE_HOST_PEER_VERSION 1U

/* The connector verified external PD power and released the charger's data pins.
 * These values are distinct from a locally sourced MTCV sample. */
#define MTK_USB_HOST_EXTERNAL_CC1 0x11000001U
#define MTK_USB_HOST_EXTERNAL_CC2 0x11000002U

typedef struct {
  ULONGLONG Token;
  ULONG PowerPath; /* MTK_MUSB_PLATFORM_POWER_PATH_ID_LOW_HUB or TYPEC_ONLY */
  ULONG TypecSample; /* MTCV, external PD evidence, or zero for the pogo hub. */
} MTK_USB_ROLE_HOST_LEASE;

/* Notification at DISPATCH_LEVEL. Stop admission and queue passive work.
 * The parent retains clocks, mappings and GPIO route through Release. */
typedef VOID (NTAPI MTK_USB_ROLE_HOST_KICK)(PVOID Context);

typedef struct {
  INTERFACE Header;
  /* PASSIVE. Obtain the exclusive controller after the prior role has stopped. */
  NTSTATUS (NTAPI *Acquire)(PVOID Context, MTK_USB_ROLE_HOST_KICK *Kick,
                            PVOID KickContext, MTK_USB_ROLE_HOST_LEASE *Lease);
  /* DISPATCH-safe. STATUS_DEVICE_NOT_READY closes admission on revocation. */
  NTSTATUS (NTAPI *Read)(PVOID Context, ULONGLONG Token, MTK_USB_ROLE_HOST_LEASE *Lease);
  /* PASSIVE, after IRQ and every MAC/PHY user have drained. Clean describes
   * the child's shutdown result. The parent verifies idle before reassigning. */
  VOID (NTAPI *Release)(PVOID Context, ULONGLONG Token, BOOLEAN Clean);
} MTK_USB_ROLE_HOST_PEER;
