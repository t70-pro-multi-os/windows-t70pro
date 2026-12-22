// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_SD_POWER_H
#define MTK_SD_POWER_H

#include <ntddk.h>
#include <prminterface.h>

/* Card rails the firmware left on (UEFI MsdcDxe powers the card and keeps
 * the rails at ExitBootServices), used while PRM is not open. */
typedef enum {
    MtkSdFirmwareNone = 0,         /* no firmware rails in use */
    MtkSdFirmwareOn = 1,           /* adopted: reported on, no lease */
    MtkSdFirmwareOffDeferred = 2   /* reported off, rails still as the firmware set them */
} MTK_SD_FIRMWARE_POWER;

/* What the last MtkSdPowerSet did to the card rails, for the slot record. */
typedef enum {
    MtkSdPowerNoChange = 0,
    MtkSdPowerLeased = 1,           /* broker lease taken, rails on */
    MtkSdPowerReleased = 2,         /* lease given back, rails as found at the acquire */
    MtkSdPowerAdopted = 3,          /* PRM not open: firmware rails reported on, no lease */
    MtkSdPowerOffDeferred = 4,      /* PRM not open: off reported, rails left as they were */
    MtkSdPowerAdoptionLeased = 5,   /* PRM open: the adopted rails taken under a lease */
    MtkSdPowerAdoptionReleased = 6, /* PRM open, off after adoption: lease taken and given back */
    MtkSdPowerCut = 7               /* the rails taken down (Cut) */
} MTK_SD_POWER_EVENT;

/* What is known of an accepted job not yet acknowledged. */
typedef enum {
    MtkSdOutcomeUnknown = 0,
    MtkSdOutcomeCompleted = 1,
    MtkSdOutcomeFailed = 2
} MTK_SD_OUTCOME;

typedef struct {
    PRM_INTERFACE Interface;
    ULONGLONG Lease;
    volatile LONG Busy;
    BOOLEAN ModuleLocked;
    BOOLEAN UnlockUncertain;   /* the last unlock failed; the next call unlocks again */
    BOOLEAN Settled;
    BOOLEAN Faulted;           /* the broker refused or could not set the card rails */
    BOOLEAN Cut;               /* the caller wants the next off to take the rails down;
                                * STATUS_NOT_SUPPORTED: the broker cannot, nothing changed */
    MTK_SD_FIRMWARE_POWER Firmware;
    MTK_SD_POWER_EVENT Event;
    NTSTATUS UnlockRawStatus;
    NTSTATUS Cause;                 /* the PRM status behind an Adopted or OffDeferred event */
    /* An accepted job not yet acknowledged, 0 if none; the next call settles
     * it through the broker's record of it before any new job. */
    ULONGLONG Outstanding;
    BOOLEAN OutstandingEnable;
    MTK_SD_OUTCOME OutstandingOutcome;
} MTK_SD_POWER;

/* The slot supplies a zeroed, nonpaged context at initialization. */
_IRQL_requires_max_(PASSIVE_LEVEL)
NTSTATUS MtkSdPowerInitialize(MTK_SD_POWER *Power);

/*
 * Call from a slot bus operation. Before power-off the host must retire all
 * commands, stop DMA and gate the card clock. Start the card clock only after
 * power-on returns success. Keep the context through orderly slot teardown.
 */
_IRQL_requires_max_(APC_LEVEL)
NTSTATUS MtkSdPowerSet(MTK_SD_POWER *Power, BOOLEAN Enable);

/* Teardown only releases the OS module pin; it never replays PRM work or
 * changes rails. */
_IRQL_requires_max_(APC_LEVEL)
NTSTATUS MtkSdPowerDrain(MTK_SD_POWER *Power);

#endif
