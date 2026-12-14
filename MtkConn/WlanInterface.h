// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_CONN_WLAN_INTERFACE_H
#define MTK_CONN_WLAN_INTERFACE_H

#include <ntddk.h>

/* Open WCN0 via GUID_DEVINTERFACE_MTK_CONN_BTIF, then query this interface.
 * BTIF and WLAN own separate leases on the common CONN island. */
static const GUID GUID_MTK_CONN_WLAN_INTERFACE_V2 =
    {0x105d3ded,0x17fa,0x40fa,{0x8a,0xc3,0x71,0x1f,0x72,0x58,0x05,0x57}};
#define MTK_CONN_WLAN_INTERFACE_VERSION 2U

/* Runtime firmware gets the stock Wi-Fi share, above CONN ROM staging. */
#define MTK_CONN_WLAN_EMI_FIRST 0x2f0000U
#define MTK_CONN_WLAN_EMI_END   0x400000U

typedef NTSTATUS (NTAPI MTK_CONN_WLAN_REVOKE)(PVOID Context, BOOLEAN RegistersAccessible);
typedef VOID (NTAPI MTK_CONN_WLAN_INTERRUPT)(PVOID Context, ULONG Status);

typedef struct {
    PVOID Context;
    PINTERFACE_REFERENCE Reference;
    PINTERFACE_DEREFERENCE Dereference;
    MTK_CONN_WLAN_REVOKE *Revoke;
    MTK_CONN_WLAN_INTERRUPT *Interrupt;
} MTK_CONN_WLAN_CLIENT;

typedef struct {
    ULONG Size;
    ULONG Adie;
    volatile UCHAR *Window;
    ULONG WindowBytes;
    ULONG EmiOffset;
    ULONG EmiBytes;
} MTK_CONN_WLAN_LEASE;

/*
 * Calls into this interface run at PASSIVE_LEVEL. The supplier holds a client
 * reference until any interrupt and revoke callbacks have returned.
 *
 * Connect GSIV 441 after the client owns WFDMA and has initialized the rings.
 * Interrupt runs at DISPATCH_LEVEL with the accumulated WPDMA status already
 * acknowledged. It may queue local work and must not call into this interface.
 *
 * Before revoking the window, the supplier disconnects the interrupt, drains
 * its callback, and calls Revoke at PASSIVE_LEVEL with no supplier lock held.
 * Revoke gates new WLAN work and stops DMA before returning. Release exchanges
 * the same guarantee on an orderly stop. Report failure if DMA could still
 * be live and keep the client buffers pinned in that case.
 */
typedef struct {
    INTERFACE Header;
    NTSTATUS (NTAPI *Acquire)(PVOID Context, const MTK_CONN_WLAN_CLIENT *Client,
                               PULONGLONG Token, MTK_CONN_WLAN_LEASE *Lease);
    NTSTATUS (NTAPI *EmiWrite)(PVOID Context, ULONGLONG Token, ULONG Offset,
                                const VOID *Data, ULONG Bytes);
    NTSTATUS (NTAPI *SetInterrupt)(PVOID Context, ULONGLONG Token, BOOLEAN Enable);
    NTSTATUS (NTAPI *Release)(PVOID Context, ULONGLONG Token, BOOLEAN Quiesced);
} MTK_CONN_WLAN_INTERFACE;

#endif
