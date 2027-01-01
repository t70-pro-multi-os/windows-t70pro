// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_CONN_WLAN_INTERFACE_H
#define MTK_CONN_WLAN_INTERFACE_H

#include <ntddk.h>

/* Open WCN0 via GUID_DEVINTERFACE_MTK_CONN_BTIF, then query this interface.
 * BTIF and WLAN own separate leases on the common CONN island. */
static const GUID GUID_MTK_CONN_WLAN_INTERFACE_V2 =
    {0x105d3ded,0x17fa,0x40fa,{0x8a,0xc3,0x71,0x1f,0x72,0x58,0x05,0x57}};
/* 3: the supplier's ISR masks WPDMA_INT_MSK and the client re-arms it. A
 * version 2 client never re-arms, so both sides refuse a mismatch. */
#define MTK_CONN_WLAN_INTERFACE_VERSION 3U

/* Optional recovery notification for clients of the v3 WLAN interface.
 * AcquireWhenReady never waits: STATUS_PENDING means the provider owns one
 * client reference and will call Ready once WMT and reset state allow retry.
 * Ready only queues client work and must not call back into this interface.
 * CancelReady waits for an in-flight notification, then guarantees no later
 * notification for this client context. */
static const GUID GUID_MTK_CONN_WLAN_RECOVERY_INTERFACE =
    {0x5e8f142d,0x2a71,0x4b91,{0xa4,0x66,0x54,0x37,0x0f,0x28,0x6c,0x19}};
#define MTK_CONN_WLAN_RECOVERY_VERSION 1U

typedef VOID (NTAPI MTK_CONN_WLAN_READY)(PVOID ClientContext);

/* Runtime firmware gets the stock Wi-Fi share, above CONN ROM staging. */
#define MTK_CONN_WLAN_EMI_FIRST 0x2f0000U
#define MTK_CONN_WLAN_EMI_END   0x400000U

/* The original FALSE/TRUE release argument occupies the low bit. A
 * firmware reset request is sent only with DMA_STOPPED, so an older
 * provider still receives a true quiesce result. */
#define MTK_CONN_WLAN_RELEASE_DMA_STOPPED 0x01U
#define MTK_CONN_WLAN_RELEASE_FW_RESET    0x02U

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
 * GSIV 441 is an exclusive level line driven by WPDMA_INT_STA & WPDMA_INT_MSK.
 * The supplier's ISR clears WPDMA_INT_MSK, acknowledges WPDMA_INT_STA and
 * claims the line, so the line stays low until the client sets WPDMA_INT_MSK
 * again. Interrupt runs at DISPATCH_LEVEL after every claimed interrupt, with
 * the accumulated WPDMA status (possibly 0). It may queue local work and must
 * not call into this interface. The client then clears MCU2HOST_SW_INT_STA,
 * services the rings and re-arms WPDMA_INT_MSK, the order of stock
 * nicProcessIST and halEnableInterrupt. It leaves the mask clear while it is
 * not running or faulted, and clears it before SetInterrupt(FALSE).
 *
 * Before revoking the window, the supplier disconnects the interrupt, drains
 * its callback, and calls Revoke at PASSIVE_LEVEL with no supplier lock held.
 * Revoke gates new WLAN work and stops DMA before returning. Release exchanges
 * the same guarantee on an orderly stop. Report failure if DMA could still
 * be live and keep the client buffers pinned in that case. A failed
 * firmware start or an unquiesced release resets CONN and revokes the lease.
 *
 * Every radio needs the WMT software init that the BTIF client runs. Acquire
 * waits for it, at most the stock MAX_FUNC_ON_TIME of 18.5 s, then returns
 * STATUS_DEVICE_NOT_READY.
 */
typedef struct {
    INTERFACE Header;
    NTSTATUS (NTAPI *Acquire)(PVOID Context, const MTK_CONN_WLAN_CLIENT *Client,
                               PULONGLONG Token, MTK_CONN_WLAN_LEASE *Lease);
    NTSTATUS (NTAPI *EmiWrite)(PVOID Context, ULONGLONG Token, ULONG Offset,
                                const VOID *Data, ULONG Bytes);
    NTSTATUS (NTAPI *SetInterrupt)(PVOID Context, ULONGLONG Token, BOOLEAN Enable);
    NTSTATUS (NTAPI *Release)(PVOID Context, ULONGLONG Token, UCHAR Flags);
} MTK_CONN_WLAN_INTERFACE;

typedef struct {
    INTERFACE Header;
    NTSTATUS (NTAPI *AcquireWhenReady)(PVOID Context, const MTK_CONN_WLAN_CLIENT *Client,
                                        MTK_CONN_WLAN_READY *Ready,
                                        PULONGLONG Token, MTK_CONN_WLAN_LEASE *Lease);
    VOID (NTAPI *CancelReady)(PVOID Context, PVOID ClientContext);
} MTK_CONN_WLAN_RECOVERY_INTERFACE;

/* Optional view of CONN's validated image. It is immutable while the lease is
 * owned. After revoke returns or Release is called the view cannot be used. */
static const GUID GUID_MTK_CONN_WLAN_FIRMWARE_INTERFACE =
    {0xf58b52a6,0x9594,0x4ed2,{0x89,0x78,0x03,0x21,0x66,0x85,0x99,0xe4}};
#define MTK_CONN_WLAN_FIRMWARE_VERSION 1U
typedef struct {
    INTERFACE Header;
    NTSTATUS (NTAPI *GetImage)(PVOID Context, ULONGLONG Token, ULONG Adie, const UCHAR **Image, SIZE_T *Bytes);
} MTK_CONN_WLAN_FIRMWARE_INTERFACE;

#endif
