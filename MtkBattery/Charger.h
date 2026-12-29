/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_BATTERY_CHARGER_H
#define MTK_BATTERY_CHARGER_H
/*
 * The SC89890H owner on BAT0: charging policy (ChargerCore), the shared boost
 * core (MtkSc8989xOtgCore) and the MTK_CHARGER_INTERFACE for MtkUsb.
 */
#include <Library/MtkSc8989xOtgCore.h>
#include "BatteryCore.h"
#include "BatteryDiag.h"
#include "ChargerCore.h"

typedef struct {
  WDFDEVICE Device;
  WDFWAITLOCK Lock;              /* charger bus, pins, boost core, client */
  WDFSPINLOCK InputLock;         /* the last port report */
  WDFWORKITEM Work;
  volatile LONG WorkQueued;
  volatile LONG Active;
  volatile LONG Fast;            /* poll every timer tick */
  LONG BoardMilliC;              /* set by the battery work item before each cycle */
  BOOLEAN BoardValid;
  BOOLEAN Resources;
  BOOLEAN OtgReady;
  BOOLEAN Cleaning;              /* evidence without the TCPC half */
  BOOLEAN ClientBound;
  BOOLEAN ClientAskedBoost;
  BOOLEAN InputValid;
  BOOLEAN AwaitPortQuery;        /* reject a pre-suspend report until a new owner query */
  BOOLEAN StopPending;
  BOOLEAN Changed;
  ULONGLONG I2cConnection;
  ULONGLONG PinConnection[2];    /* GPIO48, GPIO86 in _CRS order */
  WDFIOTARGET I2c;
  WDFIOTARGET Pin[2];
  MTK_CHARGER_CORE Core;
  MTK_CHARGER_CORE_RESULT LastResult;
  MTK_SC8989X_OTG_CORE Otg;
  UCHAR VbusState;               /* MTK_CHARGER_VBUS_STATE */
  UCHAR VbusReason;
  ULONG VbusSequence;
  NTSTATUS VbusStatus;
  ULONGLONG Token;
  ULONG ClientBinds;
  MTK_CHARGER_CLIENT Client;
  MTK_CHARGER_INPUT Input;
  /* InputLock: a NO_WAIT report that found the lock held, recorded by the
   * next holder (ChgApplyPendingLocked). */
  MTK_CHARGER_INPUT Pending;
  ULONGLONG PendingToken;
  BOOLEAN PendingValid;
  volatile LONG QueriesBusy;     /* NO_WAIT queries answered STATUS_DEVICE_BUSY */
  volatile LONG ReportsKept;     /* NO_WAIT reports kept for the lock holder */
  MTK_CHARGER_VBUS_RESULT Stopped;
  ULONG PinSample;
  NTSTATUS LastBusStatus;
  UCHAR LastState;
  ULONG LastLimits;
  VOID (*RequestPoll)(PVOID Context);
  VOID (*AdvanceTimer)(PVOID Context);
  PVOID RequestContext;
} MTK_BATTERY_CHARGER;

/* RequestPoll queues the battery work item (which runs the charging cycle). */
NTSTATUS BatteryChargerCreate(WDFDEVICE Device, MTK_BATTERY_CHARGER *Charger,
                              VOID (*RequestPoll)(PVOID), PVOID RequestContext);
NTSTATUS BatteryChargerPrepare(MTK_BATTERY_CHARGER *Charger, WDFCMRESLIST Translated);
VOID BatteryChargerRelease(MTK_BATTERY_CHARGER *Charger);
VOID BatteryChargerStart(MTK_BATTERY_CHARGER *Charger);
NTSTATUS BatteryChargerStop(MTK_BATTERY_CHARGER *Charger);
/* One charging cycle with the battery as last committed (NULL: unknown).
 * Returns the charger state for the battery and the VSYS reading (0 if none),
 * and TRUE when the state or the limits changed. */
BOOLEAN BatteryChargerPoll(MTK_BATTERY_CHARGER *Charger, const MTK_BATTERY_STATE *Battery,
                           MTK_BATTERY_CHARGER_STATE *State, USHORT *SystemMv);
BOOLEAN BatteryChargerWantsFastPoll(MTK_BATTERY_CHARGER *Charger);
VOID BatteryChargerDiag(MTK_BATTERY_CHARGER *Charger, MTK_BATTERY_DIAG *Record);

#endif
