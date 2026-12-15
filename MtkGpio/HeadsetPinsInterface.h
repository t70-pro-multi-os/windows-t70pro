/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_HEADSET_PINS_INTERFACE_H
#define MTK_HEADSET_PINS_INTERFACE_H
#include <wdm.h>
static const GUID GUID_DEVINTERFACE_MTK_HEADSET_PINS =
  {0x14380749,0xca37,0x4011,{0xb4,0x24,0xd7,0xfb,0x13,0x65,0x61,0xdd}};
static const GUID GUID_MTK_HEADSET_PINS_V1 =
  {0x4574fe87,0x4089,0x4ac1,{0x98,0xc1,0x78,0x22,0x36,0xa5,0xe5,0xbc}};
/* PASSIVE_LEVEL. Keep the query reference until release. Begin only after
 * Ra/Ra. Stop revokes the token and isolates both lines. On a stale token
 * recheck attachment and start the full detection sequence again. */
typedef struct {
  INTERFACE Header;
  NTSTATUS (NTAPI *Begin)(PVOID Context,PULONGLONG Token);
  NTSTATUS (NTAPI *SelectMic)(PVOID Context,ULONGLONG Token,BOOLEAN Swap);
  NTSTATUS (NTAPI *Check)(PVOID Context,ULONGLONG Token);
  NTSTATUS (NTAPI *End)(PVOID Context,ULONGLONG Token);
} MTK_HEADSET_PINS_INTERFACE;
#endif
