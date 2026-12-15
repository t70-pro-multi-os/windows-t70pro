/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_PMIC_GATE_INTERFACE_H
#define MTK_PMIC_GATE_INTERFACE_H
#include <wdm.h>
static const GUID GUID_DEVINTERFACE_MTK_PMIC_IRQ_GATE =
  {0x1a63e888,0x61b8,0x46d8,{0xbf,0x46,0x3c,0xba,0xbf,0xc2,0x4a,0x5f}};
static const GUID GUID_MTK_PMIC_IRQ_GATE_INTERFACE_V1 =
  {0x6941d991,0xad24,0x419f,{0x81,0x0d,0xb0,0xde,0x16,0x63,0x4b,0x80}};
/* GPIO188 only. Call at PASSIVE_LEVEL with a live query-interface reference.
 * Acquire masks the enabled shared PMIC route across GpioClx ISR completion.
 * Release requires the same token and a deasserted PMIC line. Disable and
 * controller detach revoke the token. STATUS_DEVICE_BUSY permits a retry. */
typedef struct {
  INTERFACE Header;
  NTSTATUS (NTAPI *Acquire)(PVOID Context,PULONGLONG Token);
  NTSTATUS (NTAPI *Release)(PVOID Context,ULONGLONG Token);
} MTK_PMIC_IRQ_GATE_INTERFACE;
#endif
