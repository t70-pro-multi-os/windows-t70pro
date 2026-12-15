// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_HEADSET_INTERFACE_H
#define MTK_HEADSET_INTERFACE_H
#include "ButtonsCore.h"

/* Private kernel query interface on KPD0. The ACCDET owner must hold
 * the interface reference until End returns, serialize reports, and
 * request a fresh session after D0 loss. All methods are PASSIVE_LEVEL.
 * Begin only after confirming a microphone accessory. End on removal.
 * Report returns a MTK_HEADSET_KEY, never a GPIO button index. */
#define MTK_HEADSET_KEYS_VERSION 2U
/* Auto requires the v8 PMIC provider. v7 callers can continue passing
 * the previously verified calibration byte. No zero-trim fallback. */
#define MTK_HEADSET_TRIM_AUTO 0xFFFFU
#define MTK_HEADSET_KEYS_DEVICE_GUID \
  {0x128ac482,0x29e1,0x4a49,{0x90,0xbf,0x49,0x02,0x61,0x37,0x73,0x08}}
#define MTK_HEADSET_KEYS_QUERY_GUID \
  {0x03d47ed9,0x6911,0x448e,{0xbe,0x5a,0x2a,0xc6,0x13,0x42,0x12,0xd3}}

typedef struct {
  INTERFACE Header;
  NTSTATUS (NTAPI *Begin)(PVOID Context, PULONGLONG Session);
  NTSTATUS (NTAPI *Report)(PVOID Context, ULONGLONG Session,
                           const MTK_HEADSET_SAMPLE *Sample, PUCHAR Key);
  NTSTATUS (NTAPI *End)(PVOID Context, ULONGLONG Session);
  /* v2: pass MTK_HEADSET_TRIM_AUTO or a verified ACCDET low byte. Recheck
   * attachment, AB and EINT after the read and before calling Report.
   * A failed read leaves the output untouched; report VoltageValid=0. */
  NTSTATUS (NTAPI *ReadMillivolts)(PVOID Context, ULONGLONG Session,
                                  USHORT Trim, PUSHORT Millivolts);
} MTK_HEADSET_KEYS_INTERFACE;

#endif
