/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "Host.h"
#include "PmicInterface.h"
#include "PrmSession.h"
#include "ScpAwakeIo.h"
#define T70_TRACE_DRIVER "MtkSpm"
#include "../Tools/T70DriverTrace.h"
#define SH_SIGNATURE 0x48533530u
#define SH_TAG 0x30533530u
typedef struct {
    ULONG Signature;
    PDEVICE_OBJECT Device,Pdo,Lower;
    IO_REMOVE_LOCK RemoveLock;
    PIO_WORKITEM Reap;
    volatile LONG InterfacePins,Removing,RemoveDone,ReapState,PnpActive;
    volatile LONG Published;
    UNICODE_STRING ConnLink,MfgLink,CamLink,VcodecLink,MdLink,ScpAwakeLink;
    ULONG SpmInitialized,Quarantined;
    DEVICE_POWER_STATE DevicePowerState;
    PIRP SystemPowerIrp;
    NTSTATUS CleanupStatus;
    MTK_SPM_PROVIDER Spm;
} MTK_SPM_HOST;
static void ShRequestReap(MTK_SPM_HOST *H);
static NTSTATUS ShExact(NTSTATUS S) {return S!=STATUS_SUCCESS && NT_SUCCESS(S)?STATUS_UNSUCCESSFUL:S;}
static MTK_SPM_HOST *ShHost(PDEVICE_OBJECT Device) {
    MTK_SPM_HOST *H=Device?Device->DeviceExtension:0;
    return H && H->Signature==SH_SIGNATURE && H->Device==Device?H:0;
}
static void ShReference(void *Context) {
    MTK_SPM_HOST *H=Context;ObReferenceObject(H->Device);
    InterlockedIncrement(&H->InterfacePins);
}
static void ShDereference(void *Context) {
    MTK_SPM_HOST *H=Context;PDEVICE_OBJECT Device=H->Device;
    if(InterlockedDecrement(&H->InterfacePins)<0) {
        InterlockedExchange((volatile LONG *)&H->Spm.ReferenceFault,1);return;
    }
    ShRequestReap(H);ObDereferenceObject(Device);
}
/* No interface lock participates in IRP remove rundown: a poisoned lease must
   retain its objects without hanging the system's REMOVE_DEVICE request. */
static NTSTATUS ShCleanup(MTK_SPM_HOST *H) {
    if(InterlockedCompareExchange(&H->InterfacePins,0,0))return STATUS_DEVICE_BUSY;
    /* Do not unload the owner while a known PRM module pin remains. */
    NTSTATUS Status=MtkPrmDrain();
    if(Status!=STATUS_SUCCESS)return Status;
    return H->SpmInitialized?MtkSpmClose(&H->Spm):STATUS_SUCCESS;
}
static void ShFreeLinks(MTK_SPM_HOST *H) {
    if(H->ConnLink.Buffer)RtlFreeUnicodeString(&H->ConnLink);
    if(H->MfgLink.Buffer)RtlFreeUnicodeString(&H->MfgLink);
    if(H->MdLink.Buffer)RtlFreeUnicodeString(&H->MdLink);
    if(H->VcodecLink.Buffer)RtlFreeUnicodeString(&H->VcodecLink);
    if(H->CamLink.Buffer)RtlFreeUnicodeString(&H->CamLink);
    if(H->ScpAwakeLink.Buffer)RtlFreeUnicodeString(&H->ScpAwakeLink);
}
static void ShReap(PDEVICE_OBJECT Device,void *Context) {
    MTK_SPM_HOST *H=Context;(void)Device;
    for(;;) {
        H->CleanupStatus=ShCleanup(H);
        if(H->CleanupStatus==STATUS_SUCCESS) {
            /* No valid reference can reappear after both admission and remove
               rundown closed. An I/O work item pins the device/code to return. */
            InterlockedExchange(&H->ReapState,3);
            PDEVICE_OBJECT Pdo=H->Pdo;PIO_WORKITEM Work=H->Reap;
            H->Reap=0;H->Signature=0;
            ShFreeLinks(H);
            IoFreeWorkItem(Work);ObDereferenceObject(Pdo);IoDeleteDevice(Device);return;
        }
        H->Quarantined=1;
        /* 0 idle, 1 queued/running, 2 notified while running, 3 destroyed.
           The last dereference cannot be lost while this worker goes idle. */
        LONG Previous=InterlockedCompareExchange(&H->ReapState,0,1);
        if(Previous==1)return;
        if(Previous!=2)return;
        InterlockedCompareExchange(&H->ReapState,1,2);
    }
}
static void ShRequestReap(MTK_SPM_HOST *H) {
    if(!InterlockedCompareExchange(&H->RemoveDone,0,0))return;
    for(;;) {
        LONG State=InterlockedCompareExchange(&H->ReapState,0,0);
        if(State==3 || State==2)return;
        if(State==1) {
            if(InterlockedCompareExchange(&H->ReapState,2,1)==1)return;
        } else if(InterlockedCompareExchange(&H->ReapState,1,0)==0) {
            IoQueueWorkItem(H->Reap,ShReap,DelayedWorkQueue,H);return;
        }
    }
}
/* Best effort at PASSIVE_LEVEL, after the provider returns and releases its
   hardware lock. No registry flush on the device power-transition path. */
#define SH_DIAG_NAME(Text) {sizeof(Text)-sizeof(WCHAR),sizeof(Text),(PWSTR)(Text)}
static void ShRecord(MTK_SPM_HOST *H,const UNICODE_STRING *Names,ULONG *Data,ULONG Count) {
    HANDLE Key;
    NTSTATUS Open=IoOpenDeviceRegistryKey(H->Pdo,PLUGPLAY_REGKEY_DEVICE,KEY_SET_VALUE,&Key);
    if(!NT_SUCCESS(Open))return;
    for(ULONG Index=0;Index<Count;++Index) {
        UNICODE_STRING Name=Names[Index];
        NTSTATUS Write=ZwSetValueKey(Key,&Name,0,REG_DWORD,&Data[Index],sizeof(ULONG));
        if(!NT_SUCCESS(Write)) {
            DbgPrintEx(DPFLTR_IHVDRIVER_ID,DPFLTR_ERROR_LEVEL,
                       "MtkSpm: diagnostic write %lu status 0x%08lx\n",Index,(ULONG)Write);
        }
    }
    ZwClose(Key);
}
static void ShRecordStart(MTK_SPM_HOST *H,ULONG Stage,ULONG Detail,NTSTATUS Status,NTSTATUS Cleanup) {
    static const UNICODE_STRING Names[]={
        SH_DIAG_NAME(L"MtkSpmStartStage"),SH_DIAG_NAME(L"MtkSpmStartDetail"),
        SH_DIAG_NAME(L"MtkSpmStartStatus"),SH_DIAG_NAME(L"MtkSpmStartCleanupStatus")
    };
    ULONG Data[]={Stage,Detail,(ULONG)Status,(ULONG)Cleanup};
    DbgPrintEx(DPFLTR_IHVDRIVER_ID,Status==STATUS_SUCCESS?DPFLTR_INFO_LEVEL:DPFLTR_ERROR_LEVEL,
               "MtkSpm: START stage %lu interface %lu status 0x%08lx cleanup 0x%08lx\n",
               Stage,Detail,(ULONG)Status,(ULONG)Cleanup);
    ShRecord(H,Names,Data,RTL_NUMBER_OF(Data));
}
static void ShRecordPowerFailure(MTK_SPM_HOST *H,DEVICE_POWER_STATE State,ULONG Stage,
                                 NTSTATUS Status,NTSTATUS Rollback) {
    static const UNICODE_STRING Resume[]={
        SH_DIAG_NAME(L"MtkSpmResumeFailureStage"),SH_DIAG_NAME(L"MtkSpmResumeFailureStatus"),
        SH_DIAG_NAME(L"MtkSpmResumeRollbackStatus")
    };
    static const UNICODE_STRING Suspend[]={
        SH_DIAG_NAME(L"MtkSpmSuspendFailureStage"),SH_DIAG_NAME(L"MtkSpmSuspendFailureStatus"),
        SH_DIAG_NAME(L"MtkSpmSuspendRollbackStatus")
    };
    ULONG Data[]={Stage,(ULONG)Status,(ULONG)Rollback};
    ShRecord(H,State==PowerDeviceD0?Resume:Suspend,Data,RTL_NUMBER_OF(Data));
}
#undef SH_DIAG_NAME
static NTSTATUS ShPublish(MTK_SPM_HOST *H,ULONG *Detail) {
    PUNICODE_STRING Links[]={&H->ConnLink,&H->MfgLink,&H->CamLink,&H->VcodecLink,&H->MdLink,&H->ScpAwakeLink};
    for (ULONG Index=0; Index<RTL_NUMBER_OF(Links); ++Index) {
        *Detail=Index+1;
        NTSTATUS Status=IoSetDeviceInterfaceState(Links[Index],TRUE);
        if (!NT_SUCCESS(Status)) {
            while (Index) (void)IoSetDeviceInterfaceState(Links[--Index],FALSE);
            return Status;
        }
    }
    *Detail=0;
    InterlockedExchange(&H->Published,1);
    return STATUS_SUCCESS;
}
static void ShUnpublish(MTK_SPM_HOST *H) {
    if(InterlockedExchange(&H->Published,0)) {
        (void)IoSetDeviceInterfaceState(&H->ScpAwakeLink,FALSE);
        (void)IoSetDeviceInterfaceState(&H->MdLink,FALSE);
        (void)IoSetDeviceInterfaceState(&H->VcodecLink,FALSE);
        (void)IoSetDeviceInterfaceState(&H->CamLink,FALSE);
        (void)IoSetDeviceInterfaceState(&H->MfgLink,FALSE);
        (void)IoSetDeviceInterfaceState(&H->ConnLink,FALSE);
    }
}
static MALI_RESULT NTAPI ShPmicExecute(PVOID Context,MTK_PMIC_REQUEST *Request) {
    MTK_SPM_HOST *H=Context;
    if(!H || !Request || KeGetCurrentIrql()!=PASSIVE_LEVEL || H->Signature!=SH_SIGNATURE)
        return MaliInvalid;
    NTSTATUS Status=KeWaitForSingleObject(&H->Spm.PmicMutex,Executive,KernelMode,FALSE,NULL);
    if(Status!=STATUS_SUCCESS)return MaliFault;
    MALI_RESULT Result;
    if(InterlockedCompareExchange(&H->Removing,0,0) ||
       !InterlockedCompareExchange(&H->Published,0,0) ||
       InterlockedCompareExchange((volatile LONG *)&H->Spm.Stopping,0,0) ||
       InterlockedCompareExchange((volatile LONG *)&H->Spm.Suspended,0,0))
        Result=MaliOffline;
    else
        Result=MtkPmicServiceExecute(Request);
    KeReleaseMutex(&H->Spm.PmicMutex,FALSE);
    return Result;
}

static NTSTATUS ShQueryPmic(MTK_SPM_HOST *H,PIO_STACK_LOCATION Stack) {
    if(InterlockedCompareExchange(&H->Removing,0,0))return STATUS_DEVICE_REMOVED;
    if(!InterlockedCompareExchange(&H->Published,0,0))return STATUS_DEVICE_NOT_READY;
    if(Stack->Parameters.QueryInterface.Version!=MTK_PMIC_INTERFACE_VERSION)return STATUS_NOT_SUPPORTED;
    if(Stack->Parameters.QueryInterface.Size<sizeof(MTK_PMIC_INTERFACE))return STATUS_BUFFER_TOO_SMALL;
    MTK_PMIC_INTERFACE *Out=(MTK_PMIC_INTERFACE *)Stack->Parameters.QueryInterface.Interface;
    if(!Out)return STATUS_INVALID_PARAMETER;
    MTK_PMIC_INTERFACE Interface={
        .Header={sizeof(Interface),MTK_PMIC_INTERFACE_VERSION,H,ShReference,ShDereference},
        .Execute=ShPmicExecute
    };
    ShReference(H);
    *Out=Interface;
    return STATUS_SUCCESS;
}

typedef enum {ShConnLease,ShMfgLease,ShCamLease,ShVcodecLease,ShMdLease} SH_LEASE;
static NTSTATUS ShQueryPower(MTK_SPM_HOST *H,PIO_STACK_LOCATION Stack,SH_LEASE Lease) {
    if(InterlockedCompareExchange(&H->Removing,0,0))return STATUS_DEVICE_REMOVED;
    if(!InterlockedCompareExchange(&H->Published,0,0))return STATUS_DEVICE_NOT_READY;
    if(Lease==ShMdLease) {
        if(Stack->Parameters.QueryInterface.Version!=MTK_MD_POWER_INTERFACE_VERSION)return STATUS_NOT_SUPPORTED;
        if(Stack->Parameters.QueryInterface.Size<sizeof(MTK_MD_POWER_INTERFACE))return STATUS_BUFFER_TOO_SMALL;
        return MtkSpmGetMdPower(&H->Spm,(MTK_MD_POWER_INTERFACE *)Stack->Parameters.QueryInterface.Interface);
    }
    if(Lease==ShVcodecLease) {
        USHORT Version=Stack->Parameters.QueryInterface.Version;
        if(Version!=MTK_VCODEC_POWER_INTERFACE_VERSION && Version!=MTK_VCODEC_POWER_CLOCK_VERSION &&
           Version!=MTK_VCODEC_POWER_GCE_VERSION)return STATUS_NOT_SUPPORTED;
        ULONG Required=Version==MTK_VCODEC_POWER_GCE_VERSION?
            sizeof(MTK_VCODEC_POWER_GCE_INTERFACE):sizeof(MTK_VCODEC_POWER_INTERFACE);
        if(Stack->Parameters.QueryInterface.Size<Required)return STATUS_BUFFER_TOO_SMALL;
        return MtkSpmGetVcodecPower(&H->Spm,Version,
                                   (MTK_VCODEC_POWER_INTERFACE *)Stack->Parameters.QueryInterface.Interface);
    }
    if(Lease==ShCamLease) {
        const BOOLEAN V2=RtlEqualMemory(Stack->Parameters.QueryInterface.InterfaceType,
            &GUID_MTK_CAM_POWER_INTERFACE_V2,sizeof(GUID));
        USHORT Version=Stack->Parameters.QueryInterface.Version;
        ULONG Required=V2?sizeof(MTK_CAM_POWER_INTERFACE_V2):sizeof(MTK_CAM_POWER_INTERFACE);
        if(Version!=(V2?MTK_CAM_POWER_INTERFACE_VERSION_2:MTK_CAM_POWER_INTERFACE_VERSION))
            return STATUS_NOT_SUPPORTED;
        if(Stack->Parameters.QueryInterface.Size<Required)return STATUS_BUFFER_TOO_SMALL;
        return V2?
            MtkSpmGetCamPowerV2(&H->Spm,(MTK_CAM_POWER_INTERFACE_V2 *)Stack->Parameters.QueryInterface.Interface):
            MtkSpmGetCamPower(&H->Spm,(MTK_CAM_POWER_INTERFACE *)Stack->Parameters.QueryInterface.Interface);
    }
    if(Lease==ShMfgLease) {
        const BOOLEAN V2=RtlEqualMemory(Stack->Parameters.QueryInterface.InterfaceType,
            &GUID_MTK_MFG_POWER_INTERFACE_V2,sizeof(GUID));
        if(Stack->Parameters.QueryInterface.Version!=(V2?MTK_MFG_POWER_INTERFACE_VERSION_2:MTK_MFG_POWER_INTERFACE_VERSION))
            return STATUS_NOT_SUPPORTED;
        if(Stack->Parameters.QueryInterface.Size<(V2?sizeof(MTK_MFG_POWER_INTERFACE_V2):sizeof(MTK_MFG_POWER_INTERFACE)))
            return STATUS_BUFFER_TOO_SMALL;
        return MtkSpmGetMfgPower(&H->Spm,(MTK_MFG_POWER_INTERFACE *)Stack->Parameters.QueryInterface.Interface,
            Stack->Parameters.QueryInterface.Size,V2);
    }
    if(Stack->Parameters.QueryInterface.Version==MTK_CONN_POWER_INTERFACE_VERSION) {
        if(Stack->Parameters.QueryInterface.Size<sizeof(MTK_CONN_POWER_INTERFACE))return STATUS_BUFFER_TOO_SMALL;
        return MtkSpmGetConnPower(&H->Spm,(MTK_CONN_POWER_INTERFACE *)Stack->Parameters.QueryInterface.Interface);
    }
    if(Stack->Parameters.QueryInterface.Version==MTK_CONN_POWER_DIRECT_VERSION) {
        if(Stack->Parameters.QueryInterface.Size<sizeof(MTK_CONN_POWER_INTERFACE_V2))return STATUS_BUFFER_TOO_SMALL;
        return MtkSpmGetConnPowerV2(&H->Spm,(MTK_CONN_POWER_INTERFACE_V2 *)Stack->Parameters.QueryInterface.Interface);
    }
    return STATUS_NOT_SUPPORTED;
}
static void ShPnpWait(MTK_SPM_HOST *H) {
    LARGE_INTEGER Delay;Delay.QuadPart=-10000;
    while(InterlockedCompareExchange(&H->PnpActive,1,0))
        KeDelayExecutionThread(KernelMode,FALSE,&Delay);
}
/* Shared nonalertable lower-PnP completion drain; caller validates/pins IRP and lower. */
static NTSTATUS ShForwardComplete(PDEVICE_OBJECT Device,PIRP Irp,void *Context) {
    (void)Device;(void)Irp;KeSetEvent((PKEVENT)Context,IO_NO_INCREMENT,FALSE);
    return STATUS_MORE_PROCESSING_REQUIRED;
}
static NTSTATUS ShForwardPnp(PDEVICE_OBJECT Lower,PIRP Irp) {
    KEVENT Event;KeInitializeEvent(&Event,NotificationEvent,FALSE);
    IoCopyCurrentIrpStackLocationToNext(Irp);
    IoSetCompletionRoutine(Irp,ShForwardComplete,&Event,TRUE,TRUE,TRUE);
    (void)IoCallDriver(Lower,Irp);
    KeWaitForSingleObject(&Event,Executive,KernelMode,FALSE,0);
    return ShExact(Irp->IoStatus.Status);
}
static NTSTATUS ShPnp(MTK_SPM_HOST *H,PIRP Irp) {
    PIO_STACK_LOCATION Stack=IoGetCurrentIrpStackLocation(Irp);UCHAR Minor=Stack->MinorFunction;
    int Forced=Minor==IRP_MN_REMOVE_DEVICE || Minor==IRP_MN_SURPRISE_REMOVAL;
    ShPnpWait(H);
    NTSTATUS S=STATUS_SUCCESS;
    NTSTATUS Cleanup=STATUS_PENDING;
    ULONG StartStage=1,StartDetail=0;
    if(Forced) {
        /* A driver must not fail either request. */
        if(MtkSpmWithdraw(&H->Spm)!=STATUS_SUCCESS)H->Spm.Quarantined=1;
        ShUnpublish(H);
    } else switch(Minor) {
    case IRP_MN_START_DEVICE:
        if(H->Spm.Started)S=STATUS_DEVICE_BUSY;
        break;
    case IRP_MN_QUERY_STOP_DEVICE:case IRP_MN_QUERY_REMOVE_DEVICE:
        S=MtkSpmSetStopping(&H->Spm,Minor);
        if(S==STATUS_SUCCESS) {
            S=KeWaitForSingleObject(&H->Spm.PmicMutex,Executive,KernelMode,FALSE,NULL);
            if(S==STATUS_SUCCESS) {
                S=MtkPrmDrain();
                KeReleaseMutex(&H->Spm.PmicMutex,FALSE);
            }
            if(S!=STATUS_SUCCESS) {
                (void)MtkSpmCancelStopping(&H->Spm,
                    Minor==IRP_MN_QUERY_STOP_DEVICE?IRP_MN_CANCEL_STOP_DEVICE:IRP_MN_CANCEL_REMOVE_DEVICE);
                if(S==STATUS_PRM_CONCURRENT_OPERATION || S==STATUS_PRM_MODULE_LOCKED)
                    S=STATUS_DEVICE_BUSY;
            }
        }
        break;
    case IRP_MN_STOP_DEVICE:
        /* Release the hardware before the lower drivers see the request. */
        S=MtkSpmSetStopping(&H->Spm,Minor);
        if(S==STATUS_SUCCESS){ShUnpublish(H);S=MtkSpmStop(&H->Spm);}
        break;
    default:break;
    }
    if(S==STATUS_SUCCESS) {
        Irp->IoStatus.Status=STATUS_SUCCESS;Irp->IoStatus.Information=0;
        if(Minor==IRP_MN_START_DEVICE)StartStage=2;
        S=ShForwardPnp(H->Lower,Irp);
        if(S==STATUS_SUCCESS)switch(Minor) {
        case IRP_MN_START_DEVICE:
            StartStage=3;
            S=MtkSpmStart(&H->Spm,Stack->Parameters.StartDevice.AllocatedResources,
                Stack->Parameters.StartDevice.AllocatedResourcesTranslated);
            if(S==STATUS_SUCCESS) {
                StartStage=4;
                S=ShPublish(H,&StartDetail);
                if(S!=STATUS_SUCCESS)Cleanup=MtkSpmStop(&H->Spm);
                else {
                    POWER_STATE DevPower;
                    DevPower.DeviceState=PowerDeviceD0;
                    H->DevicePowerState=PowerDeviceD0;
                    PoSetPowerState(H->Device,DevicePowerState,DevPower);
                    StartStage=5;
                }
            }
            break;
        case IRP_MN_CANCEL_STOP_DEVICE:case IRP_MN_CANCEL_REMOVE_DEVICE:
            S=MtkSpmCancelStopping(&H->Spm,Minor);break;
        default:break;
        }
    }
    if(Minor==IRP_MN_START_DEVICE)ShRecordStart(H,StartStage,StartDetail,S,Cleanup);
    else if(Forced || Minor==IRP_MN_STOP_DEVICE)
        DbgPrintEx(DPFLTR_IHVDRIVER_ID,DPFLTR_INFO_LEVEL,
                   "MtkSpm: PnP stop/withdraw minor %u status 0x%08lx\n",(unsigned)Minor,(ULONG)S);
    InterlockedExchange(&H->PnpActive,0);Irp->IoStatus.Status=S;return S;
}
static NTSTATUS ShPowerComplete(PDEVICE_OBJECT Device,PIRP Irp,void *Context) {
    (void)Device;(void)Irp;KeSetEvent((PKEVENT)Context,IO_NO_INCREMENT,FALSE);
    return STATUS_MORE_PROCESSING_REQUIRED;
}
static NTSTATUS ShPowerPassComplete(PDEVICE_OBJECT Device,PIRP Irp,void *Context) {
    MTK_SPM_HOST *H=Context;(void)Device;
    if(Irp->PendingReturned)IoMarkIrpPending(Irp);
    PoStartNextPowerIrp(Irp);
    IoReleaseRemoveLock(&H->RemoveLock,Irp);
    return STATUS_CONTINUE_COMPLETION;
}
static VOID ShSystemSleepDeviceDone(PDEVICE_OBJECT Device,UCHAR Minor,POWER_STATE State,
                                    PVOID Context,PIO_STATUS_BLOCK IoStatus) {
    MTK_SPM_HOST *H=Context;
    PIRP Irp=(PIRP)InterlockedExchangePointer((PVOID *)&H->SystemPowerIrp,NULL);
    (void)Device;(void)Minor;(void)State;(void)IoStatus;
    if(!Irp)return;
    PoSetPowerState(H->Device,SystemPowerState,IoGetCurrentIrpStackLocation(Irp)->Parameters.Power.State);
    IoCopyCurrentIrpStackLocationToNext(Irp);
    IoSetCompletionRoutine(Irp,ShPowerPassComplete,H,TRUE,TRUE,TRUE);
    (void)PoCallDriver(H->Lower,Irp);
}
static VOID ShSystemWakeDeviceDone(PDEVICE_OBJECT Device,UCHAR Minor,POWER_STATE State,
                                   PVOID Context,PIO_STATUS_BLOCK IoStatus) {
    MTK_SPM_HOST *H=Context;
    PIRP Irp=(PIRP)InterlockedExchangePointer((PVOID *)&H->SystemPowerIrp,NULL);
    (void)Device;(void)Minor;(void)State;(void)IoStatus;
    if(!Irp)return;
    PoStartNextPowerIrp(Irp);
    IoReleaseRemoveLock(&H->RemoveLock,Irp);
    IoCompleteRequest(Irp,IO_NO_INCREMENT);
}
static NTSTATUS ShSystemWakeComplete(PDEVICE_OBJECT Device,PIRP Irp,void *Context) {
    MTK_SPM_HOST *H=Context;(void)Device;
    if(NT_SUCCESS(Irp->IoStatus.Status)) {
        PoSetPowerState(H->Device,SystemPowerState,IoGetCurrentIrpStackLocation(Irp)->Parameters.Power.State);
        if(H->DevicePowerState!=PowerDeviceD0) {
            POWER_STATE DevPower;DevPower.DeviceState=PowerDeviceD0;
            H->SystemPowerIrp=Irp;
            NTSTATUS R=PoRequestPowerIrp(H->Pdo,IRP_MN_SET_POWER,DevPower,ShSystemWakeDeviceDone,H,NULL);
            if(R==STATUS_PENDING || R==STATUS_SUCCESS)return STATUS_MORE_PROCESSING_REQUIRED;
            (void)InterlockedExchangePointer((PVOID *)&H->SystemPowerIrp,NULL);
        }
    }
    if(Irp->PendingReturned)IoMarkIrpPending(Irp);
    PoStartNextPowerIrp(Irp);
    IoReleaseRemoveLock(&H->RemoveLock,Irp);
    return STATUS_CONTINUE_COMPLETION;
}
static NTSTATUS ShSystemPower(MTK_SPM_HOST *H,PIRP Irp) {
    PIO_STACK_LOCATION Stack=IoGetCurrentIrpStackLocation(Irp);
    SYSTEM_POWER_STATE Sys=Stack->Parameters.Power.State.SystemState;
    IoMarkIrpPending(Irp);
    if(Sys!=PowerSystemWorking) {
        if(H->DevicePowerState!=PowerDeviceD3) {
            POWER_STATE DevPower;DevPower.DeviceState=PowerDeviceD3;
            H->SystemPowerIrp=Irp;
            NTSTATUS R=PoRequestPowerIrp(H->Pdo,IRP_MN_SET_POWER,DevPower,ShSystemSleepDeviceDone,H,NULL);
            if(R==STATUS_PENDING || R==STATUS_SUCCESS)return STATUS_PENDING;
            if(!InterlockedExchangePointer((PVOID *)&H->SystemPowerIrp,NULL))return STATUS_PENDING;
        }
        PoSetPowerState(H->Device,SystemPowerState,Stack->Parameters.Power.State);
        IoCopyCurrentIrpStackLocationToNext(Irp);
        IoSetCompletionRoutine(Irp,ShPowerPassComplete,H,TRUE,TRUE,TRUE);
        (void)PoCallDriver(H->Lower,Irp);
        return STATUS_PENDING;
    }
    IoCopyCurrentIrpStackLocationToNext(Irp);
    IoSetCompletionRoutine(Irp,ShSystemWakeComplete,H,TRUE,TRUE,TRUE);
    (void)PoCallDriver(H->Lower,Irp);
    return STATUS_PENDING;
}
static NTSTATUS ShPower(MTK_SPM_HOST *H,PIRP Irp) {
    PIO_STACK_LOCATION Stack=IoGetCurrentIrpStackLocation(Irp);
    DEVICE_POWER_STATE State=Stack->Parameters.Power.State.DeviceState;
    if(KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
    if(State!=PowerDeviceD0 && State!=PowerDeviceD3)return STATUS_NOT_SUPPORTED;
    NTSTATUS Prep=STATUS_SUCCESS;
    if(State==PowerDeviceD3) {
        Prep=MtkSpmSuspend(&H->Spm);
        if(Prep!=STATUS_SUCCESS) {
            DbgPrintEx(DPFLTR_IHVDRIVER_ID,DPFLTR_ERROR_LEVEL,
                       "MtkSpm: power state %u local preparation failed 0x%08lx\n",(unsigned)State,(ULONG)Prep);
            ShRecordPowerFailure(H,State,1,Prep,STATUS_PENDING);
            return Prep;
        }
        /* Drain any in-flight PMIC PRM request while Suspended is visible. */
        if(KeWaitForSingleObject(&H->Spm.PmicMutex,Executive,KernelMode,FALSE,NULL)==STATUS_SUCCESS) {
            (void)MtkPrmDrain();
            KeReleaseMutex(&H->Spm.PmicMutex,FALSE);
        }
    } else if(H->DevicePowerState!=PowerDeviceD0 || InterlockedCompareExchange((volatile LONG *)&H->Spm.Suspended,0,0)) {
        Prep=MtkSpmFencePower(&H->Spm);
        if(Prep!=STATUS_SUCCESS) {
            DbgPrintEx(DPFLTR_IHVDRIVER_ID,DPFLTR_ERROR_LEVEL,
                       "MtkSpm: power state %u local preparation failed 0x%08lx\n",(unsigned)State,(ULONG)Prep);
            ShRecordPowerFailure(H,State,1,Prep,STATUS_PENDING);
            return Prep;
        }
    }
    NTSTATUS Cleanup=STATUS_PENDING;
    KEVENT Event;KeInitializeEvent(&Event,NotificationEvent,FALSE);
    IoCopyCurrentIrpStackLocationToNext(Irp);
    IoSetCompletionRoutine(Irp,ShPowerComplete,&Event,TRUE,TRUE,TRUE);
    (void)PoCallDriver(H->Lower,Irp);
    KeWaitForSingleObject(&Event,Executive,KernelMode,FALSE,0);
    NTSTATUS S=ShExact(Irp->IoStatus.Status);
    NTSTATUS Lower=S;
    if(S==STATUS_SUCCESS && State==PowerDeviceD0) {
        if(InterlockedCompareExchange((volatile LONG *)&H->Spm.Suspended,0,0))
            S=MtkSpmResume(&H->Spm);
    } else if(S!=STATUS_SUCCESS && State==PowerDeviceD3 && Prep==STATUS_SUCCESS) {
        Cleanup=MtkSpmResume(&H->Spm);
    }
    DbgPrintEx(DPFLTR_IHVDRIVER_ID,S==STATUS_SUCCESS?DPFLTR_INFO_LEVEL:DPFLTR_ERROR_LEVEL,
               "MtkSpm: power state %u lower 0x%08lx final 0x%08lx rollback 0x%08lx\n",
               (unsigned)State,(ULONG)Lower,(ULONG)S,(ULONG)Cleanup);
    if(S==STATUS_SUCCESS) {
        H->DevicePowerState=State;
        PoSetPowerState(H->Device,DevicePowerState,Stack->Parameters.Power.State);
    } else {
        ShRecordPowerFailure(H,State,Lower==STATUS_SUCCESS?3:2,S,Cleanup);
    }
    return S;
}
static NTSTATUS ShHardwareId(PDEVICE_OBJECT Pdo) {
    WCHAR Buffer[128],Text[]=L"ACPI\\HANA679A";ULONG Bytes=0;
    UNICODE_STRING Expected={sizeof(Text)-sizeof(WCHAR),sizeof(Text),Text};
    NTSTATUS S=IoGetDeviceProperty(Pdo,DevicePropertyHardwareID,sizeof(Buffer),Buffer,&Bytes);
    if(S!=STATUS_SUCCESS)return ShExact(S);
    if(Bytes<2*sizeof(WCHAR) || Bytes>sizeof(Buffer) || (Bytes&1) ||
       Buffer[Bytes/sizeof(WCHAR)-1] || Buffer[Bytes/sizeof(WCHAR)-2])return STATUS_DEVICE_CONFIGURATION_ERROR;
    ULONG Offset=0,Count=Bytes/sizeof(WCHAR);int Found=0;
    while(Offset<Count && Buffer[Offset]) {
        ULONG End=Offset;while(End<Count && Buffer[End])++End;
        UNICODE_STRING Id={(USHORT)((End-Offset)*sizeof(WCHAR)),(USHORT)((End-Offset)*sizeof(WCHAR)),Buffer+Offset};
        if(RtlEqualUnicodeString(&Id,&Expected,TRUE))Found=1;
        Offset=End+1;
    }
    return Found?STATUS_SUCCESS:STATUS_NO_SUCH_DEVICE;
}
static NTSTATUS ShPassComplete(PDEVICE_OBJECT Device,PIRP Irp,void *Context) {
    MTK_SPM_HOST *H=Context;(void)Device;
    if(Irp->PendingReturned)IoMarkIrpPending(Irp);
    IoReleaseRemoveLock(&H->RemoveLock,Irp);return STATUS_CONTINUE_COMPLETION;
}
static BOOLEAN ShScpAwakeName(PCUNICODE_STRING Name)
{
    static const UNICODE_STRING Path=RTL_CONSTANT_STRING(L"\\" MTK_SCP_AWAKE_REFERENCE);
    static const UNICODE_STRING Reference=RTL_CONSTANT_STRING(MTK_SCP_AWAKE_REFERENCE);
    return Name->Buffer && (RtlEqualUnicodeString(Name,&Path,TRUE) ||
                            RtlEqualUnicodeString(Name,&Reference,TRUE));
}

static NTSTATUS ShCompleteLocked(MTK_SPM_HOST *H,PIRP Irp,NTSTATUS Status,ULONG_PTR Info)
{
    Irp->IoStatus.Status=Status;
    Irp->IoStatus.Information=Info;
    IoReleaseRemoveLock(&H->RemoveLock,Irp);
    IoCompleteRequest(Irp,IO_NO_INCREMENT);
    return Status;
}

NTSTATUS MtkSpmHostDispatch(PDEVICE_OBJECT Device,PIRP Irp) {
    MTK_SPM_HOST *H=ShHost(Device);NTSTATUS S=STATUS_INVALID_PARAMETER;
    if(!Irp)return S;
    if(!H){Irp->IoStatus.Status=S;IoCompleteRequest(Irp,IO_NO_INCREMENT);return S;}
    PIO_STACK_LOCATION Stack=IoGetCurrentIrpStackLocation(Irp);
    if(!Stack || Irp->CurrentLocation<=1 || Irp->CurrentLocation>Irp->StackCount ||
       (Stack->MajorFunction==IRP_MJ_PNP && (KeGetCurrentIrql()!=PASSIVE_LEVEL || Irp->RequestorMode!=KernelMode))) {
        Irp->IoStatus.Status=S;IoCompleteRequest(Irp,IO_NO_INCREMENT);return S;
    }
    S=IoAcquireRemoveLock(&H->RemoveLock,Irp);
    if(S!=STATUS_SUCCESS){Irp->IoStatus.Status=S;IoCompleteRequest(Irp,IO_NO_INCREMENT);return S;}
    if(Stack->MajorFunction==IRP_MJ_PNP) {
        UCHAR Minor=Stack->MinorFunction;
        if(Minor==IRP_MN_QUERY_INTERFACE) {
            const GUID *Guid=Stack->Parameters.QueryInterface.InterfaceType;
            BOOLEAN Conn=Guid && RtlEqualMemory(Guid,&GUID_MTK_CONN_POWER_INTERFACE_V1,sizeof(*Guid));
            BOOLEAN Mfg=Guid && (RtlEqualMemory(Guid,&GUID_MTK_MFG_POWER_INTERFACE_V1,sizeof(*Guid)) ||
                RtlEqualMemory(Guid,&GUID_MTK_MFG_POWER_INTERFACE_V2,sizeof(*Guid)));
            BOOLEAN Cam=Guid && (RtlEqualMemory(Guid,&GUID_MTK_CAM_POWER_INTERFACE_V1,sizeof(*Guid)) ||
                RtlEqualMemory(Guid,&GUID_MTK_CAM_POWER_INTERFACE_V2,sizeof(*Guid)));
            BOOLEAN Vcodec=Guid && RtlEqualMemory(Guid,&GUID_MTK_VCODEC_POWER_INTERFACE_V1,sizeof(*Guid));
            BOOLEAN Md=Guid && RtlEqualMemory(Guid,&GUID_MTK_MD_POWER_INTERFACE_V1,sizeof(*Guid));
            BOOLEAN Pmic=Guid && RtlEqualMemory(Guid,&GUID_MTK_PMIC_INTERFACE_V1,sizeof(*Guid));
            if(!Conn && !Mfg && !Cam && !Vcodec && !Md && !Pmic)goto Forward;
            S=Pmic?ShQueryPmic(H,Stack):
                ShQueryPower(H,Stack,Md?ShMdLease:Vcodec?ShVcodecLease:Cam?ShCamLease:Mfg?ShMfgLease:ShConnLease);
            Irp->IoStatus.Status=S;Irp->IoStatus.Information=0;
        } else if(Minor>IRP_MN_CANCEL_STOP_DEVICE && Minor!=IRP_MN_SURPRISE_REMOVAL) {
            /* Not a function driver's request (plug-and-play-minor-irps.md):
               pass it on untouched. The target notification of every client
               starts with one, TargetDeviceRelation. */
            goto Forward;
        } else {
            if(Minor==IRP_MN_SURPRISE_REMOVAL || Minor==IRP_MN_REMOVE_DEVICE)InterlockedExchange(&H->Removing,1);
            S=ShPnp(H,Irp);
        }
        if(Minor==IRP_MN_REMOVE_DEVICE) {
            IoReleaseRemoveLockAndWait(&H->RemoveLock,Irp);
            IoDetachDevice(H->Lower);H->Lower=0;
            InterlockedExchange(&H->RemoveDone,1);ShRequestReap(H);
            /* The reaper can delete Device now; no host field is read below. */
        } else IoReleaseRemoveLock(&H->RemoveLock,Irp);
        IoCompleteRequest(Irp,IO_NO_INCREMENT);return S;
    }
    PFILE_OBJECT File=Stack->FileObject;
    BOOLEAN AwakeFile=File && File->FsContext==&H->ScpAwakeLink;
    if (AwakeFile && (Stack->MajorFunction==IRP_MJ_CLEANUP || Stack->MajorFunction==IRP_MJ_CLOSE)) {
        /* The FDO opened this file. Its cleanup must drain the awake vote
         * without sending cleanup for a file the ACPI PDO never opened. */
        (void)MtkSpmScpAwake(&H->Spm,File,MtkScpAwakeCleanup);
        if (Stack->MajorFunction==IRP_MJ_CLOSE) File->FsContext=NULL;
        return ShCompleteLocked(H,Irp,STATUS_SUCCESS,0);
    }
    if(InterlockedCompareExchange(&H->Removing,0,0)) {
        S=STATUS_DEVICE_REMOVED;
        if(Stack->MajorFunction==IRP_MJ_POWER)PoStartNextPowerIrp(Irp);
        IoReleaseRemoveLock(&H->RemoveLock,Irp);
        Irp->IoStatus.Status=S;IoCompleteRequest(Irp,IO_NO_INCREMENT);return S;
    }
    /* FILE_DEVICE_SECURE_OPEN and the device ACL apply to this namespace.
     * The named endpoint belongs to MtkSpm, while other opens still go down
     * the original ACPI stack. No new access is granted to the old links. */
    if (Stack->MajorFunction==IRP_MJ_CREATE && File && ShScpAwakeName(&File->FileName)) {
        if (!InterlockedCompareExchange(&H->Published,0,0))
            return ShCompleteLocked(H,Irp,STATUS_DEVICE_NOT_READY,0);
        if (File->FsContext)
            return ShCompleteLocked(H,Irp,STATUS_INVALID_PARAMETER,0);
        File->FsContext=&H->ScpAwakeLink;
        return ShCompleteLocked(H,Irp,STATUS_SUCCESS,FILE_OPENED);
    }
    if (Stack->MajorFunction==IRP_MJ_DEVICE_CONTROL) {
        const ULONG Code=Stack->Parameters.DeviceIoControl.IoControlCode;
        if (Code==IOCTL_MTK_SCP_AWAKE_ACQUIRE || Code==IOCTL_MTK_SCP_AWAKE_RELEASE) {
            if (!AwakeFile) {
                S=STATUS_ACCESS_DENIED;
            } else if (KeGetCurrentIrql()!=PASSIVE_LEVEL ||
                       Stack->Parameters.DeviceIoControl.InputBufferLength ||
                       Stack->Parameters.DeviceIoControl.OutputBufferLength) {
                S=STATUS_INVALID_PARAMETER;
            } else if (!InterlockedCompareExchange(&H->Published,0,0)) {
                S=STATUS_DEVICE_NOT_READY;
            } else {
                S=MtkSpmScpAwake(&H->Spm,File,
                    Code==IOCTL_MTK_SCP_AWAKE_ACQUIRE ? MtkScpAwakeAcquire : MtkScpAwakeRelease);
            }
            return ShCompleteLocked(H,Irp,S,0);
        }
    }
    if (AwakeFile) return ShCompleteLocked(H,Irp,STATUS_INVALID_DEVICE_REQUEST,0);
    if(Stack->MajorFunction==IRP_MJ_POWER && Stack->MinorFunction==IRP_MN_SET_POWER) {
        if(Stack->Parameters.Power.Type==DevicePowerState) {
            S=ShPower(H,Irp);Irp->IoStatus.Status=S;
            PoStartNextPowerIrp(Irp);
            IoReleaseRemoveLock(&H->RemoveLock,Irp);IoCompleteRequest(Irp,IO_NO_INCREMENT);return S;
        }
        if(Stack->Parameters.Power.Type==SystemPowerState) {
            return ShSystemPower(H,Irp);
        }
    }
Forward:
    IoCopyCurrentIrpStackLocationToNext(Irp);
    if(Stack->MajorFunction==IRP_MJ_POWER) {
        IoSetCompletionRoutine(Irp,ShPowerPassComplete,H,TRUE,TRUE,TRUE);
        return PoCallDriver(H->Lower,Irp);
    }
    IoSetCompletionRoutine(Irp,ShPassComplete,H,TRUE,TRUE,TRUE);
    return IoCallDriver(H->Lower,Irp);
}
NTSTATUS MtkSpmHostAddDevice(PDRIVER_OBJECT Object,PDEVICE_OBJECT Pdo) {
    T70_TRACE_ENTRY();
    if(KeGetCurrentIrql()!=PASSIVE_LEVEL || !Object || !Pdo)return (NTSTATUS)T70_TRACE_RESULT(STATUS_INVALID_PARAMETER);
    NTSTATUS S=ShHardwareId(Pdo);
    if(S!=STATUS_SUCCESS)return (NTSTATUS)T70_TRACE_RESULT(S);
    PDEVICE_OBJECT Device=0;
    S=IoCreateDevice(Object,sizeof(MTK_SPM_HOST),0,Pdo->DeviceType,FILE_DEVICE_SECURE_OPEN,FALSE,&Device);
    if(S!=STATUS_SUCCESS)return (NTSTATUS)T70_TRACE_RESULT(ShExact(S));
    MTK_SPM_HOST *H=Device->DeviceExtension;RtlZeroMemory(H,sizeof(*H));
    H->Signature=SH_SIGNATURE;H->Device=Device;H->Pdo=Pdo;ObReferenceObject(Pdo);
    IoInitializeRemoveLock(&H->RemoveLock,SH_TAG,0,0);
    H->Reap=IoAllocateWorkItem(Device);
    if(!H->Reap){S=STATUS_INSUFFICIENT_RESOURCES;goto Fail;}
    {
        MTK_SPM_LIFETIME Life={H,ShReference,ShDereference};
        S=MtkSpmInitialize(&H->Spm,&Life);
    }
    if(S!=STATUS_SUCCESS)goto Fail;
    H->SpmInitialized=1;
    S=IoRegisterDeviceInterface(Pdo,&GUID_DEVINTERFACE_MTK_CONN_POWER,0,&H->ConnLink);
    if(NT_SUCCESS(S))S=IoRegisterDeviceInterface(Pdo,&GUID_DEVINTERFACE_MTK_MFG_POWER,0,&H->MfgLink);
    if(NT_SUCCESS(S))S=IoRegisterDeviceInterface(Pdo,&GUID_DEVINTERFACE_MTK_CAM_POWER,0,&H->CamLink);
    if(NT_SUCCESS(S))S=IoRegisterDeviceInterface(Pdo,&GUID_DEVINTERFACE_MTK_VCODEC_POWER,0,&H->VcodecLink);
    if(NT_SUCCESS(S))S=IoRegisterDeviceInterface(Pdo,&GUID_DEVINTERFACE_MTK_MD_POWER,0,&H->MdLink);
    if(NT_SUCCESS(S)) {
        UNICODE_STRING Reference=RTL_CONSTANT_STRING(MTK_SCP_AWAKE_REFERENCE);
        S=IoRegisterDeviceInterface(Pdo,&GUID_DEVINTERFACE_MTK_SCP_AWAKE,&Reference,&H->ScpAwakeLink);
    }
    if(NT_SUCCESS(S))S=STATUS_SUCCESS;
    if(S!=STATUS_SUCCESS)goto Fail;
    S=ShExact(IoAttachDeviceToDeviceStackSafe(Device,Pdo,&H->Lower));if(S!=STATUS_SUCCESS)goto Fail;
    Device->Flags|=H->Lower->Flags&(DO_BUFFERED_IO|DO_DIRECT_IO|DO_POWER_PAGABLE|DO_POWER_INRUSH);
    if(Device->AlignmentRequirement<H->Lower->AlignmentRequirement)Device->AlignmentRequirement=H->Lower->AlignmentRequirement;
    Device->Flags&=~DO_POWER_INRUSH;Device->Flags|=DO_POWER_PAGABLE;
    Device->Flags&=~DO_DEVICE_INITIALIZING;return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
Fail:
    H->CleanupStatus=ShCleanup(H);
    if(H->CleanupStatus!=STATUS_SUCCESS){H->Quarantined=1;InterlockedExchange(&H->Removing,1);return (NTSTATUS)T70_TRACE_RESULT(S);}
    if(H->Reap)IoFreeWorkItem(H->Reap);
    ShFreeLinks(H);
    H->Signature=0;ObDereferenceObject(Pdo);IoDeleteDevice(Device);return (NTSTATUS)T70_TRACE_RESULT(S);
}
static void ShUnload(PDRIVER_OBJECT Object) {
    T70_TRACE_ENTRY(); (void)Object; /* Device removal owns all storage. */    T70_TRACE_DONE();
}
NTSTATUS MtkSpmHostDriverEntry(PDRIVER_OBJECT Object,PUNICODE_STRING Path) {
    T70_TRACE_ENTRY();
    (void)Path;
    if(KeGetCurrentIrql()!=PASSIVE_LEVEL || !Object || !Object->DriverExtension || Object->DeviceObject)
        return (NTSTATUS)T70_TRACE_RESULT(STATUS_INVALID_PARAMETER);
    for(ULONG I=0;I<=IRP_MJ_MAXIMUM_FUNCTION;I++)Object->MajorFunction[I]=MtkSpmHostDispatch;
    Object->DriverExtension->AddDevice=MtkSpmHostAddDevice;Object->DriverUnload=ShUnload;
    return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

#undef T70_TRACE_DRIVER
