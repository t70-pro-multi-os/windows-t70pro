/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_HEADSET_ROUTE_INTERFACE_H
#define MTK_HEADSET_ROUTE_INTERFACE_H
#include <wdm.h>
#include <stdint.h>

#define MTK_HEADSET_ROUTE_VERSION 1U
#define MTK_HEADSET_ROUTE_DEVICE_GUID \
  {0x4922a3d1,0xf845,0x4598,{0xa5,0x2d,0x61,0x8b,0x73,0x24,0x0e,0x11}}
#define MTK_HEADSET_ROUTE_QUERY_GUID \
  {0x5c5f8ef3,0x6bf1,0x4e92,{0x9d,0xa7,0x2b,0xf0,0x4c,0x88,0x1a,0x62}}
#define MTK_HEADSET_ROUTE_NOTIFY_VERSION 1U
#define MTK_HEADSET_ROUTE_NOTIFY_QUERY_GUID \
  {0xc225f174,0x433d,0x4572,{0x9f,0x36,0x9b,0x1c,0x75,0x3e,0xf5,0x10}}

/* GPIO46/47 lease is ready and still agrees with the live Type-C audio state. */
#define MTK_HEADSET_ROUTE_OUTPUT 0x00000001U
/* OUTPUT plus a confirmed AB1 microphone observation for this route. */
#define MTK_HEADSET_ROUTE_MIC    0x00000002U

/* PASSIVE_LEVEL snapshot. Caller sets Size and Reserved=0. Flags=0 is a
 * successful unavailable snapshot. Sequence is nonzero and advances when
 * route readiness or confirmed microphone availability materially changes;
 * a VBUS-only Type-C update preserves it. */
typedef struct {
  uint32_t Size,Sequence,Flags,Reserved;
} MTK_HEADSET_ROUTE_STATE;

/* Keep Header's WDF interface reference held for the entire time Query may be
 * called. That reference pins the KPD0 device/context across D0 and removal. */
typedef struct {
  INTERFACE Header;
  NTSTATUS (NTAPI *Query)(PVOID Context,MTK_HEADSET_ROUTE_STATE *State);
} MTK_HEADSET_ROUTE_INTERFACE;
/* One PASSIVE_LEVEL subscriber. The callback runs under the provider lock and
 * must only queue consumer work. Unsubscribe waits for any callback to finish. */
typedef VOID (NTAPI *MTK_HEADSET_ROUTE_CHANGED)(
  PVOID Context,const MTK_HEADSET_ROUTE_STATE *State);

typedef struct {
  INTERFACE Header;
  NTSTATUS (NTAPI *Subscribe)(PVOID Context,
      MTK_HEADSET_ROUTE_CHANGED Changed,PVOID ChangedContext,
      PULONGLONG Token,MTK_HEADSET_ROUTE_STATE *State);
  NTSTATUS (NTAPI *Unsubscribe)(PVOID Context,ULONGLONG Token);
} MTK_HEADSET_ROUTE_NOTIFY_INTERFACE;

#endif
