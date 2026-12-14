// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_CONN_BTIF_INTERFACE_H
#define MTK_CONN_BTIF_INTERFACE_H

#include <ntddk.h>
#include "RadioChannels.h"

static const GUID GUID_DEVINTERFACE_MTK_CONN_BTIF =
    {0x144355e1,0x3df1,0x4ca5,{0x9a,0x8d,0xc3,0xba,0x9b,0x16,0xf2,0xc1}};
static const GUID GUID_MTK_CONN_BTIF_INTERFACE_V1 =
    {0x02e2384f,0x809c,0x4077,{0x91,0x9a,0x38,0x25,0xe1,0x69,0xab,0x56}};
static const GUID GUID_MTK_CONN_BTIF_INTERFACE_V2 =
    {0x456dc751,0x1724,0x43f1,{0xa0,0x55,0x90,0x57,0x17,0xd8,0x35,0xa6}};
static const GUID GUID_MTK_CONN_BTIF_INTERFACE_V3 =
    {0x85c54e50,0xbaa2,0x4303,{0xab,0xcf,0x9d,0xc9,0x46,0x80,0x75,0xac}};
#define MTK_CONN_BTIF_INTERFACE_VERSION 2U
#define MTK_CONN_BTIF_VERSION_3 3U
static const GUID GUID_MTK_CONN_BTIF_INTERFACE_V4 =
    {0x1bf45192,0xef03,0x48d1,{0xa9,0x2d,0x4c,0x4a,0xc1,0x16,0x16,0x85}};
#define MTK_CONN_BTIF_VERSION_4 4U

typedef NTSTATUS (NTAPI MTK_CONN_BTIF_ACCESS)(PVOID Context);

/*
 * Hold an interface reference from Acquire until Release. All operations run
 * at PASSIVE_LEVEL. Access holds the supplier's hardware lock while it calls
 * the client. Use a bounded callback for register I/O, with no WDF lifecycle
 * calls, waits on other workers or calls back into this interface.
 * Drain client work before Release. Quiesced means the peer and host FIFO can
 * stop. Otherwise withdraw BTIF access and leave clock recovery to CONN Stop.
 * Release consumes the token even if restoration returns an error. PnP
 * resource withdrawal can revoke it first without touching hardware.
 */
typedef struct {
    INTERFACE Header;
    NTSTATUS (NTAPI *Acquire)(PVOID Context, PULONGLONG Token);
    NTSTATUS (NTAPI *Access)(PVOID Context, ULONGLONG Token, MTK_CONN_BTIF_ACCESS *Operation,
                             PVOID OperationContext);
    NTSTATUS (NTAPI *Release)(PVOID Context, ULONGLONG Token, BOOLEAN Quiesced);
    /* Fresh is true only for the first claim since the last MCU boot. A later
     * client must know the returned session and retain the full link state. */
    NTSTATUS (NTAPI *ClaimSession)(PVOID Context, ULONGLONG Token, PULONGLONG Session,
                                   BOOLEAN *Fresh);
} MTK_CONN_BTIF_INTERFACE;

typedef NTSTATUS (NTAPI MTK_CONN_BTIF_ADIE)(PVOID Context, ULONGLONG Token, PULONG Adie);
typedef struct {
    MTK_CONN_BTIF_INTERFACE V2;
    MTK_CONN_BTIF_ADIE *GetAdie;
} MTK_CONN_BTIF_INTERFACE_V3;

typedef struct {
    MTK_CONN_RADIO_CHANNELS *Context;
    bool (*Next)(MTK_CONN_RADIO_CHANNELS *, MTK_RADIO_TX_VIEW *);
    bool (*Posted)(MTK_CONN_RADIO_CHANNELS *, uint64_t);
    bool (*Reply)(MTK_CONN_RADIO_CHANNELS *, uint64_t, bool);
    void (*Receive)(MTK_CONN_RADIO_CHANNELS *, unsigned, const uint8_t *, size_t);
    void (*Stop)(MTK_CONN_RADIO_CHANNELS *);
} MTK_CONN_BTIF_RADIO;

/*
 * Bind once per BTIF lease after full STP mode is running. Drop it with a
 * null output before leaving D0. The supplier revokes it on Release as well.
 * Call the returned operations only inside Access for the same token,
 * while holding the supplier lock; they perform no waits or request completion.
 * Wake can schedule work on BTIF but cannot take its lock.
 */
typedef VOID (NTAPI MTK_CONN_BTIF_RADIO_WAKE)(PVOID Context);
typedef NTSTATUS (NTAPI MTK_CONN_BTIF_RADIO_BIND)(PVOID Context, ULONGLONG Token,
    MTK_CONN_BTIF_RADIO_WAKE *Wake, PVOID WakeContext, MTK_CONN_BTIF_RADIO *Radio);

typedef struct {
    MTK_CONN_BTIF_INTERFACE_V3 V3;
    MTK_CONN_BTIF_RADIO_BIND *BindRadio;
} MTK_CONN_BTIF_INTERFACE_V4;

#endif
