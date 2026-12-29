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
#include "MdException.h"
#include "MdPower.h"
#include "MdRpc.h"
#include "MdRuntime.h"
#include "MdmDiag.h"
#include "MdmFs.h"
#include "MdmVoice.h"
#include "MdmPlatform.h"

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
    MTK_MD_EXCEPTION Exception;
    /* What ended the start or the service; MdmControlException follows it up. */
    MTK_MD_EE_REASON Fault;
    /* Boot status and the EMI MPU's modem violation registers at that point. */
    uint32_t FaultStatus[2], FaultMpu[3], FaultSequence;
    MDM_PLATFORM Platform;
    MDM_RPC Rpc;
    uint8_t CheckHeader[1024]; /* LK's md1_chk tag */
    uint32_t CheckHeaderBytes;
    /* The modem thread waits for it: an interrupt, the arrival of a device it
     * needs, or the cancel. */
    KEVENT Wake;
    WDFWAITLOCK RuntimeLock; /* held by the caller of MdmControlService */
    BOOLEAN ServingRuntime;
    MDM_VIEW Shared, Cached;
    /* Interrupts: the CCIF is serviced, from the modem power-on until
     * MdmControlStop has reset it. */
    volatile LONG Stopping, Watchdog, Interrupts, Pending;
    MTK_CCCI_CCIF_LINE_STATE CcifLines[2];
    BOOLEAN NeedsPowerOff, CcifPowered, Cold, CcifReady, ForceAsserted;
    BOOLEAN TxPowerRequested, VoiceNotify;
    MDM_VOICE Voice;
    uint32_t RpcReplyBytes; /* Rpc.Reply waits for room in the ring */
    uint64_t LastBootReplyTime;
    uint64_t NotifyRetryUntil; /* limit timer wakes for an unread CCIF command */
    uint32_t StopStep;      /* the MTK_MD_POWER_STEP that failed at the stop */
    MDM_FS_TRANSPORT Fs;
    MDM_FS_STORE Files;
    uint8_t Handshake[MTK_MD_RT_HS1_BYTES];
    uint8_t CcifPacket[4096];
    uint8_t FeatureRecords[MTK_MD_RT_AP_AREA_BYTES];
    int (*StartData)(void *Context);
    void (*AtReceive)(void *Context, const uint8_t *Data, uint32_t Bytes);
    void (*FenceInterrupts)(void *Context); /* returns once no ISR runs */
    void (*Report)(void *Context);          /* records MdmControlDiag */
    void *Context;
} MDM_CONTROL;

NTSTATUS MdmControlPrepare(MDM_CONTROL *Control, WDFDEVICE Device, MDM_VIEW Ap, MDM_VIEW Md,
                           const MDM_VIEW *Handoff, const MDM_VIEW *Runtime);
NTSTATUS MdmControlStart(MDM_CONTROL *Control);
/* The stock exception flow for Control->Fault, up to 35 s. Nothing else may
 * use the control plane meanwhile. */
void MdmControlException(MDM_CONTROL *Control);
/* Ends every wait of the modem thread. */
void MdmControlCancel(MDM_CONTROL *Control);
/* Modem power-off, then ccif_stop. The end of dpmaif_stop, clocks off and
 * reset, follows it, as in ccci_hif_state_notification(GATED): no register of
 * the engine may be touched from there on. */
NTSTATUS MdmControlStop(MDM_CONTROL *Control);
NTSTATUS MdmControlResetData(MDM_CONTROL *Control);
NTSTATUS MdmControlRelease(MDM_CONTROL *Control);
BOOLEAN MdmControlInterrupt(MDM_CONTROL *Control, unsigned Line);
/* FALSE: the modem raised an exception or its watchdog; see Fault. */
BOOLEAN MdmControlService(MDM_CONTROL *Control);
/* Control->Diag with the current server counters. */
const MDM_DIAG *MdmControlDiag(MDM_CONTROL *Control);
VOICE_WRITE MdmControlVoiceSend(void *Context, uint8_t *Frame, uint32_t Bytes);
bool MdmControlSendAt(MDM_CONTROL *Control, const uint8_t *Data, size_t Length);
#endif
