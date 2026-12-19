// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_CONN_BOOTSTRAP_H
#define MTK_CONN_BOOTSTRAP_H

#include <ntddk.h>
#include <Library/MtkConnBoot.h>
#include <Library/MtkConnEmiHandoff.h>
#include <Library/MtkVcn28Core.h>
#include "../MtkGpio/GpsLnaInterface.h"
#include "../MtkSpm/PmicLease.h"
#include "../MtkGpio/ConnPinsInterface.h"
#include "../MtkSpm/ConnPowerInterface.h"

/* Stock mtk-btcvsd-snd: mediatek,infracfg = INFRACFG_AO (0x10001000) and
 * mediatek,offset[0..1] = <0xf00 0x800>. Setting the bit disables the BTCVSD
 * interrupt (mtk_btcvsd_snd_irq_disable); clearing it enables it. */
#define MTK_CONN_INFRACFG_AO_BASE 0x10001000ULL
#define MTK_CONN_SCO_IRQ_MASK_OFFSET 0x0f00U
#define MTK_CONN_SCO_IRQ_MASK 0x00000800U

/*
 * WCN0 start stages, in order. The driver keeps 0x100 | stage in its start
 * attempt marker while a stage runs (Driver.c). Started and Interrupted are
 * record values only. Stop is a marker value only: while the stop that
 * unwinds a failed stage runs, the marker is 0x100 | Stop | failed << 16, and
 * the record keeps the failed stage.
 */
typedef enum {
    MtkConnStageStarted,        // record: start completed, detail = A-die
    MtkConnStageInterrupted,    // record: refused, a marker survived a reset
    /* PrepareHardware */
    MtkConnStageResources,      // validate/map CONN window, RGU reset, EMI record
    MtkConnStageInterrupts,     // INFRACFG SCO mask map, interrupts 439/441
    MtkConnStageProviders,      // open the SoC power and GPIO pin providers
    MtkConnStageFirmware,       // read the six ROM images
    /* D0 entry */
    MtkConnStageEntry,          // stop a journal left by an earlier teardown
    MtkConnStageConnect,        // KMDF connects 439 (441 stays held disconnected)
    MtkConnStageInterfaces,     // query the provider interfaces
    /* MtkConnStart (Bootstrap.c progress) */
    MtkConnStageEmi,            // map the LK consys EMI
    MtkConnStageSocLease,       // SoC power lease, SCO IRQ mask capture
    MtkConnStagePinLease,       // GPIO pin lease, PMIC (PRM) lease
    MtkConnStageAdieProbe,      // probe rails, island on/off per A-die candidate
    MtkConnStagePowerOn,        // runtime rails, island on, ROM/IP/version checks
    MtkConnStageRomBluetooth,   // copy and verify the BT ROM patch
    MtkConnStageRomWifi,        // copy and verify the WIFI ROM patch
    MtkConnStageRomMcu,         // copy and verify the MCU RAM, configure the MCU
    MtkConnStageMcuBoot,        // release the MCU reset, wait for its idle state
    MtkConnStageCheck,          // post-start island and MCU check
    MtkConnStageStop,           // marker: stop unwinding a failed stage
    // Preserve existing journal values. These follow a copy and its barrier.
    MtkConnStageReadbackBluetooth,
    MtkConnStageReadbackWifi,
    MtkConnStageReadbackMcu,
    MtkConnStagePrmWait,        // no hardware touched, waiting for Windows PRM
    MtkConnStagePmicAdmission,  // PRM admission before SoC and pin ownership
    MtkConnStageHiveWait,       // no CONN register touched, SYSTEM hive not yet on disk
    MtkConnStageCount
} MTK_CONN_STAGE;

/* Called at PASSIVE_LEVEL from MtkConnStart before each of its stages. */
typedef VOID MTK_CONN_PROGRESS(PVOID Context, ULONG Stage);

typedef struct {
    PUCHAR Window;
    PULONG Reset;
    PUCHAR Emi;
    ULONGLONG EmiBase;
    MTK_CONN_POWER_INTERFACE Power;
    MTK_CONN_PINS_INTERFACE Pins;
    MTK_PMIC_LEASE Pmic;
    MTK_GPS_LNA_INTERFACE GpsLna;
    ULONGLONG GpsLnaTokens[2];
    MTK_VCN28 Vcn28;
    ULONG RadioAvailable, RadioUsers, RadioSuspended;
    BOOLEAN GpsEmiProtected;
    ULONGLONG PowerToken;
    ULONGLONG PinsToken;
    MTK_CONN_BOOT Boot;
    MTK_CONN_RAILS Rails;
    ULONG Adie;
    BOOLEAN BtifRestore;
    ULONG ScoIrqMaskBaseline;
    BOOLEAN ScoIrqMaskCaptured;
    /* Interrupt-time (100 ns) deadline for every WaitUs during A-die probing;
     * zero outside the probe. Each library poll keeps its own stock bound. */
    ULONGLONG WaitDeadline;
    /* LK-reserved consys EMI from the validated firmware handoff record. */
    ULONGLONG EmiHandoffBase;
    BOOLEAN EmiHandoffValid;
    /* Optional start progress report, set by the owner. MtkConnStart keeps
     * the rest: the last stage reported, the ROM set being loaded (to tell
     * its parts apart) and the probed A-die, kept after a failed start. */
    MTK_CONN_PROGRESS *Progress;
    PVOID ProgressContext;
    ULONG ProgressStage;
    const MTK_CONN_ROM_SET *ProgressSet;
    ULONG StartAdie;
    /* Saved before Stop clears the PMIC lease and its diagnostic state. */
    BOOLEAN StartPmicFailed, StartPmicUnwound, StartPmicBusyNotRun;
    MTK_PMIC_LEASE_STEP StartPmicStep;
    NTSTATUS StartPmicStatus, StartPmicUnlockStatus, StartPmicLockRawStatus;
} MTK_CONN_BOOTSTRAP;

/*
 * One WCN owner supplies zeroed storage and serializes all calls at PASSIVE_LEVEL.
 * Map the PnP-assigned CONN aperture and its dedicated RGU reset register.
 */
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS MtkConnPrepareHardware(MTK_CONN_BOOTSTRAP *Owner,
    const CM_PARTIAL_RESOURCE_DESCRIPTOR *RawWindow,
    const CM_PARTIAL_RESOURCE_DESCRIPTOR *TranslatedWindow,
    const CM_PARTIAL_RESOURCE_DESCRIPTOR *RawReset,
    const CM_PARTIAL_RESOURCE_DESCRIPTOR *TranslatedReset);

/*
 * Read the firmware CONN EMI handoff record (WCN0's read-only 0x40-byte
 * resource at MTK_CONN_EMI_HANDOFF_ADDRESS) and keep its LK-reserved region.
 * An absent or invalid record fails with STATUS_DEVICE_NOT_READY: CONN must
 * never substitute an OS allocation, because stock connsys DMA is confined to
 * the LK region.
 */
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS MtkConnReadEmiHandoff(MTK_CONN_BOOTSTRAP *Owner,
    const CM_PARTIAL_RESOURCE_DESCRIPTOR *RawRecord,
    const CM_PARTIAL_RESOURCE_DESCRIPTOR *TranslatedRecord);

/*
 * Supply referenced provider interfaces and stable stock ROM image sets for
 * MT6631 and MT6635 in that order. The owner takes its own provider references.
 * Success reports the MCU idle handshake in Adie's variant. Radio transports
 * may start only after their own firmware and transport handshakes.
 * Progress, if set, is called before each stage from MtkConnStageEmi through
 * MtkConnStageCheck; a ROM stage begins when that part's copy begins. A failed
 * start reports MtkConnStageStop before the stop that unwinds it.
 */
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS MtkConnStart(MTK_CONN_BOOTSTRAP *Owner, const MTK_CONN_POWER_INTERFACE *Power,
    const MTK_CONN_PINS_INTERFACE *Pins, const MTK_CONN_ROM_SET Images[2]);

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS MtkConnCheck(const MTK_CONN_BOOTSTRAP *Owner);

/* Radio calls run under the bootstrap owner's PASSIVE_LEVEL lock.
 * A prepared function keeps its resources through an uncertain WMT reply.
 * Complete release only after confirmed function-off or CONN shutdown. */
VOID MtkConnInitRadioHardware(MTK_CONN_BOOTSTRAP *Owner, const MTK_GPS_LNA_INTERFACE *Lna);
/* Attach a GPIO GPS-LNA interface that appeared after radio hardware init. */
VOID MtkConnAttachGpsLna(MTK_CONN_BOOTSTRAP *Owner, const MTK_GPS_LNA_INTERFACE *Lna);
NTSTATUS MtkConnPrepareRadioFunction(MTK_CONN_BOOTSTRAP *Owner, ULONG Function);
NTSTATUS MtkConnReleaseRadioFunction(MTK_CONN_BOOTSTRAP *Owner, ULONG Function);
NTSTATUS MtkConnSetGpsLna(MTK_CONN_BOOTSTRAP *Owner, ULONG Function, BOOLEAN On);
NTSTATUS MtkConnSuspendRadioFunction(MTK_CONN_BOOTSTRAP *Owner, ULONG Function, BOOLEAN Suspend);

/* Clock operations are serialized with the sole client's access and Stop. */
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS MtkConnEnableBtifClock(MTK_CONN_BOOTSTRAP *Owner);

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS MtkConnRestoreBtifClock(MTK_CONN_BOOTSTRAP *Owner);

/*
 * Drain all CONN clients before stopping. On failure, retain the owner, its
 * mappings and remaining leases for retry while the device and providers
 * remain accessible.
 */
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS MtkConnStop(MTK_CONN_BOOTSTRAP *Owner);

/*
 * Unmap PnP resources without touching their registers. Stop while the device
 * is still in D0 if possible. An unresolved lease returns STATUS_DEVICE_BUSY
 * and keeps the DMA backing pinned. Retain Owner and retry Stop only after
 * PrepareHardware validates and maps the reassigned resources.
 */
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS MtkConnReleaseHardware(MTK_CONN_BOOTSTRAP *Owner);

#endif
