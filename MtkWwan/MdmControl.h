/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_MDM_CONTROL_H
#define MTK_MDM_CONTROL_H

#include <stdbool.h>
#include <ntddk.h>
#include <wdf.h>
#include <prminterface.h>
#include <Library/MtkCcciRuntimeHandoff.h>
#include "../MtkSpm/MdPowerInterface.h"
#include "CcifHif.h"
#include "MdBoot.h"
#include "MdPower.h"
#include "MdRuntime.h"
#include "MdmDiag.h"
#include "MdmFs.h"

typedef struct {
    uint8_t *Va;
    uint32_t Bytes;
} MDM_VIEW;

typedef struct {
    WDFIOTARGET PowerTarget;
    MTK_MD_POWER_INTERFACE Power;
    uint64_t PowerToken;
    PRM_INTERFACE Prm;
    MTK_MD_POWER_OPS Ops;
    MTK_MD_POWER_TRACE Trace;
    MDM_DIAG Diag;
    MTK_MD_SMEM_LAYOUT Layout;
    MTK_CCCI_RUNTIME_HANDOFF Runtime;
    MTK_CCCI_CCIF_IO Ap, Md;
    MTK_CCIF_HIF Hif;
    MTK_MD_BOOT Boot;
    MDM_VIEW Shared, Cached;
    /* Interrupts: CCIF is routed and serviced (set after MD power-on, cleared
     * by MdmControlQuiesceInterrupts once both routes are masked). */
    volatile LONG Stopping, Watchdog, Interrupts, Pending;
    MTK_CCCI_CCIF_LINE_STATE CcifLines[2];
    BOOLEAN NeedsPowerOff, Cold, CcifReady;
    MDM_FS_TRANSPORT Fs;
    MDM_FS_STORE Files;
    uint8_t Handshake[MTK_MD_RT_HS1_BYTES];
    uint8_t CcifPacket[4096];
    uint8_t FeatureRecords[MTK_MD_RT_AP_AREA_BYTES];
    int (*StartData)(void *Context);
    void (*AtReceive)(void *Context, const uint8_t *Data, uint32_t Bytes);
    void *Context;
} MDM_CONTROL;

NTSTATUS MdmControlPrepare(MDM_CONTROL *Control, WDFDEVICE Device, MDM_VIEW Ap, MDM_VIEW Md,
                           const MDM_VIEW *Handoff, const MDM_VIEW *Runtime);
NTSTATUS MdmControlStart(MDM_CONTROL *Control);
NTSTATUS MdmControlStop(MDM_CONTROL *Control);
NTSTATUS MdmControlResetData(MDM_CONTROL *Control);
NTSTATUS MdmControlRelease(MDM_CONTROL *Control);
BOOLEAN MdmControlInterrupt(MDM_CONTROL *Control, unsigned Line);
/* Mask both CCIF routes at the device and ack what is pending, then stop
 * servicing. The caller fences the ISRs afterwards. */
void MdmControlQuiesceInterrupts(MDM_CONTROL *Control);
BOOLEAN MdmControlService(MDM_CONTROL *Control);
bool MdmControlSendAt(MDM_CONTROL *Control, const uint8_t *Data, size_t Length);
#endif
