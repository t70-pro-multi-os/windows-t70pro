// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_WLAN_DEVICE_H
#define MTK_WLAN_DEVICE_H

/* KMDF glue shared by Driver.c (PnP, power, WiFiCx control) and Datapath.c
 * (NetAdapter TX/RX queues). */
#include <ntddk.h>
#include <wdf.h>
#include <netadaptercx.h>
#include <wificx.h>
#include <net/virtualaddress.h>
#include <net/wifi/exemptionaction.h>

#include "../MtkConn/BtifInterface.h"
#include "ConnWlanInterface.h"
#include "DataFrame.h"
#include "Front.h"

#define WLAN_POOL_TAG 'nlWM'
#define WLAN_RX_SLOTS 32U
#define WLAN_WMM_TX_QUEUES 8U
#define WLAN_TX_DEMUX_QUEUES (WLAN_WMM_TX_QUEUES + 1U) /* WMM TIDs plus B/M */
#define WLAN_OUTBOX_BYTES 0x10000U
/* Room kept for M3 completions so a full ring never loses one. */
#define WLAN_OUTBOX_RESERVE 0x800U
/* Deferred passive work. */
#define WLAN_WORK_RECORD 0x1L
#define WLAN_WORK_FAILED 0x2L       /* independent fault or unsafe revoke */
#define WLAN_WORK_RECOVER 0x4L      /* verified stop for a CONN reset */
#define WLAN_WORK_RUNNING 0x8L      /* EvtWorkItem is consuming a batch */

typedef struct {
    USHORT Bytes;
    UCHAR Data[DATA_FRAME_MAX_RX_80211];
} WLAN_RX_SLOT;

typedef struct {
    WDFDEVICE Device;
    KMUTEX LifeLock;               // Revocation can outlive ReleaseHardware.
    WDFSPINLOCK CoreLock;           // every core and station call (FRONT_OS.LockCore)
    FRONT Front;
    MTK_WLAN_FWDL_DIAG FwdlDiag;    // protected by CoreLock; last failed FWDL snapshot
    FRONT_OS FrontOs;
    STATION_OS StationOs;
    MTK_WLAN_PLATFORM Platform;
    MTK_WLAN_CORE *Core;

    // WCN0 and its lease.
    WDFIOTARGET Target;
    KSPIN_LOCK ProviderLock;
    PDEVICE_OBJECT Provider;
    MTK_CONN_WLAN_INTERFACE Conn;
    MTK_CONN_WLAN_FIRMWARE_INTERFACE FirmwareProvider;
    MTK_CONN_WLAN_RECOVERY_INTERFACE Recovery; /* optional on earlier WCN0 builds */
    BOOLEAN ConnHeld;
    ULONGLONG Token;
    NTSTATUS LeaseReleaseStatus;
    MTK_CONN_WLAN_LEASE Lease;
    volatile UCHAR *Window;         // lease aperture while the core may use it
    BOOLEAN Removed;                // surprise removal or provider loss

    PUCHAR Firmware;
    SIZE_T FirmwareBytes;
    ULONG FirmwareAdie;
    UCHAR Nvram[MTK_WLAN_NVRAM_BYTES];

    // WCN0 interrupt callback -> service DPC.
    volatile LONG PendingStatus;
    volatile LONG Interrupts;
    KDPC ServiceDpc;
    WDFTIMER Tick;
    WDFTIMER LifecycleTimer;
    KEVENT LifecycleDelayDone;
    BOOLEAN TickArmed, TickStopping;
    ULONGLONG TickDueUs;
    WDFWORKITEM Worker;
    volatile LONG Work;
    volatile LONG D0Active;       // set after start, cleared before entering a power transition

    // Completions and indications queued under CoreLock, delivered after it.
    KSPIN_LOCK OutboxLock;
    ULONG OutHead, OutTail, OutUsed;
    BOOLEAN Draining;
    DECLSPEC_ALIGN(8) UCHAR Outbox[WLAN_OUTBOX_BYTES];

    // Station adapter and queues.
    NETADAPTER Adapter;             // under OutboxLock
    ULONG PortId;
    BOOLEAN CapabilitiesSet;
    NETPACKETQUEUE TxQueues[WLAN_TX_DEMUX_QUEUES], RxQueue;
    BOOLEAN TxQueueNotify[WLAN_TX_DEMUX_QUEUES];
    volatile LONG RxNotify;
    BOOLEAN TxKick, RxKick;         // under CoreLock
    ULONG RxHead, RxCount;          // under CoreLock
    BOOLEAN RxHeld;                 // the core waits for a free slot; under CoreLock
    WLAN_RX_SLOT Rx[WLAN_RX_SLOTS];
} WLAN_DEVICE;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(WLAN_DEVICE, WlanContext)

typedef struct {
    WLAN_DEVICE *Wlan;
} WLAN_ADAPTER;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(WLAN_ADAPTER, WlanAdapterContext)

/* Driver.c */
VOID WlanLockCore(WLAN_DEVICE *Wlan);
VOID WlanUnlockCore(WLAN_DEVICE *Wlan);
/* Drops CoreLock, then delivers queued completions/indications and wakes
 * queues that have work. */
VOID WlanUnlockCoreAndFlush(WLAN_DEVICE *Wlan);

/* Datapath.c */
EVT_NET_ADAPTER_CREATE_TXQUEUE WlanCreateTxQueue;
EVT_NET_ADAPTER_CREATE_RXQUEUE WlanCreateRxQueue;
/* STATION_OS.Receive and ReceiveFull, under CoreLock. */
uint8_t *WlanReserveReceive(void *Context, uint32_t *Capacity);
void WlanCommitReceive(void *Context, uint32_t Bytes);
BOOLEAN WlanReceiveFull(WLAN_DEVICE *Wlan);

#endif
