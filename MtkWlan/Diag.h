/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_WLAN_DIAG_H
#define MTK_WLAN_DIAG_H

#include "WlanCore.h"

/*
 * REG_BINARY MtkWlanDiag under the device's "Device Parameters" key
 * (HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\HANA67B0\<instance>\Device Parameters).
 * Written after a start, on a core fault, on connect and disconnect, and
 * every 30 seconds while the device is started. Little-endian, no padding;
 * every field sits at its natural alignment:
 *
 *  off  size field
 *  0x00 4    Magic              'MWLD' (bytes 4d 57 4c 44)
 *  0x04 2    Version            1
 *  0x06 2    Bytes              size of this record (0xb0)
 *  0x08 4    Starts             core starts that reached Running
 *  0x0c 4    StartFailures      D0 starts that failed
 *  0x10 4    Faults             Fault events from the core
 *  0x14 4    FaultStage         MTK_WLAN_STAGE of the last fault
 *  0x18 4    FaultStatus        MTK_WLAN_STATUS of the last fault
 *  0x1c 4    FaultDetail        core detail of the last fault
 *  0x20 4    InterfaceStatus    NTSTATUS of the CONN WLAN interface query
 *  0x24 4    LeaseStatus        NTSTATUS of the last lease Acquire
 *  0x28 4    Revokes            lease revocations by WCN0
 *  0x2c 4    Adie               A-die ID from the lease (0x6631/0x6635)
 *  0x30 4    FirmwareVersion    MTK_WLAN_CAPABILITIES.FirmwareVersion
 *  0x34 16   FirmwareBuild      MTK_WLAN_CAPABILITIES.FirmwareBuild
 *  0x44 4    CoreStage          MTK_WLAN_STAGE reached by the last core start
 *  0x48 4    Scans              scan tasks started
 *  0x4c 4    ScanFailures       scans that completed with an error
 *  0x50 4    Connects           connect/roam attempts (one per BSS tried)
 *  0x54 4    ConnectFailures    attempts that did not associate
 *  0x58 4    Disconnects        disconnections (local or peer)
 *  0x5c 2    LastStatusCode     802.11 status of the last association attempt
 *  0x5e 2    LastReasonCode     802.11 reason of the last disconnection
 *  0x60 4    LastConnectStatus  MTK_WLAN_STATUS of the last association attempt
 *  0x64 4    LastFailedPhase    MTK_WLAN_PHASE of the last failed attempt
 *  0x68 4    SaeSent            SAE authentication frames sent
 *  0x6c 4    SaeReceived        SAE authentication frames received
 *  0x70 4    Interrupts         WCN0 interrupt callbacks
 *  0x74 4    Services           MtkWlanCoreService calls
 *  0x78 8    TxPackets          802.3 frames accepted by MtkWlanTransmit
 *  0x80 8    RxPackets          frames indicated to the OS
 *  0x88 4    TxDrops            frames dropped before the core
 *  0x8c 4    RxDrops            frames dropped before the OS
 *  0x90 4    TxErrors           TransmitComplete with an error status
 *  0x94 1    RadioOn            1 when the software radio is on
 *  0x95 1    PowerMode          MTK_WLAN_POWER_MODE in effect
 *  0x96 1    Connected          1 while associated
 *  0x97 1    DState             WDF_POWER_DEVICE_STATE of the last D-state change
 *                               (the target of a D0 exit, 1 for D0 entry)
 *  0x98 4    DStatus            NTSTATUS of that transition
 *  0x9c 4    KeysSet            cipher keys installed
 *  0xa0 4    KeyFailures        cipher key installs that failed
 *  0xa4 4    Commands           WiFiCx commands received
 *  0xa8 8    WrittenUs          interrupt time of this write, microseconds
 */
#include <stddef.h>
#include <stdint.h>

#define MTK_WLAN_DIAG_MAGIC 0x444c574dUL   /* "MWLD" */
#define MTK_WLAN_DIAG_VERSION 1U

typedef struct {
    uint32_t Magic;
    uint16_t Version;
    uint16_t Bytes;
    uint32_t Starts;
    uint32_t StartFailures;
    uint32_t Faults;
    uint32_t FaultStage;
    uint32_t FaultStatus;
    uint32_t FaultDetail;
    uint32_t InterfaceStatus;
    uint32_t LeaseStatus;
    uint32_t Revokes;
    uint32_t Adie;
    uint32_t FirmwareVersion;
    char FirmwareBuild[16];
    uint32_t CoreStage;
    uint32_t Scans;
    uint32_t ScanFailures;
    uint32_t Connects;
    uint32_t ConnectFailures;
    uint32_t Disconnects;
    uint16_t LastStatusCode;
    uint16_t LastReasonCode;
    uint32_t LastConnectStatus;
    uint32_t LastFailedPhase;
    uint32_t SaeSent;
    uint32_t SaeReceived;
    uint32_t Interrupts;
    uint32_t Services;
    uint64_t TxPackets;
    uint64_t RxPackets;
    uint32_t TxDrops;
    uint32_t RxDrops;
    uint32_t TxErrors;
    uint8_t RadioOn;
    uint8_t PowerMode;
    uint8_t Connected;
    uint8_t DState;
    uint32_t DStatus;
    uint32_t KeysSet;
    uint32_t KeyFailures;
    uint32_t Commands;
    uint64_t WrittenUs;
} MTK_WLAN_DIAG;

#if defined(__cplusplus)
#define MTK_WLAN_DIAG_ASSERT(e) static_assert(e, #e)
#else
#define MTK_WLAN_DIAG_ASSERT(e) _Static_assert(e, #e)
#endif
MTK_WLAN_DIAG_ASSERT(offsetof(MTK_WLAN_DIAG, Version) == 0x04);
MTK_WLAN_DIAG_ASSERT(offsetof(MTK_WLAN_DIAG, Starts) == 0x08);
MTK_WLAN_DIAG_ASSERT(offsetof(MTK_WLAN_DIAG, Faults) == 0x10);
MTK_WLAN_DIAG_ASSERT(offsetof(MTK_WLAN_DIAG, InterfaceStatus) == 0x20);
MTK_WLAN_DIAG_ASSERT(offsetof(MTK_WLAN_DIAG, Adie) == 0x2c);
MTK_WLAN_DIAG_ASSERT(offsetof(MTK_WLAN_DIAG, FirmwareBuild) == 0x34);
MTK_WLAN_DIAG_ASSERT(offsetof(MTK_WLAN_DIAG, CoreStage) == 0x44);
MTK_WLAN_DIAG_ASSERT(offsetof(MTK_WLAN_DIAG, Scans) == 0x48);
MTK_WLAN_DIAG_ASSERT(offsetof(MTK_WLAN_DIAG, LastStatusCode) == 0x5c);
MTK_WLAN_DIAG_ASSERT(offsetof(MTK_WLAN_DIAG, LastConnectStatus) == 0x60);
MTK_WLAN_DIAG_ASSERT(offsetof(MTK_WLAN_DIAG, SaeSent) == 0x68);
MTK_WLAN_DIAG_ASSERT(offsetof(MTK_WLAN_DIAG, Interrupts) == 0x70);
MTK_WLAN_DIAG_ASSERT(offsetof(MTK_WLAN_DIAG, TxPackets) == 0x78);
MTK_WLAN_DIAG_ASSERT(offsetof(MTK_WLAN_DIAG, TxDrops) == 0x88);
MTK_WLAN_DIAG_ASSERT(offsetof(MTK_WLAN_DIAG, TxErrors) == 0x90);
MTK_WLAN_DIAG_ASSERT(offsetof(MTK_WLAN_DIAG, RadioOn) == 0x94);
MTK_WLAN_DIAG_ASSERT(offsetof(MTK_WLAN_DIAG, DState) == 0x97);
MTK_WLAN_DIAG_ASSERT(offsetof(MTK_WLAN_DIAG, DStatus) == 0x98);
MTK_WLAN_DIAG_ASSERT(offsetof(MTK_WLAN_DIAG, KeysSet) == 0x9c);
MTK_WLAN_DIAG_ASSERT(offsetof(MTK_WLAN_DIAG, Commands) == 0xa4);
MTK_WLAN_DIAG_ASSERT(offsetof(MTK_WLAN_DIAG, WrittenUs) == 0xa8);
MTK_WLAN_DIAG_ASSERT(sizeof(MTK_WLAN_DIAG) == 0xb0);
MTK_WLAN_DIAG_ASSERT(offsetof(MTK_WLAN_FWDL_DIAG, CapturedUs) == 0x80);
MTK_WLAN_DIAG_ASSERT(sizeof(MTK_WLAN_FWDL_DIAG) == 0x88);

/*
 * REG_BINARY MtkWlanFwdlDiag is written only for a failed firmware download.
 * Version 1 is 0x88 bytes; CapturedUs is KeQueryInterruptTime in microseconds.
 * TxDescControl is the oldest outstanding FWDL TX descriptor's word 1. The
 * RX event descriptor's word 1 is sampled once while it remains DMA-owned.
 */

/* Serializes Diag little-endian into Out (sizeof(MTK_WLAN_DIAG) bytes),
 * stamping Magic, Version and Bytes. Returns the bytes written. */
uint32_t MtkWlanDiagSerialize(const MTK_WLAN_DIAG *Diag, uint64_t NowUs, uint8_t *Out, uint32_t Capacity);
/* Serializes the failure-only FWDL snapshot little-endian for REG_BINARY. */
uint32_t MtkWlanFwdlDiagSerialize(const MTK_WLAN_FWDL_DIAG *Diag, uint8_t *Out, uint32_t Capacity);

#endif
