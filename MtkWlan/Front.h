/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_WLAN_FRONT_H
#define MTK_WLAN_FRONT_H

/*
 * OS-independent half of the WiFiCx front end: start sequencing, the CONN
 * WLAN lease life cycle around the station core, and the diagnostic counters.
 * The KMDF glue (Driver.c) supplies the FRONT_OS operations and calls these
 * entry points; host tests supply fakes.
 *
 * Locking: the glue holds a passive "life cycle" lock around FrontPrepare,
 * FrontD0Entry, FrontD0Exit, FrontRevoke, FrontRecoverRevoked, FrontFailed
 * and FrontRelease. Every
 * call into the core outside MtkWlanCoreStart/Stop is made with
 * FRONT_OS.LockCore held (a spin lock, possibly at DISPATCH); Running, read
 * and written only under that lock, gates them, so Start and Stop run with no
 * other core call in progress.
 */
#include "WlanCore.h"
#include "Diag.h"
#include "Station.h"

/* NTSTATUS values the front end returns (ntstatus.h). */
#define FRONT_STATUS_SUCCESS                0x00000000L
#define FRONT_STATUS_PENDING                0x00000103L
#define FRONT_STATUS_INVALID_PARAMETER      ((int32_t)0xC000000DL)
#define FRONT_STATUS_INSUFFICIENT_RESOURCES ((int32_t)0xC000009AL)
#define FRONT_STATUS_DEVICE_NOT_READY       ((int32_t)0xC00000A3L)
#define FRONT_STATUS_IO_TIMEOUT             ((int32_t)0xC00000B5L)
#define FRONT_STATUS_NOT_SUPPORTED          ((int32_t)0xC00000BBL)
#define FRONT_STATUS_INVALID_DEVICE_STATE   ((int32_t)0xC0000184L)
#define FRONT_STATUS_IO_DEVICE_ERROR        ((int32_t)0xC0000185L)
#define FRONT_STATUS_DEVICE_REMOVED         ((int32_t)0xC00002B6L)
#define FRONT_STATUS_DEVICE_BUSY            ((int32_t)0x80000011L)
#define FRONT_STATUS_INVALID_IMAGE_FORMAT   ((int32_t)0xC000007BL)

/* Where a start ended. */
typedef enum {
    MtkWlanFrontStarted = 0,        /* completed, detail = A-die */
    /* PrepareHardware */
    MtkWlanFrontProvider = 2,       /* open WCN0 through its BTIF device interface */
    MtkWlanFrontInterface,          /* query the WLAN lease interface */
    MtkWlanFrontDma,                /* map LK's Wi-Fi reservation, detail = WLAN_RESERVED_RESULT */
    /* D0 entry */
    MtkWlanFrontLease,              /* WCN0 lease: CONN running, aperture and A-die */
    MtkWlanFrontFirmware,           /* read WIFI_RAM_CODE for the A-die, detail = A-die */
    MtkWlanFrontCoreInit,           /* MtkWlanCoreInit */
    MtkWlanFrontCoreStart,          /* MtkWlanCoreStart; detail = core-provided detail */
    MtkWlanFrontAddress,            /* MAC address choice and MtkWlanSetAddress */
    MtkWlanFrontStageCount
} MTK_WLAN_FRONT_STAGE;

typedef struct {
    void *Context;
    /* PASSIVE. */
    void (*RecordStart)(void *Context, uint32_t Stage, int32_t Status, uint32_t Detail);
    /* WCN0, PASSIVE. */
    int32_t (*OpenProvider)(void *Context);
    int32_t (*QueryInterface)(void *Context);
    int32_t (*CreateDma)(void *Context, uint32_t Bytes, MTK_WLAN_DMA_REGION *Region, uint32_t *Detail);
    /* Recovery may arm a one-shot callback and return PENDING without a lease. */
    int32_t (*Acquire)(void *Context, uint32_t *Adie, bool Recovery);
    void (*CancelReady)(void *Context);
    void (*ReleaseLease)(void *Context, bool Quiesced, bool FirmwareReset);
    /* Image stays valid until FrontRelease. */
    int32_t (*LoadFirmware)(void *Context, uint32_t Adie, const uint8_t **Image, size_t *Bytes);
    /* Persisted locally administered address. Load: false when absent. */
    bool (*AddressLoad)(void *Context, uint8_t Address[MTK_WLAN_ETH_ALEN]);
    void (*AddressStore)(void *Context, const uint8_t Address[MTK_WLAN_ETH_ALEN]);
    void (*Random)(void *Context, uint8_t *Bytes, uint32_t Count);
    /* Core lock (spin lock). */
    void (*LockCore)(void *Context);
    void (*UnlockCore)(void *Context);
} FRONT_OS;

typedef struct {
    const FRONT_OS *Os;
    MTK_WLAN_CORE *Core;            /* MtkWlanCoreBytes(), zeroed, owned by the glue */
    const MTK_WLAN_PLATFORM *Platform;
    MTK_WLAN_DMA_REGION Dma;
    STATION Station;
    MTK_WLAN_DIAG Diag;
    int32_t StartCleanupStatus;
    MTK_WLAN_CAPABILITIES Caps;
    uint8_t Address[MTK_WLAN_ETH_ALEN];
    bool CapsValid;                 /* a core start succeeded at least once */
    bool AddressValid;
    bool Prepared;
    bool Leased;
    bool Revoked;                   /* stopped by WCN0; without a lease, waiting for WMT */
    bool CoreInitialized;
    bool DmaQuiesced;
    bool ResetRequested;            /* stock would reset the chip (GL_DEFAULT_RESET_TRIGGER) */
    bool Running;                   /* under LockCore */
    uint32_t Stage;
    uint32_t CoreDetail;            /* source-defined detail from the last core start */
} FRONT;

void FrontInit(FRONT *Front, const FRONT_OS *Os, MTK_WLAN_CORE *Core,
               const MTK_WLAN_PLATFORM *Platform, const STATION_OS *StationOs);

/* PrepareHardware: open WCN0, query its WLAN interface (absent:
 * FRONT_STATUS_DEVICE_NOT_READY) and map the DMA region. */
int32_t FrontPrepare(FRONT *Front);
/* D0 entry: lease, firmware, core init/start, address. */
int32_t FrontD0Entry(FRONT *Front, bool WaitAsynchronously);
/* D0 exit (TargetState is the WDF_POWER_DEVICE_STATE for the record). */
int32_t FrontD0Exit(FRONT *Front, uint32_t TargetState);
/* WCN0 revoke callback, PASSIVE. When registers are inaccessible, gate
 * software and report any DMA whose stop could not be verified. */
int32_t FrontRevoke(FRONT *Front, bool RegistersAccessible);
/* Recover a verified revoke in D0. PENDING defers the new firmware start
 * until CONN signals WMT readiness. D0 exit cancels the outstanding callback. */
int32_t FrontRecoverRevoked(FRONT *Front);
/* Passive follow-up of a Fault event or a revoke: stops a faulted core and
 * keeps the lease. True when only a device restart brings a new one. */
bool FrontFailed(FRONT *Front);
/* ReleaseHardware or a failed PrepareHardware. */
int32_t FrontRelease(FRONT *Front);

/* Address for NetAdapter creation (PASSIVE): the firmware address once
 * known, else the persisted one, generated and stored on first use. Fixes
 * it for later starts. */
void FrontAdapterAddress(FRONT *Front, uint8_t Address[MTK_WLAN_ETH_ALEN]);

/* Under LockCore. */
void FrontService(FRONT *Front, uint32_t InterruptStatus);
void FrontTick(FRONT *Front);
/* Caller holds the core lock. Zero means only interrupts/OS requests can progress. */
uint64_t FrontNextTickDueUs(FRONT *Front);
bool FrontRunning(const FRONT *Front);

/* A locally administered, unicast address from Random bytes. */
void FrontMakeLocalAddress(uint8_t Address[MTK_WLAN_ETH_ALEN]);
bool FrontAddressUsable(const uint8_t Address[MTK_WLAN_ETH_ALEN]);

#endif
