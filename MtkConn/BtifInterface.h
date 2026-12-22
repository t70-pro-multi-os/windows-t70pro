// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_CONN_BTIF_INTERFACE_H
#define MTK_CONN_BTIF_INTERFACE_H

#include <ntddk.h>
#include "RadioChannels.h"
#include "BtifDeviceInterface.h"

/* MtkConn and MtkBtif only; both packages ship together. */
static const GUID GUID_MTK_CONN_BTIF_INTERFACE =
    {0x774dc4b2,0xe0a5,0x4683,{0xae,0x7f,0x4f,0xbf,0xc2,0xbe,0xee,0xb3}};
#define MTK_CONN_BTIF_INTERFACE_VERSION 5U

typedef NTSTATUS (NTAPI MTK_CONN_BTIF_ACCESS)(PVOID Context);
/* Wake can schedule work on BTIF but cannot take its lock. */
typedef VOID (NTAPI MTK_CONN_BTIF_RADIO_WAKE)(PVOID Context);
/* CONN needs a whole-chip reset: release with Quiesced FALSE and start over.
 * Called with the supplier lock held; schedule work, take no lock. */
typedef VOID (NTAPI MTK_CONN_BTIF_RESET)(PVOID Context);

typedef struct {
    MTK_CONN_RADIO_CHANNELS *Context;
    bool (*Next)(MTK_CONN_RADIO_CHANNELS *, MTK_RADIO_TX_VIEW *);
    bool (*Posted)(MTK_CONN_RADIO_CHANNELS *, uint64_t);
    bool (*Reply)(MTK_CONN_RADIO_CHANNELS *, uint64_t, bool);
    void (*Receive)(MTK_CONN_RADIO_CHANNELS *, unsigned, const uint8_t *, size_t);
    void (*Stop)(MTK_CONN_RADIO_CHANNELS *);
} MTK_CONN_BTIF_RADIO;

/*
 * Hold an interface reference from Acquire until Release. All operations run
 * at PASSIVE_LEVEL. Access holds the supplier's hardware lock while it calls
 * the client. Use a bounded callback for register I/O, with no WDF lifecycle
 * calls, waits on other workers or calls back into this interface.
 * Acquire waits for a deferred CONN start and carries out a pending chip
 * reset, which first revokes the WLAN lease: call it without locks.
 * Drain client work before Release. Quiesced means the peer and host FIFO can
 * stop. Otherwise CONN is reset at the next Acquire, or by its own stop.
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
    NTSTATUS (NTAPI *GetAdie)(PVOID Context, ULONGLONG Token, PULONG Adie);
    /* The WMT software init of the claimed session is complete: WLAN may
     * start. Call once per lease; Release withdraws Reset. */
    NTSTATUS (NTAPI *WmtReady)(PVOID Context, ULONGLONG Token, MTK_CONN_BTIF_RESET *Reset,
                               PVOID ResetContext);
    /* Bind once per BTIF lease after full STP mode is running. Drop it with a
     * null output before leaving D0. The supplier revokes it on Release as
     * well. Call the returned operations only inside Access for the same
     * token, while holding the supplier lock; they perform no waits or
     * request completion. */
    NTSTATUS (NTAPI *BindRadio)(PVOID Context, ULONGLONG Token, MTK_CONN_BTIF_RADIO_WAKE *Wake,
                                PVOID WakeContext, MTK_CONN_BTIF_RADIO *Radio);
} MTK_CONN_BTIF_INTERFACE;

#endif
