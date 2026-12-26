/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_MDM_DEVICE_CONTEXT_H
#define MTK_MDM_DEVICE_CONTEXT_H
#define NDIS630 1
#include <ntddk.h>
#include <wdf.h>
#include <netadaptercx.h>
#include <net/virtualaddress.h>
#include <mbbcx.h>
#include <initguid.h>
#include <poclass.h>
#include <wdmguid.h>
#include "MdmControl.h"
#include "MdmData.h"
#include "MbimCore.h"
#include "SimMux.h"

#define MDM_POLL_MS 10U
#define MDM_CONTROL_MTU 4096U

/* A single pending snapshot per kind. Protected by ObjectLock. Only the
 * PASSIVE worker accesses the registry while the modem is serving requests. */
typedef struct {
    WDFWORKITEM Work;
    BOOLEAN Scheduled, StartPending, ProgressPending;
    ULONG SavedRadioWanted, SavedSlot;
    BOOLEAN RadioHeld;
    NTSTATUS HoldStatus;
    ULONGLONG StartUptimeMs;
    MDM_DIAG Start;
    MBIM_CORE_SNAPSHOT Mbim;
    MDM_DATA_SNAPSHOT Data;
} MDM_DIAGNOSTICS;

typedef struct {
    WDFDEVICE Device;
    WDFWAITLOCK ControlLock;
    HANDLE Thread; /* ModemThread, from D0 entry to D0 exit */
    WDFWORKITEM ServiceWork;
    WDFTIMER Timer;
    uint64_t ServiceDueMs; /* 0 = unarmed. ObjectLock also closes the gate at stop. */
    BOOLEAN RadioHeld;    /* ControlLock: one nonwaiting WDF S0 reference */
    NTSTATUS RadioHoldStatus;
    ULONG D0Entries, LastDx, LastPowerAction;
    WDFINTERRUPT Irqs[4];
    PDEVICE_OBJECT PowerPdo;
    MDM_VIEW Views[9];
    MDM_CONTROL Control;
    volatile LONG CoolingReduction;
    MTK_MD_COOLING Cooling;
    ULONGLONG CoolingRetryMs;
    MDM_DATA Data;
    MBIM_CORE Mbim, Second;
    MBIM_ROUTES Routes;
    SIM_MUX Mux;
    ULONG VoiceSlot;
    MDM_DIAGNOSTICS Diagnostics;
    KSPIN_LOCK ObjectLock;
    NETADAPTER Adapters[MDM_MAX_SESSIONS];
    NETPACKETQUEUE RxQueues[MDM_MAX_SESSIONS], TxQueues[MDM_MAX_SESSIONS];
    volatile LONG Active, Ready, Response, SessionMask, LinkChanged;
    volatile LONG TxProgress[MDM_MAX_SESSIONS];
    volatile LONG RxArmed[MDM_MAX_SESSIONS], TxArmed[MDM_MAX_SESSIONS];
} MDM_DEVICE;

/* Windows may request cooling while the modem is asleep. Publish only
 * the desired reduction here. The modem thread owns CCIF. */
static DEVICE_PASSIVE_COOLING MdmPassiveCooling;
static VOID MdmPassiveCooling(PVOID Context, ULONG Percentage)
{
    MDM_DEVICE *D = Context;
    if (D && Percentage <= 100U)
        InterlockedExchange(&D->CoolingReduction, (LONG)(100U - Percentage));
}

static VOID ServiceCooling(MDM_DEVICE *D, ULONGLONG Now)
{
    if (!D->Active || !D->Ready || D->Control.Stopping ||
        D->Control.Boot.State != MtkMdBootReady || Now < D->CoolingRetryMs)
        return;
    ULONG Reduction = (ULONG)InterlockedCompareExchange(&D->CoolingReduction, 0, 0);
    MTK_CCIF_HIF_STATUS Status = MtkCcifThermalUpdate(&D->Control.Hif, &D->Control.Ap,
                                                      &D->Cooling, Reduction);
    D->CoolingRetryMs = Status == MtkCcifHifOk ? 0 : Now + 100U;
}
#endif
