/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_SPM_H
#define MTK_SPM_H
#include <ntddk.h>
#include <stdint.h>
#include "Result.h"
#include "ConnPowerInterface.h"
#include "MfgPowerInterface.h"
#include "CamPowerInterface.h"
#include "VcodecPowerInterface.h"
#include "MdPowerInterface.h"
#define MTK_SPM_REQUIRED_REGIONS 4u
#define MTK_SPM_DVFSRC_REGION MTK_SPM_REQUIRED_REGIONS
#define MTK_SPM_REGIONS 5u
#define MTK_SPM_CONN_FIELDS 13u
typedef struct {void *Context;void (*Reference)(void *);void (*Dereference)(void *);} MTK_SPM_LIFETIME;
/* The one Windows owner of the shared MT6789 SPM, INFRACFG_AO, TOPCKGEN and
   APMIXED pages. It publishes the CONN power lease (MtkConn), the exclusive
   MFG power lease (the MFG resource owner) and the exclusive, policy-checked
   CAM power and camera clock lease, the video-codec lease, and the MD1
   power-domain lease. The provider does no MMIO outside a client lease: initialization,
   START, Suspend, Resume and the interface factories read and write no
   register. */
typedef enum { MtkScpAwakeAcquire, MtkScpAwakeRelease, MtkScpAwakeCleanup } MTK_SCP_AWAKE_OPERATION;
typedef struct {
    ULONG Signature,Started,Stopping,Quarantined,ReferenceFault,Suspended;
    volatile LONG Closing,Removed;
    KMUTEX Mutex;
    KMUTEX PmicMutex; /* serializes all PMIC client calls in this provider */
    PFILE_OBJECT ScpAwakeOwner;
    BOOLEAN ScpAwakeReleasePending;
    PKTHREAD AccessThread; /* thread inside the entered MFG, CAM or codec lease */
    LONG ConnReferences;
    ULONGLONG ConnGeneration,ConnToken,ConnEmiBase,ConnMdDirectBase;
    BOOLEAN ConnDirectLease;
    ULONG ConnSaved[MTK_SPM_CONN_FIELDS];
    LONG MfgReferences;
    ULONGLONG MfgGeneration,MfgToken;
    ULONG MfgQuarantined;
    LONG CamReferences;
    ULONGLONG CamGeneration,CamToken;
    ULONG CamQuarantined,CamEntered;
    LONG VcodecReferences;
    ULONGLONG VcodecGeneration,VcodecToken;
    ULONG VcodecQuarantined,VcodecEntered,VcodecParent;
    ULONG VcodecGceSaved,VcodecGceActive;
    ULONG VcoreHeld,VcoreBaseline,VcoreVote;
    LONG MdReferences;
    ULONGLONG MdGeneration,MdToken;
    MTK_SPM_LIFETIME Lifetime;
    void *Mappings[MTK_SPM_REGIONS];
    CM_PARTIAL_RESOURCE_DESCRIPTOR Raw[MTK_SPM_REGIONS],Translated[MTK_SPM_REGIONS];
} MTK_SPM_PROVIDER;
/* OS-owned START resources: four required DT windows and the optional
   DVFSRC page reported after firmware validation. START performs no MMIO. */
NTSTATUS MtkSpmInitialize(MTK_SPM_PROVIDER *,const MTK_SPM_LIFETIME *);
NTSTATUS MtkSpmStart(MTK_SPM_PROVIDER *,const CM_RESOURCE_LIST *,const CM_RESOURCE_LIST *);
NTSTATUS MtkSpmGetConnPower(MTK_SPM_PROVIDER *,MTK_CONN_POWER_INTERFACE *);
NTSTATUS MtkSpmGetConnPowerV2(MTK_SPM_PROVIDER *,MTK_CONN_POWER_INTERFACE_V2 *);
ULONGLONG MtkSpmMdDirectBase(void);
NTSTATUS MtkSpmGetMfgPower(MTK_SPM_PROVIDER *,MTK_MFG_POWER_INTERFACE *,ULONG Size,BOOLEAN WithHop);
NTSTATUS MtkSpmGetCamPower(MTK_SPM_PROVIDER *,MTK_CAM_POWER_INTERFACE *);
NTSTATUS MtkSpmGetCamPowerV2(MTK_SPM_PROVIDER *,MTK_CAM_POWER_INTERFACE_V2 *);
NTSTATUS MtkSpmGetVcodecPower(MTK_SPM_PROVIDER *,USHORT Version,MTK_VCODEC_POWER_INTERFACE *);
NTSTATUS MtkSpmGetMdPower(MTK_SPM_PROVIDER *,MTK_MD_POWER_INTERFACE *);
NTSTATUS MtkSpmScpAwake(MTK_SPM_PROVIDER *,PFILE_OBJECT,MTK_SCP_AWAKE_OPERATION);
NTSTATUS MtkSpmSetStopping(MTK_SPM_PROVIDER *,ULONG Minor);
NTSTATUS MtkSpmCancelStopping(MTK_SPM_PROVIDER *,ULONG Minor);
NTSTATUS MtkSpmStop(MTK_SPM_PROVIDER *);
/* D3 is fenced, not a hardware transition: held, unentered MFG and CAM leases
   and outstanding interface references survive it (the ACPI _DEP power
   relation keeps this provider in D0 while a consumer is in D0). An active
   CONN or MD1 lease, an entered hardware operation, or an active video
   codec parent hold vetoes the fence. */
NTSTATUS MtkSpmFencePower(MTK_SPM_PROVIDER *);
NTSTATUS MtkSpmSuspend(MTK_SPM_PROVIDER *);
NTSTATUS MtkSpmResume(MTK_SPM_PROVIDER *);
/* Withdraw before waiting for active accesses, then prohibit all MMIO.
   Revoke the CONN, MFG, CAM, VCODEC and MD1 tokens. Retain mappings until client references drain. */
NTSTATUS MtkSpmWithdraw(MTK_SPM_PROVIDER *);
NTSTATUS MtkSpmClose(MTK_SPM_PROVIDER *);
#endif
