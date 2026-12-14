/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "PrmClient.h"
#include <prminterface.h>

/* Three PRM statuses say a call did not run. The kernel returns
 * STATUS_PRM_INTERFACE_INACCESSIBLE until it opens the PRM interface, once,
 * after IoInitSystem; prm.sys returns STATUS_PRM_CONCURRENT_OPERATION or
 * STATUS_PRM_MODULE_ALREADY_LOCKED when another caller owns the shared PRM
 * module lock (prm.sys uses a binary 0/1 lock per PRM module). Neither
 * quarantines the client: the first is not ready, the busy statuses pause
 * 1 ms for up to 50 ms at PASSIVE_LEVEL, then return busy. The module lock
 * is acquired per call and always released on exit so sibling drivers in
 * the same PRM module (MtkSd, MtkBattery) are never starved. */
#define MTK_UFS_PRM_CONTENDED_PAUSE_100NS 10000LL
#define MTK_UFS_PRM_CONTENDED_LIMIT_100NS 500000ULL
#ifndef STATUS_PRM_MODULE_ALREADY_LOCKED
#define STATUS_PRM_MODULE_ALREADY_LOCKED ((NTSTATUS)0xC0EE0204L)
#endif

typedef enum {
  MtkUfsPrmClientUninitialized = 0,
  MtkUfsPrmClientReady = 1,
  MtkUfsPrmClientQuarantined = 2
} MTK_UFS_PRM_CLIENT_STATE;

static const GUID mHandlerGuid = {
  0xc9aef12d, 0xe26c, 0x4be7, { 0xb3, 0x45, 0x62, 0xc5, 0xf3, 0x06, 0xd1, 0x84 }
};
static PRM_INTERFACE mInterface;
static volatile LONG mClientState = MtkUfsPrmClientUninitialized;
static volatile LONG mClientBusy;
/* An unlock that did not run leaves the module lock held for the next call. */
static BOOLEAN mLockKept;

static NTSTATUS MtkUfsPrmExactStatus(NTSTATUS Status) {
  return Status==STATUS_SUCCESS?STATUS_SUCCESS:
    (NT_SUCCESS(Status)?STATUS_UNSUCCESSFUL:Status);
}

static BOOLEAN MtkUfsPrmIsBusy(NTSTATUS Status) {
  return Status==STATUS_PRM_CONCURRENT_OPERATION || Status==STATUS_PRM_MODULE_ALREADY_LOCKED;
}
static BOOLEAN MtkUfsPrmNotRun(NTSTATUS Status) {
  return Status==STATUS_PRM_INTERFACE_INACCESSIBLE || MtkUfsPrmIsBusy(Status);
}
static NTSTATUS MtkUfsPrmNotRunStatus(NTSTATUS Status) {
  return Status==STATUS_PRM_INTERFACE_INACCESSIBLE?STATUS_DEVICE_NOT_READY:STATUS_DEVICE_BUSY;
}

static ULONGLONG MtkUfsPrmNow(VOID) {
  ULONG64 Counter;
  return KeQueryInterruptTimePrecise(&Counter);
}

/* Busy PRM status at PASSIVE_LEVEL: TRUE after a 1 ms pause, until 50 ms
   after the first (*Since, MAXULONGLONG before it). */
static BOOLEAN MtkUfsPrmContended(NTSTATUS Status,ULONGLONG *Since) {
  LARGE_INTEGER Delay;
  ULONGLONG Now;
  if(!MtkUfsPrmIsBusy(Status) || KeGetCurrentIrql()!=PASSIVE_LEVEL) return FALSE;
  Now=MtkUfsPrmNow();
  if(*Since==MAXULONGLONG) *Since=Now;
  if(Now<*Since || Now-*Since>=MTK_UFS_PRM_CONTENDED_LIMIT_100NS) return FALSE;
  Delay.QuadPart=-MTK_UFS_PRM_CONTENDED_PAUSE_100NS;
  return KeDelayExecutionThread(KernelMode,FALSE,&Delay)==STATUS_SUCCESS;
}

NTSTATUS MtkUfsPrmInvoke(MTK_UFS_POWER_REQUEST *Request) {
  MTK_UFS_POWER_REQUEST Input;
  ULONG64 EfiStatus=MAXULONGLONG;
  ULONGLONG Since;
  NTSTATUS Status,UnlockStatus;
  BOOLEAN Found=FALSE,Locked=FALSE;
  GUID Guid=mHandlerGuid;
  if(KeGetCurrentIrql()!=PASSIVE_LEVEL || !Request ||
     Request->Size!=sizeof(*Request) || Request->Version!=MTK_UFS_POWER_VERSION ||
     Request->Operation>MtkUfsPowerRestore) return STATUS_INVALID_PARAMETER;
  if(InterlockedCompareExchange(&mClientBusy,1,0)!=0) return STATUS_DEVICE_BUSY;

  if(mClientState==MtkUfsPrmClientQuarantined) {
    Status=STATUS_DEVICE_NOT_READY;
    goto Exit;
  }
  if(mClientState==MtkUfsPrmClientUninitialized) {
    PRM_INTERFACE Interface;
    RtlZeroMemory(&Interface,sizeof(Interface));
    Status=ExGetPrmInterface(PRM_INTERFACE_V1,&Interface);
    if(MtkUfsPrmNotRun(Status)) { Status=MtkUfsPrmNotRunStatus(Status); goto Exit; }
    Status=MtkUfsPrmExactStatus(Status);
    if(Status!=STATUS_SUCCESS) goto Exit;
    if(Interface.Version!=PRM_INTERFACE_V1 || !Interface.LockModule || !Interface.UnlockModule ||
       !Interface.QueryHandler || !Interface.InvokeHandler) {
      Status=STATUS_NOT_SUPPORTED;
      goto Exit;
    }
    mInterface=Interface;
    mClientState=MtkUfsPrmClientReady;
  }

  if(!mLockKept) {
    Since=MAXULONGLONG;
    do Status=mInterface.LockModule(&Guid); while(MtkUfsPrmContended(Status,&Since));
    if(MtkUfsPrmNotRun(Status)) { Status=MtkUfsPrmNotRunStatus(Status); goto Exit; }
    Status=MtkUfsPrmExactStatus(Status);
    if(Status!=STATUS_SUCCESS) goto Exit;
  }
  Locked=TRUE;

  Since=MAXULONGLONG;
  do Status=mInterface.QueryHandler(&Guid,&Found); while(MtkUfsPrmContended(Status,&Since));
  if(MtkUfsPrmNotRun(Status)) { Status=MtkUfsPrmNotRunStatus(Status); goto Exit; }
  Status=MtkUfsPrmExactStatus(Status);
  if(Status==STATUS_SUCCESS && Found!=TRUE) Status=STATUS_NOT_SUPPORTED;
  if(Status!=STATUS_SUCCESS) goto Exit;

  Input=*Request;
  Since=MAXULONGLONG;
  for(;;) {
    Status=mInterface.InvokeHandler(&Guid,Request,0,&EfiStatus);
    if(!MtkUfsPrmContended(Status,&Since)) break;
    *Request=Input;
    EfiStatus=MAXULONGLONG;
  }
  if(MtkUfsPrmNotRun(Status)) {
    /* Not run: the handler never saw the request. */
    *Request=Input;
    Status=MtkUfsPrmNotRunStatus(Status);
    goto Exit;
  }
  Status=MtkUfsPrmExactStatus(Status);
  if(Status!=STATUS_SUCCESS || EfiStatus!=0) {
    /* An invocation may have reached hardware even when its reply is unusable.
     * Quarantine this client, but still unlock the shared PRM module at Exit. */
    mClientState=MtkUfsPrmClientQuarantined;
    if(Status==STATUS_SUCCESS) Status=STATUS_UNSUCCESSFUL;
    goto Exit;
  }
  Status=STATUS_SUCCESS;

Exit:
  if(Locked) {
    Since=MAXULONGLONG;
    do UnlockStatus=mInterface.UnlockModule(&Guid); while(MtkUfsPrmContended(UnlockStatus,&Since));
    if(MtkUfsPrmNotRun(UnlockStatus)) {
      mLockKept=TRUE;
    } else {
      UnlockStatus=MtkUfsPrmExactStatus(UnlockStatus);
      if(UnlockStatus==STATUS_SUCCESS) {
        mLockKept=FALSE;
      } else {
        /* Fatal unlock failure: the OS may still hold the lock. Quarantine. */
        mLockKept=TRUE;
        mClientState=MtkUfsPrmClientQuarantined;
        Status=UnlockStatus;
      }
    }
  }
  InterlockedExchange(&mClientBusy,0);
  return Status;
}
