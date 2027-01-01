/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Actual SoC power provider, WDM host, CONN power interface, MFG power lease,
   CAM power lease and the real stock CONN bring-up core. Only Windows objects, the I/O
   manager, the PRM PMIC executor and MMIO are fixtures; no installed driver. */
#include <ntddk.h>
__declspec(dllexport) volatile ULONG MtkSpmAssertionCount;
static ULONG Checks,Failure;
#define CHECK(Expression) do { ++MtkSpmAssertionCount;++Checks; \
    if(!(Expression) && !Failure)Failure=__LINE__; } while(0)

static KIRQL MockIrql;
static void MockMutexInit(PRKMUTEX,ULONG);
static LONG MockMutexRelease(PRKMUTEX,BOOLEAN);
static NTSTATUS MockWait(void *,KWAIT_REASON,KPROCESSOR_MODE,BOOLEAN,PLARGE_INTEGER);
static PKTHREAD MockThreadNow(void);
static void *MockMap(PHYSICAL_ADDRESS,SIZE_T,ULONG);
static void MockUnmap(void *,SIZE_T);
static ULONG MockRead(volatile ULONG *);
static void MockWrite(volatile ULONG *,ULONG);
static NTSTATUS MockCreate(PDRIVER_OBJECT,ULONG,PUNICODE_STRING,DEVICE_TYPE,ULONG,BOOLEAN,PDEVICE_OBJECT *);
static NTSTATUS MockProperty(PDEVICE_OBJECT,DEVICE_REGISTRY_PROPERTY,ULONG,void *,PULONG);
static BOOLEAN MockEqual(PCUNICODE_STRING,PCUNICODE_STRING,BOOLEAN);
static void MockDelete(PDEVICE_OBJECT);
static NTSTATUS MockAttach(PDEVICE_OBJECT,PDEVICE_OBJECT,PDEVICE_OBJECT *);
static void MockDetach(PDEVICE_OBJECT);
static PIO_WORKITEM MockAllocateWork(PDEVICE_OBJECT);
static void MockFreeWork(PIO_WORKITEM);
static void MockQueueWork(PIO_WORKITEM,PIO_WORKITEM_ROUTINE,WORK_QUEUE_TYPE,void *);
static void MockLockInit(PIO_REMOVE_LOCK,ULONG,ULONG,ULONG);
static NTSTATUS MockLockAcquire(PIO_REMOVE_LOCK,void *);
static void MockLockRelease(PIO_REMOVE_LOCK,void *);
static void MockLockWait(PIO_REMOVE_LOCK,void *);
static LONG_PTR MockObjectReference(void *);
static LONG_PTR MockObjectDereference(void *);
static NTSTATUS MockCall(PDEVICE_OBJECT,PIRP);
static NTSTATUS MockPower(PDEVICE_OBJECT,PIRP);
static POWER_STATE MockSetPower(PDEVICE_OBJECT,POWER_STATE_TYPE,POWER_STATE);
static void MockStartNextPower(PIRP);
static NTSTATUS MockRequestPowerIrp(PDEVICE_OBJECT,UCHAR,POWER_STATE,PREQUEST_POWER_COMPLETE,PVOID,PIRP *);
static void MockComplete(PIRP,CCHAR);
static void MockEvent(PRKEVENT,EVENT_TYPE,BOOLEAN);
static LONG MockSetEvent(PRKEVENT,KPRIORITY,BOOLEAN);
static NTSTATUS MockDelay(KPROCESSOR_MODE,BOOLEAN,PLARGE_INTEGER);
static ULONGLONG MockInterruptTime(PULONGLONG);
static void MockStall(ULONG);
static NTSTATUS MockRegister(PDEVICE_OBJECT,const GUID *,PUNICODE_STRING,PUNICODE_STRING);
static NTSTATUS MockSetInterface(PUNICODE_STRING,BOOLEAN);
static void MockFreeUnicode(PUNICODE_STRING);
#undef KeGetCurrentIrql
#define KeGetCurrentIrql() MockIrql
#define KeInitializeMutex MockMutexInit
#define KeReleaseMutex MockMutexRelease
#define KeWaitForSingleObject MockWait
#undef KeGetCurrentThread
#define KeGetCurrentThread MockThreadNow
#define MmMapIoSpaceEx MockMap
#define MmUnmapIoSpace MockUnmap
#undef READ_REGISTER_ULONG
#define READ_REGISTER_ULONG MockRead
#undef WRITE_REGISTER_ULONG
#define WRITE_REGISTER_ULONG MockWrite
#define IoCreateDevice MockCreate
#define IoGetDeviceProperty MockProperty
#define RtlEqualUnicodeString MockEqual
#define IoDeleteDevice MockDelete
#define IoAttachDeviceToDeviceStackSafe MockAttach
#define IoDetachDevice MockDetach
#define IoAllocateWorkItem MockAllocateWork
#define IoFreeWorkItem MockFreeWork
#define IoQueueWorkItem MockQueueWork
#define IoRegisterDeviceInterface MockRegister
#define IoSetDeviceInterfaceState MockSetInterface
#define RtlFreeUnicodeString MockFreeUnicode
#undef IoInitializeRemoveLock
#define IoInitializeRemoveLock MockLockInit
#undef IoAcquireRemoveLock
#define IoAcquireRemoveLock MockLockAcquire
#undef IoReleaseRemoveLock
#define IoReleaseRemoveLock MockLockRelease
#undef IoReleaseRemoveLockAndWait
#define IoReleaseRemoveLockAndWait MockLockWait
#undef ObReferenceObject
#define ObReferenceObject MockObjectReference
#undef ObDereferenceObject
#define ObDereferenceObject MockObjectDereference
#undef IoCallDriver
#define IoCallDriver MockCall
#define PoCallDriver MockPower
#define PoSetPowerState MockSetPower
#define PoStartNextPowerIrp MockStartNextPower
#define PoRequestPowerIrp MockRequestPowerIrp
#undef IoCompleteRequest
#define IoCompleteRequest MockComplete
#define KeInitializeEvent MockEvent
#define KeSetEvent MockSetEvent
#define KeDelayExecutionThread MockDelay
#define KeQueryInterruptTimePrecise MockInterruptTime
#define KeStallExecutionProcessor MockStall
static ULONG DiagData[4],DiagIndex;
static BOOLEAN DiagFail;
static NTSTATUS MockDiagOpen(PDEVICE_OBJECT Device,ULONG Type,ACCESS_MASK Access,PHANDLE Key) {
    CHECK(Device && Type==PLUGPLAY_REGKEY_DEVICE && Access==KEY_SET_VALUE && MockIrql==PASSIVE_LEVEL);
    DiagIndex=0;*Key=(HANDLE)DiagData;
    return STATUS_SUCCESS;
}
static NTSTATUS MockDiagSet(HANDLE Key,PUNICODE_STRING Name,ULONG Title,ULONG Type,PVOID Value,ULONG Size) {
    CHECK(Key==(HANDLE)DiagData && Name && !Title && Type==REG_DWORD && Size==sizeof(ULONG) && DiagIndex<4);
    if(!DiagFail && DiagIndex<4)DiagData[DiagIndex++]=*(ULONG *)Value;
    return DiagFail?STATUS_ACCESS_DENIED:STATUS_SUCCESS;
}
static NTSTATUS MockDiagClose(HANDLE Key) {CHECK(Key==(HANDLE)DiagData);return STATUS_SUCCESS;}
static ULONG MockDbgPrint(ULONG Component,ULONG Level,PCSTR Format,...) {
    CHECK(Component==DPFLTR_IHVDRIVER_ID && Format && Level<=DPFLTR_INFO_LEVEL);
    return 0;
}
#define IoOpenDeviceRegistryKey MockDiagOpen
#define ZwSetValueKey MockDiagSet
#define ZwClose MockDiagClose
#define DbgPrintEx MockDbgPrint
static ULONGLONG TestMdDirectBaseValue;
static ULONG TestMdDirectBaseCalls;
ULONGLONG MtkSpmMdDirectBase(void) {
    ++TestMdDirectBaseCalls;
    return TestMdDirectBaseValue;
}
#include "Spm.c"
#include "Host.c"
#include "../../Silicon/MediaTek/MediaTekPkg/Library/MtkStpCoreLib/MtkConnPower.c"

static unsigned ServiceCalls;
static NTSTATUS OwnerDrainStatus=STATUS_SUCCESS;
NTSTATUS MtkPrmDrain(void) { return OwnerDrainStatus; }
MALI_RESULT MtkPmicDispatch(MTK_PMIC_REQUEST *Request) {
    CHECK(Request && Request->Operation==MtkPmicQueryKey);
    ++ServiceCalls;
    return MaliOk;
}
MALI_RESULT MtkPmicServiceExecute(MTK_PMIC_REQUEST *Request) {
    if(Request->Operation==MtkPmicRead16)
        return MtkSpmPmicPrmRead16(Request->Data.Read.Address,Request->Data.Read.Value);
    if(Request->Operation==MtkPmicWrite16)
        return MtkSpmPmicPrmWrite16(Request->Data.Write.Address,Request->Data.Write.Value);
    return MtkPmicDispatch(Request);
}

/* Shared PRM PMIC executor fixture: the exact register/masking behavior is
   covered by the moved PmicPrmTests; here the routed call and the full
   MALI_RESULT status mapping are under test. */
static uint16_t PmicRegs[0x2000/2];
static ULONG PmicReads,PmicWrites;
static MALI_RESULT PmicForce=MaliOk;
static ULONG PmicMask(uint32_t Address) {
    return Address==0x1526 || Address==0x1bf4?0x7f:0;
}
MALI_RESULT MtkSpmPmicPrmRead16(uint32_t Address,uint16_t *Value) {
    if(PmicForce!=MaliOk)return PmicForce;
    if(!Value || Address>UINT16_MAX || (Address&1))return MaliInvalid;
    if(!PmicMask(Address))return MaliUnsupported;
    ++PmicReads;*Value=PmicRegs[Address/2];return MaliOk;
}
MALI_RESULT MtkSpmPmicPrmWrite16(uint32_t Address,uint16_t Value) {
    if(PmicForce!=MaliOk)return PmicForce;
    if(Address>UINT16_MAX || (Address&1))return MaliInvalid;
    ULONG Mask=PmicMask(Address);
    if(!Mask)return MaliUnsupported;
    if((PmicRegs[Address/2]^Value)&~Mask)return MaliInvalid;
    ++PmicWrites;PmicRegs[Address/2]=Value;return MaliOk;
}

static DRIVER_OBJECT Driver;
static DRIVER_EXTENSION Extension;
static DEVICE_OBJECT Device,Pdo,Lower;
static MTK_SPM_HOST *Store;
static unsigned Created,Deleted,Attached,Detached,WorkAllocated,WorkFreed,WorkQueued,WorkRunning;
static unsigned DeviceRefs,PdoRefs,LockCount,LockRemoved,LockDrained,Completed,PowerCalls;
static unsigned FailCreate,FailWork,FailAttach,IdKind,RegistrationCount,RegisterFailAt;
static unsigned EnableCount,EnableFailAt,Enabled[6],Registered[6],Freed;
static ULONG AwakeCommand,AwakeWrites,AwakeClears,AwakeStuck;
static unsigned MapCalls,UnmapCalls,MapFail,MapMask,HardwareReads,HardwareWrites;
static NTSTATUS LowerSawStatus;static ULONG LowerSawMap;
static unsigned LowerCalls,LowerPending,LowerOutstanding,InlineWork,ConnModel,BtifGateStuck;
static unsigned MdModel,MdAckStuck,MdResetPulses;
static ULONGLONG MockTime;
static BOOLEAN ColdAckStuck,SwitchStuck;
static ULONG ColdProtectWrites[3],ColdProtectCount;
static ULONG MockThread=1;
static NTSTATUS LowerResult;
static PIRP LockTags[16],OutstandingIrp;
static PIO_WORKITEM_ROUTINE QueuedRoutine;
static void *QueuedContext;
static PKEVENT CurrentEvent;
static unsigned char WorkStorage;
static ULONG Regs[MTK_SPM_REGIONS][1024];
static IRP PnpIrp,PassIrp;
static IO_STACK_LOCATION PnpStacks[2],PassStacks[2];
#define SPM_LIST_BYTES (FIELD_OFFSET(CM_RESOURCE_LIST,List)+FIELD_OFFSET(CM_FULL_RESOURCE_DESCRIPTOR,PartialResourceList)+FIELD_OFFSET(CM_PARTIAL_RESOURCE_LIST,PartialDescriptors)+(MTK_SPM_REGIONS+2)*sizeof(CM_PARTIAL_RESOURCE_DESCRIPTOR))
#define SPM_MAP_ALL ((1u<<MTK_SPM_REQUIRED_REGIONS)-1u)
#define VCODEC_GCE_GATE_MASK ((1u<<8)|(1u<<27))
static ULONG DvfsStalls,DvfsSettles,DvfsStuckSelector;
static ULONG GceSetStuck,GceClearStuck,GceReadFailAt,GceReadCount;
static union {CM_RESOURCE_LIST List;UCHAR Bytes[SPM_LIST_BYTES];} RawList,TranslatedList;

static PKTHREAD MockThreadNow(void) {return (PKTHREAD)(uintptr_t)(0x7000u+MockThread*0x100u);}
static void MockMutexInit(PRKMUTEX Mutex,ULONG Level) {
    CHECK(Mutex && !Level);RtlZeroMemory(Mutex,sizeof(*Mutex));Mutex->Header.SignalState=1;
}
static unsigned PnpWaits;
static NTSTATUS MockWait(void *Object,KWAIT_REASON Reason,KPROCESSOR_MODE Mode,BOOLEAN Alert,PLARGE_INTEGER Timeout) {
    CHECK(Reason==Executive && Mode==KernelMode && !Alert && !Timeout);
    if(Store && (Object==&Store->Spm.Mutex || Object==&Store->Spm.PmicMutex)) {
        PRKMUTEX Mutex=Object;
        CHECK(Mutex->Header.SignalState==1 || Mutex->OwnerThread==MockThreadNow());
        --Mutex->Header.SignalState;Mutex->OwnerThread=MockThreadNow();return STATUS_SUCCESS;
    }
    if(Store && Object==&Store->PnpIdle) { /* a synchronization event: the wait takes it */
        if(!Store->PnpIdle.Header.SignalState)++PnpWaits;
        Store->PnpIdle.Header.SignalState=0;return STATUS_SUCCESS;
    }
    CHECK(Object==CurrentEvent);
    if(LowerOutstanding) {
        LowerOutstanding=0;PIRP Irp=OutstandingIrp;OutstandingIrp=0;
        PIO_STACK_LOCATION Stack=IoGetCurrentIrpStackLocation(Irp);
        Irp->PendingReturned=TRUE;
        CHECK(Stack->CompletionRoutine(&Device,Irp,Stack->Context)==STATUS_MORE_PROCESSING_REQUIRED);
    }
    CHECK(CurrentEvent->Header.SignalState==1);return STATUS_SUCCESS;
}
static LONG MockMutexRelease(PRKMUTEX Mutex,BOOLEAN Wait) {
    CHECK(Store && (Mutex==&Store->Spm.Mutex || Mutex==&Store->Spm.PmicMutex) &&
          !Wait && Mutex->OwnerThread==MockThreadNow() && Mutex->Header.SignalState<1);
    LONG Previous=Mutex->Header.SignalState++;
    if(Mutex->Header.SignalState==1)Mutex->OwnerThread=0;return Previous;
}
static void MockEvent(PRKEVENT Event,EVENT_TYPE Type,BOOLEAN State) {
    if(Type==SynchronizationEvent) { CHECK(State);Event->Header.SignalState=1;return; }
    CHECK(Type==NotificationEvent && !State);CurrentEvent=Event;Event->Header.SignalState=0;
}
static LONG MockSetEvent(PRKEVENT Event,KPRIORITY Increment,BOOLEAN Wait) {
    CHECK((Event==CurrentEvent || (Store && Event==&Store->PnpIdle && !Event->Header.SignalState)) && !Increment && !Wait);LONG Old=Event->Header.SignalState;
    Event->Header.SignalState=1;return Old;
}
static ULONGLONG MockInterruptTime(PULONGLONG Stamp) {
    CHECK(Stamp!=NULL);
    *Stamp=0;
    return MockTime;
}
static NTSTATUS MockDelay(KPROCESSOR_MODE Mode,BOOLEAN Alert,PLARGE_INTEGER Timeout) {
    CHECK(Mode==KernelMode && !Alert && Timeout && Timeout->QuadPart==-10000 && Store);
    CHECK(((ConnModel && (ColdAckStuck || SwitchStuck)) || (AwakeCommand && AwakeStuck)) &&
               Store->Spm.Mutex.OwnerThread==MockThreadNow());
    MockTime+=10000;
    return STATUS_SUCCESS;
}
static ULONG HopWaitUs;
static void MockStall(ULONG Microseconds) {
    if(Microseconds==10 && Store && Store->Spm.Mutex.OwnerThread==MockThreadNow() &&
       (Regs[3][SPM_FHCTL_HP_EN/4]&(1u<<SPM_MFG_HOPPER_MFGPLL))) {
        HopWaitUs+=Microseconds;
        return;
    }
    CHECK(Microseconds==1 && Store && Store->Spm.Mutex.OwnerThread==MockThreadNow());
    ++DvfsStalls;
    if(DvfsSettles && --DvfsSettles==0) {
        ULONG *D=Regs[MTK_SPM_DVFSRC_REGION];
        ULONG Selector=SpmVcoreSelector(D[MTK_DVFSRC_SW_REQ/4]);
        /* At the lowest DRAM OPP, bits 20 through 17 select Vcore 0 through 3. */
        D[MTK_DVFSRC_LEVEL/4]=1u<<(20-Selector);
        D[MTK_DVFSRC_TARGET/4]=0;
    }
}
static void *MockMap(PHYSICAL_ADDRESS Address,SIZE_T Bytes,ULONG Protect) {
    CHECK(Bytes==4096 && Protect==(PAGE_READWRITE|PAGE_NOCACHE));
    ++MapCalls;if(MapCalls==MapFail)return 0;
    for(ULONG I=0;I<MTK_SPM_REGIONS;I++)if((uint64_t)Address.QuadPart==SpmBases[I]) {
        CHECK(!(MapMask&(1u<<I)));MapMask|=1u<<I;return Regs[I];
    }
    CHECK(0);return 0;
}
static void MockUnmap(void *Address,SIZE_T Bytes) {
    CHECK(Bytes==4096);
    for(ULONG I=0;I<MTK_SPM_REGIONS;I++)if(Address==Regs[I]) {
        CHECK(MapMask&(1u<<I));MapMask&=~(1u<<I);++UnmapCalls;return;
    }
    CHECK(0);
}
static ULONG MockRead(volatile ULONG *Address) {
    uintptr_t A=(uintptr_t)Address;
    for(ULONG I=0;I<MTK_SPM_REGIONS;I++)if(A>=(uintptr_t)Regs[I] && A<(uintptr_t)Regs[I]+4096) {
        ULONG Offset=(ULONG)(A-(uintptr_t)Regs[I]);
        CHECK(MapMask&(1u<<I));++HardwareReads;
        if(I==1 && Offset==0x90 && GceReadFailAt && ++GceReadCount==GceReadFailAt)return MAXULONG;
        return Regs[I][Offset/4];
    }
    CHECK(0);return 0;
}
/* Live CONN register model from the stock bring-up sequence. */
static void ConnModelWrite(ULONG Space,ULONG Offset,ULONG Value) {
    ULONG *R=Regs[Space];
    if(Space==0) {
        if(Offset==0){CHECK(Value==(0x0b160000|(R[0]&0xffff)|1u));R[0]=Value&0xffff;return;}
        CHECK(Offset==0x304 && !((R[0x304/4]^Value)&~0x1fu));
        R[0x304/4]=Value;
        /* Each switch has its own status (mtk-scpsys.c scpsys_power_on). */
        for(ULONG Switch=0;Switch<2;Switch++) {
            ULONG *Status=&R[(0x16c+Switch*4)/4];
            if(Value&(4u<<Switch))*Status|=2;else if(!SwitchStuck)*Status&=~2u;
        }
        return;
    }
    switch(Offset) {
    case 0x80:case 0x84:
        CHECK(Value==1u<<31);
        if(BtifGateStuck)break;
        if(Offset==0x80)R[0x90/4]|=Value;else R[0x90/4]&=~Value;
        break;
    case 0x0c0:case 0x0c4:
        CHECK(Value==1u<<28);
        if(Offset==0x0c0)R[0x0c8/4]|=Value;else R[0x0c8/4]&=~Value;
        break;
    case 0x2a0:case 0x2a4:
        CHECK(Value==0x42000 || Value==0x04000);
        if(Offset==0x2a0) {
            if(ColdProtectCount<RTL_NUMBER_OF(ColdProtectWrites))ColdProtectWrites[ColdProtectCount++]=Value;
            R[0x220/4]|=Value;
            if(!ColdAckStuck)R[0x228/4]|=Value;
        }
        else {R[0x220/4]&=~Value;R[0x228/4]&=~Value;}
        break;
    case 0x2a8:case 0x2ac:
        CHECK(Value==0x00400);
        if(Offset==0x2a8) {
            if(ColdProtectCount<RTL_NUMBER_OF(ColdProtectWrites))ColdProtectWrites[ColdProtectCount++]=Value;
            R[0x250/4]|=Value;
            if(!ColdAckStuck)R[0x258/4]|=Value;
        }
        else {R[0x250/4]&=~Value;R[0x258/4]&=~Value;}
        break;
    case 0x380:case 0x388:case 0x39c:
        CHECK(!((R[Offset/4]^Value)&~0xfffffu));R[Offset/4]=Value;break;
    case 0xc14:
        CHECK(!Value);R[Offset/4]=0;break;
    case 0x0f00:
        CHECK(!((R[Offset/4]^Value)&~0x00000800U));R[Offset/4]=Value;break;
    default:CHECK(0);break;
    }
}
/* Live MD1 register model from the stock modem power sequence: MTCMOS status
   follows PWR_ON, each bus-protection step and gate follows its set/clear
   alias. Writes it does not own fall to the CONN model, or fail. */
static int MdModelWrite(ULONG Space,ULONG Offset,ULONG Value) {
    ULONG *R=Regs[Space];
    if(Space==0)switch(Offset) {
    case 0x000:CHECK(Value==(0x0b160000|(R[0]&0xffff)|1u));R[0]=Value&0xffff;return 1;
    case 0x008:CHECK(!((R[2]^Value)&~0x00200000u));R[2]=Value;return 1;
    case 0x300:
        CHECK(!((R[0x300/4]^Value)&~0x5u));R[0x300/4]=Value;
        if(!MdAckStuck) {
            if(Value&4){R[0x16c/4]|=1;R[0x170/4]|=1;}
            else {R[0x16c/4]&=~1u;R[0x170/4]&=~1u;}
        }
        return 1;
    case 0x398:CHECK(!((R[0x398/4]^Value)&~0x3u));R[0x398/4]=Value;return 1;
    default:return 0;
    }
    if(Space==1)switch(Offset) {
    case 0x2a0:case 0x2a4:
        if(Value!=0x80)return 0;
        if(Offset==0x2a0){if(!MdAckStuck)R[0x228/4]|=Value;R[0x220/4]|=Value;}
        else {R[0x220/4]&=~Value;R[0x228/4]&=~Value;}
        return 1;
    case 0xb84:case 0xb88:
        CHECK(Value==0x8401);
        if(Offset==0xb84){R[0xb80/4]|=Value;R[0xb90/4]|=Value;}
        else {R[0xb80/4]&=~Value;R[0xb90/4]&=~Value;}
        return 1;
    case 0x088:case 0x08c:
        CHECK(Value && !(Value&~0x04803000u));
        if(Offset==0x088)R[0x094/4]|=Value;else R[0x094/4]&=~Value;
        return 1;
    case 0x0c0:case 0x0c4:
        if(!Value || (Value&~0x24000400u))return 0;
        if(Offset==0x0c0)R[0x0c8/4]|=Value;else R[0x0c8/4]&=~Value;
        return 1;
    case 0xc00:CHECK(!((R[0xc00/4]^Value)&~0x3000u));R[0xc00/4]=Value;return 1;
    case 0x140:case 0x144:CHECK(Value==1u<<6);R[Offset/4]=Value;++MdResetPulses;return 1;
    case 0x150:case 0x154:CHECK(Value==1u<<8 || Value==1u<<2);R[Offset/4]=Value;++MdResetPulses;return 1;
    default:return 0;
    }
    if(Space==2)switch(Offset) {
    case 0x000:CHECK(!((R[0]^Value)&~0x300u));R[0]=Value;return 1;
    case 0x008:CHECK(Value==1u<<24);R[2]=Value;return 1;
    case 0x0e4:case 0x0e8:
        CHECK(Value==0x80000000u);
        if(Offset==0x0e4)R[0xe0/4]|=Value;else R[0xe0/4]&=~Value;
        return 1;
    default:return 0;
    }
    return 0;
}
static void MockWrite(volatile ULONG *Address,ULONG Value) {
    uintptr_t A=(uintptr_t)Address;
    for(ULONG I=0;I<MTK_SPM_REGIONS;I++)if(A>=(uintptr_t)Regs[I] && A<(uintptr_t)Regs[I]+4096) {
        ULONG Offset=(ULONG)(A-(uintptr_t)Regs[I]);CHECK(MapMask&(1u<<I));++HardwareWrites;
        if (I==1 && Offset==SCP_AWAKE_REQUEST) {
            CHECK(!AwakeCommand && (Value==0xa1 || Value==0xa2) && Store->Spm.Mutex.OwnerThread==MockThreadNow());
            AwakeCommand=Value;
            ++AwakeWrites;
            Regs[I][Offset/4]=(AwakeStuck == (Value & 0x0f)) ? Value : SCP_AWAKE_SIGNATURE;
            return;
        }
        if (I==1 && Offset==SCP_AWAKE_CLEAR) {
            CHECK(AwakeCommand==Value);
            AwakeCommand=0;
            ++AwakeClears;
            return;
        }
        if(I==MTK_SPM_DVFSRC_REGION) {
            ULONG *D=Regs[I];
            ULONG Selector=SpmVcoreSelector(Value);
            CHECK(Offset==MTK_DVFSRC_SW_REQ && Selector<=3 &&
                  ((D[Offset/4]^Value)&~MTK_DVFSRC_VCORE_MASK)==0);
            D[Offset/4]=Value;
            D[MTK_DVFSRC_TARGET/4]=1;
            DvfsSettles=Selector==DvfsStuckSelector?0:2;
            return;
        }
        if(I==1 && (Offset==0x80 || Offset==0x84) && Value && !(Value&~VCODEC_GCE_GATE_MASK)) {
            if(Offset==0x80 && !GceSetStuck)Regs[I][0x90/4]|=Value;
            if(Offset==0x84 && !GceClearStuck)Regs[I][0x90/4]&=~Value;
            return;
        }
        if(MdModel && MdModelWrite(I,Offset,Value))return;
        if(ConnModel && I<2)ConnModelWrite(I,Offset,Value);
        else if(MdModel)CHECK(0);
        else Regs[I][Offset/4]=Value;
        return;
    }
    CHECK(0);
}
static NTSTATUS MockProperty(PDEVICE_OBJECT Target,DEVICE_REGISTRY_PROPERTY Property,ULONG Bytes,void *Out,PULONG Used) {
    CHECK(Target==&Pdo && Property==DevicePropertyHardwareID && Bytes==256 && Used);
    static const WCHAR Good[]=L"ACPI\\HANA679A\0";
    static const WCHAR Wrong[]=L"ACPI\\HANA678F\0";
    static const WCHAR Lower2[]=L"acpi\\hana679a\0";
    const WCHAR *Id=IdKind==1?Wrong:IdKind==2?Lower2:Good;
    *Used=sizeof(Good);RtlCopyMemory(Out,Id,sizeof(Good));
    if(IdKind==3)*Used=3;
    if(IdKind==4)((WCHAR*)Out)[sizeof(Good)/sizeof(WCHAR)-1]=L'X';
    if(IdKind==5)return STATUS_BUFFER_TOO_SMALL;
    return STATUS_SUCCESS;
}
static BOOLEAN MockEqual(PCUNICODE_STRING A,PCUNICODE_STRING B,BOOLEAN Insensitive) {
    CHECK(Insensitive && A && B);if(A->Length!=B->Length)return FALSE;
    for(ULONG I=0;I<A->Length/sizeof(WCHAR);I++) {
        WCHAR X=A->Buffer[I],Y=B->Buffer[I];
        if(X>=L'a' && X<=L'z')X-=32;if(Y>=L'a' && Y<=L'z')Y-=32;
        if(X!=Y)return FALSE;
    }
    return TRUE;
}
static NTSTATUS MockCreate(PDRIVER_OBJECT Object,ULONG Bytes,PUNICODE_STRING Name,DEVICE_TYPE Type,
    ULONG Characteristics,BOOLEAN Exclusive,PDEVICE_OBJECT *Out) {
    CHECK(Object==&Driver && Bytes==sizeof(MTK_SPM_HOST) && !Name && Type==Pdo.DeviceType &&
        Characteristics==FILE_DEVICE_SECURE_OPEN && !Exclusive && Out && !Created);
    if(FailCreate)return STATUS_INSUFFICIENT_RESOURCES;
    static MTK_SPM_HOST Storage;
    ++Created;Store=&Storage;Device.DeviceExtension=Store;Device.DriverObject=Object;
    Device.Flags=DO_DEVICE_INITIALIZING;Driver.DeviceObject=&Device;*Out=&Device;
    return STATUS_SUCCESS;
}
static void MockDelete(PDEVICE_OBJECT Target) {
    CHECK(Target==&Device && Created && !Deleted && Store && !Store->Signature);
    CHECK(!DeviceRefs && !PdoRefs && WorkAllocated==WorkFreed);
    CHECK(!Attached || (Detached && LockDrained && !LockCount));
    CHECK(!Store->InterfacePins && !Enabled[0] && !Enabled[1] && !Enabled[2] && !Enabled[3] && !Enabled[4] && !Enabled[5] && Freed==RegistrationCount);
    ++Deleted;Driver.DeviceObject=0;
}
static ULONG LinkIndex(PUNICODE_STRING Link) {
    PUNICODE_STRING Links[]={&Store->ConnLink,&Store->MfgLink,&Store->CamLink,
                            &Store->VcodecLink,&Store->MdLink,&Store->ScpAwakeLink};
    for (ULONG I=0; I<RTL_NUMBER_OF(Links); ++I) if (Link==Links[I]) return I;
    return RTL_NUMBER_OF(Links);
}
static NTSTATUS MockRegister(PDEVICE_OBJECT Target,const GUID *Class,PUNICODE_STRING Reference,PUNICODE_STRING Link) {
    static const GUID *const Classes[]={&GUID_DEVINTERFACE_MTK_CONN_POWER,&GUID_DEVINTERFACE_MTK_MFG_POWER,
        &GUID_DEVINTERFACE_MTK_CAM_POWER,&GUID_DEVINTERFACE_MTK_VCODEC_POWER,&GUID_DEVINTERFACE_MTK_MD_POWER,
        &GUID_DEVINTERFACE_MTK_SCP_AWAKE};
    static WCHAR Names[][24]={L"MT6789-ConnPower",L"MT6789-MfgPower",L"MT6789-CamPower",
        L"MT6789-VcodecPower",L"MT6789-MdPower",L"MT6789-ScpAwake"};
    const ULONG I=LinkIndex(Link);
    CHECK(Store && Target==&Pdo && Class && I<RTL_NUMBER_OF(Classes));
    if (I>=RTL_NUMBER_OF(Classes)) return STATUS_INVALID_PARAMETER;
    static const UNICODE_STRING AwakeReference=RTL_CONSTANT_STRING(MTK_SCP_AWAKE_REFERENCE);
    CHECK(I==5 ? Reference && RtlEqualUnicodeString(Reference,&AwakeReference,TRUE) : !Reference);
    CHECK(RtlEqualMemory(Classes[I],Class,sizeof(*Class)) && !Registered[I] && (!I || Registered[I-1]) && !Link->Buffer);
    if(RegistrationCount+1==RegisterFailAt)return STATUS_INSUFFICIENT_RESOURCES;
    ++RegistrationCount;Registered[I]=1;
    USHORT Length=0;
    while (Names[I][Length]) ++Length;
    Link->Buffer=Names[I];
    Link->Length=Length*sizeof(WCHAR);
    Link->MaximumLength=sizeof(Names[I]);
    return STATUS_SUCCESS;
}
static NTSTATUS MockSetInterface(PUNICODE_STRING Link,BOOLEAN Enable) {
    CHECK(Store && LinkIndex(Link)<6 && Link->Buffer);
    ULONG I=LinkIndex(Link);
    CHECK(Registered[I] && (Enable!=(BOOLEAN)Enabled[I]));
    if(Enable) {
        if(EnableCount+1==EnableFailAt){++EnableCount;return STATUS_INSUFFICIENT_RESOURCES;}
        ++EnableCount;Enabled[I]=1;return STATUS_SUCCESS;
    }
    Enabled[I]=0;return STATUS_SUCCESS;
}
static void MockFreeUnicode(PUNICODE_STRING Link) {
    CHECK(Store && LinkIndex(Link)<6 && Link->Buffer);
    CHECK(!Enabled[LinkIndex(Link)]);
    ++Freed;RtlZeroMemory(Link,sizeof(*Link));
}
static NTSTATUS MockAttach(PDEVICE_OBJECT Target,PDEVICE_OBJECT Bus,PDEVICE_OBJECT *Below) {
    CHECK(Target==&Device && Bus==&Pdo && Store && Below==&Store->Lower && Store->SpmInitialized);
    if(FailAttach)return STATUS_NO_SUCH_DEVICE;
    ++Attached;*Below=&Lower;Device.StackSize=2;return STATUS_SUCCESS;
}
static void MockDetach(PDEVICE_OBJECT Below) {
    CHECK(Below==&Lower && Attached && !Detached && LockDrained && !LockCount && Store->Spm.Removed);
    ++Detached;
}
static PIO_WORKITEM MockAllocateWork(PDEVICE_OBJECT Target) {
    CHECK(Target==&Device && Created && !WorkAllocated);if(FailWork)return 0;
    ++WorkAllocated;return (PIO_WORKITEM)&WorkStorage;
}
static void MockFreeWork(PIO_WORKITEM Work) {
    CHECK(Work==(PIO_WORKITEM)&WorkStorage && WorkAllocated && !WorkFreed && !WorkQueued);
    ++WorkFreed;
}
static void RunWork(void) {
    CHECK(WorkQueued);
    CHECK(QueuedRoutine);
    CHECK(!WorkRunning);
    CHECK(!Deleted);
    WorkQueued=0;WorkRunning=1;
    PIO_WORKITEM_ROUTINE Routine=QueuedRoutine;void *Context=QueuedContext;
    Routine(&Device,Context);WorkRunning=0;
}
static void MockQueueWork(PIO_WORKITEM Work,PIO_WORKITEM_ROUTINE Routine,WORK_QUEUE_TYPE Type,void *Context) {
    CHECK(Work==(PIO_WORKITEM)&WorkStorage && Type==DelayedWorkQueue && Context==Store && Routine==ShReap &&
        WorkAllocated && !WorkFreed && !WorkQueued && !Deleted && Store->RemoveDone);
    ++WorkQueued;QueuedRoutine=Routine;QueuedContext=Context;
    if(InlineWork)RunWork();
}
static void MockLockInit(PIO_REMOVE_LOCK Lock,ULONG Tag,ULONG Minutes,ULONG HighWater) {
    CHECK(Store && Lock==&Store->RemoveLock && Tag==SH_TAG && !Minutes && !HighWater && !LockCount);LockCount=1;
}
static NTSTATUS MockLockAcquire(PIO_REMOVE_LOCK Lock,void *Tag) {
    CHECK(Store && Lock==&Store->RemoveLock && Tag);if(LockRemoved)return STATUS_DELETE_PENDING;
    for(ULONG I=0;I<16;I++)if(!LockTags[I]){LockTags[I]=Tag;++LockCount;return STATUS_SUCCESS;}
    CHECK(0);return STATUS_INSUFFICIENT_RESOURCES;
}
static void MockLockRelease(PIO_REMOVE_LOCK Lock,void *Tag) {
    CHECK(Store && Lock==&Store->RemoveLock && Tag && LockCount>1);
    for(ULONG I=0;I<16;I++)if(LockTags[I]==Tag){LockTags[I]=0;--LockCount;return;}
    CHECK(0);
}
static void MockLockWait(PIO_REMOVE_LOCK Lock,void *Tag) {
    CHECK(Store && Lock==&Store->RemoveLock && Tag==&PnpIrp && !LockRemoved && !Detached);
    LockRemoved=1;
    CHECK(LockCount==2);MockLockRelease(Lock,Tag);CHECK(LockCount==1);LockCount=0;LockDrained=1;
}
static LONG_PTR MockObjectReference(void *Object) {
    CHECK(!Deleted);
    if(Object==&Device)return ++DeviceRefs;
    CHECK(Object==&Pdo);return ++PdoRefs;
}
static LONG_PTR MockObjectDereference(void *Object) {
    if(Object==&Device){CHECK(DeviceRefs);return --DeviceRefs;}
    CHECK(Object==&Pdo && PdoRefs);return --PdoRefs;
}
static NTSTATUS MockCall(PDEVICE_OBJECT Target,PIRP Irp) {
    CHECK(Target==&Lower && !Deleted && Attached && !Detached && !LowerOutstanding);
    ++LowerCalls;LowerSawStatus=Irp->IoStatus.Status;LowerSawMap=MapMask;
    IoSetNextIrpStackLocation(Irp);
    PIO_STACK_LOCATION Stack=IoGetCurrentIrpStackLocation(Irp);
    CHECK(Stack->CompletionRoutine);
    Irp->IoStatus.Status=LowerResult;
    if(Stack->Context==CurrentEvent) {
        /* Synchronous forward: the host drains this completion on its event. */
        if(LowerPending){LowerOutstanding=1;OutstandingIrp=Irp;return STATUS_PENDING;}
        Irp->PendingReturned=FALSE;
        CHECK(Stack->CompletionRoutine(&Device,Irp,Stack->Context)==STATUS_MORE_PROCESSING_REQUIRED);
        return LowerResult;
    }
    /* Pass-through or async wake completion: remove-lock release in the completion, then normal completion. */
    CHECK(Stack->Context==Store);
    Irp->PendingReturned=FALSE;
    NTSTATUS R=Stack->CompletionRoutine(&Device,Irp,Stack->Context);
    CHECK(R==STATUS_CONTINUE_COMPLETION || R==STATUS_MORE_PROCESSING_REQUIRED);
    return LowerResult;
}
static NTSTATUS MockPower(PDEVICE_OBJECT Target,PIRP Irp) {++PowerCalls;return MockCall(Target,Irp);}
static void MockComplete(PIRP Irp,CCHAR Increment) {CHECK(Irp && !Increment);++Completed;}
static void MockStartNextPower(PIRP Irp) {CHECK(Irp);}
static NTSTATUS MockRequestPowerIrp(PDEVICE_OBJECT Target,UCHAR Minor,POWER_STATE State,
                                    PREQUEST_POWER_COMPLETE Completion,PVOID Context,PIRP *Irp) {
    IRP DevIrp;IO_STACK_LOCATION DevStacks[2];IO_STATUS_BLOCK IoStatus={0};
    CHECK(Target==&Pdo && Minor==IRP_MN_SET_POWER && !Irp && Store);
    RtlZeroMemory(&DevIrp,sizeof(DevIrp));RtlZeroMemory(DevStacks,sizeof(DevStacks));
    DevIrp.Tail.Overlay.CurrentStackLocation=&DevStacks[1];DevIrp.CurrentLocation=2;DevIrp.StackCount=2;
    DevStacks[1].MajorFunction=IRP_MJ_POWER;DevStacks[1].MinorFunction=IRP_MN_SET_POWER;
    DevStacks[1].Parameters.Power.Type=DevicePowerState;DevStacks[1].Parameters.Power.State=State;
    IoStatus.Status=MtkSpmHostDispatch(&Device,&DevIrp);
    if(Completion)Completion(Target,Minor,State,Context,&IoStatus);
    return STATUS_PENDING;
}
static POWER_STATE MockSetPower(PDEVICE_OBJECT Target,POWER_STATE_TYPE Type,POWER_STATE State) {
    CHECK(Target==&Device && Store);
    if(Type==DevicePowerState) {
        CHECK((State.DeviceState==PowerDeviceD0 && !Store->Spm.Suspended) ||
              (State.DeviceState==PowerDeviceD3 && Store->Spm.Suspended));
    } else {
        CHECK(Type==SystemPowerState);
    }
    return State;
}

static CM_PARTIAL_RESOURCE_DESCRIPTOR *Entry(BOOLEAN Raw,ULONG I) {
    return &(Raw?&RawList:&TranslatedList)->List.List[0].PartialResourceList.PartialDescriptors[I];
}
static void BuildLists(ULONG Rotation,BOOLEAN Reverse) {
    RtlZeroMemory(&RawList,sizeof(RawList));RtlZeroMemory(&TranslatedList,sizeof(TranslatedList));
    RawList.List.Count=TranslatedList.List.Count=1;
    CM_PARTIAL_RESOURCE_LIST *A=&RawList.List.List[0].PartialResourceList,*B=&TranslatedList.List.List[0].PartialResourceList;
    A->Count=B->Count=MTK_SPM_REQUIRED_REGIONS;A->Version=B->Version=A->Revision=B->Revision=1;
    for(ULONG I=0;I<MTK_SPM_REQUIRED_REGIONS;I++) {
        ULONG Index=((Reverse?MTK_SPM_REQUIRED_REGIONS-1-I:I)+Rotation)%MTK_SPM_REQUIRED_REGIONS;
        CM_PARTIAL_RESOURCE_DESCRIPTOR *R=Entry(TRUE,I);R->Type=CmResourceTypeMemory;
        R->ShareDisposition=CmResourceShareDeviceExclusive;R->Flags=CM_RESOURCE_MEMORY_READ_WRITE;
        R->u.Memory.Start.QuadPart=SpmBases[Index];R->u.Memory.Length=4096;*Entry(FALSE,I)=*R;
    }
}
static void ResetAll(void) {
    TestMdDirectBaseValue=0;
    TestMdDirectBaseCalls=0;
    RtlZeroMemory(&Driver,sizeof(Driver));RtlZeroMemory(&Extension,sizeof(Extension));
    RtlZeroMemory(&Device,sizeof(Device));RtlZeroMemory(&Pdo,sizeof(Pdo));RtlZeroMemory(&Lower,sizeof(Lower));
    Driver.DriverExtension=&Extension;Pdo.DeviceType=FILE_DEVICE_CONTROLLER;
    Lower.Flags=DO_BUFFERED_IO|DO_POWER_PAGABLE;Lower.AlignmentRequirement=63;
    Store=0;Created=Deleted=Attached=Detached=WorkAllocated=WorkFreed=WorkQueued=WorkRunning=0;
    DeviceRefs=PdoRefs=LockCount=LockRemoved=LockDrained=Completed=PowerCalls=0;
    FailCreate=FailWork=FailAttach=IdKind=RegistrationCount=RegisterFailAt=0;
    EnableCount=EnableFailAt=Freed=0;
    AwakeCommand=AwakeWrites=AwakeClears=AwakeStuck=0;
    RtlZeroMemory(Enabled,sizeof(Enabled));RtlZeroMemory(Registered,sizeof(Registered));
    MapCalls=UnmapCalls=MapFail=MapMask=HardwareReads=HardwareWrites=0;
    LowerCalls=LowerPending=LowerOutstanding=InlineWork=ConnModel=BtifGateStuck=0;
    MdModel=MdAckStuck=MdResetPulses=0;
    MockTime=0;ColdAckStuck=SwitchStuck=FALSE;ColdProtectCount=0;
    DvfsStalls=DvfsSettles=0;DvfsStuckSelector=MAXULONG;
    GceSetStuck=GceClearStuck=GceReadFailAt=GceReadCount=0;
    MockThread=1;LowerResult=STATUS_SUCCESS;OutstandingIrp=0;
    RtlZeroMemory(LockTags,sizeof(LockTags));QueuedRoutine=0;QueuedContext=0;CurrentEvent=0;
    RtlZeroMemory(Regs,sizeof(Regs));RtlZeroMemory(PmicRegs,sizeof(PmicRegs));
    PmicReads=PmicWrites=0;PmicForce=MaliOk;OwnerDrainStatus=STATUS_SUCCESS;MockIrql=PASSIVE_LEVEL;
    BuildLists(0,FALSE);
    CHECK(MtkSpmHostDriverEntry(&Driver,0)==STATUS_SUCCESS && Extension.AddDevice==MtkSpmHostAddDevice);
}
static NTSTATUS Pnp(UCHAR Minor,BOOLEAN Pending,NTSTATUS Status) {
    RtlZeroMemory(&PnpIrp,sizeof(PnpIrp));RtlZeroMemory(PnpStacks,sizeof(PnpStacks));
    PnpIrp.Tail.Overlay.CurrentStackLocation=&PnpStacks[1];PnpIrp.CurrentLocation=2;PnpIrp.StackCount=2;
    PnpIrp.RequestorMode=KernelMode;PnpIrp.IoStatus.Status=STATUS_NOT_SUPPORTED;PnpIrp.IoStatus.Information=123;
    PnpStacks[1].MajorFunction=IRP_MJ_PNP;PnpStacks[1].MinorFunction=Minor;
    PnpStacks[1].Parameters.StartDevice.AllocatedResources=&RawList.List;
    PnpStacks[1].Parameters.StartDevice.AllocatedResourcesTranslated=&TranslatedList.List;
    LowerPending=Pending;LowerResult=Status;CurrentEvent=0;LowerCalls=0;
    return MtkSpmHostDispatch(&Device,&PnpIrp);
}
static NTSTATUS Power(DEVICE_POWER_STATE State,BOOLEAN Pending,NTSTATUS Status) {
    RtlZeroMemory(&PassIrp,sizeof(PassIrp));RtlZeroMemory(PassStacks,sizeof(PassStacks));
    PassIrp.Tail.Overlay.CurrentStackLocation=&PassStacks[1];PassIrp.CurrentLocation=2;PassIrp.StackCount=2;
    PassStacks[1].MajorFunction=IRP_MJ_POWER;PassStacks[1].MinorFunction=IRP_MN_SET_POWER;
    PassStacks[1].Parameters.Power.Type=DevicePowerState;PassStacks[1].Parameters.Power.State.DeviceState=State;
    LowerPending=Pending;LowerResult=Status;CurrentEvent=0;
    return MtkSpmHostDispatch(&Device,&PassIrp);
}
static NTSTATUS Query(const GUID *Guid,USHORT Version,USHORT Size,PINTERFACE Out) {
    RtlZeroMemory(&PassIrp,sizeof(PassIrp));RtlZeroMemory(PassStacks,sizeof(PassStacks));
    PassIrp.Tail.Overlay.CurrentStackLocation=&PassStacks[1];PassIrp.CurrentLocation=2;PassIrp.StackCount=2;
    PassIrp.RequestorMode=KernelMode;PassIrp.IoStatus.Status=STATUS_NOT_SUPPORTED;PassIrp.IoStatus.Information=123;
    IO_STACK_LOCATION *Stack=&PassStacks[1];
    Stack->MajorFunction=IRP_MJ_PNP;Stack->MinorFunction=IRP_MN_QUERY_INTERFACE;
    Stack->Parameters.QueryInterface.InterfaceType=Guid;Stack->Parameters.QueryInterface.Version=Version;
    Stack->Parameters.QueryInterface.Size=Size;Stack->Parameters.QueryInterface.Interface=Out;
    LowerPending=0;LowerResult=STATUS_NOT_SUPPORTED;
    return MtkSpmHostDispatch(&Device,&PassIrp);
}
static void PmicInterfaceLifecycle(void) {
    MTK_PMIC_INTERFACE Interface={0};
    MTK_PMIC_REQUEST Request={.Operation=MtkPmicQueryKey};
    ResetAll();
    CHECK(MtkSpmHostAddDevice(&Driver,&Pdo)==STATUS_SUCCESS);
    CHECK(Query(&GUID_MTK_PMIC_INTERFACE_V1,1,sizeof(Interface),(PINTERFACE)&Interface)==STATUS_DEVICE_NOT_READY);
    CHECK(Pnp(IRP_MN_START_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS);
    CHECK(Query(&GUID_MTK_PMIC_INTERFACE_V1,2,sizeof(Interface),(PINTERFACE)&Interface)==STATUS_NOT_SUPPORTED);
    CHECK(Query(&GUID_MTK_PMIC_INTERFACE_V1,1,sizeof(Interface)-1,(PINTERFACE)&Interface)==STATUS_BUFFER_TOO_SMALL);
    CHECK(Query(&GUID_MTK_PMIC_INTERFACE_V1,1,sizeof(Interface),(PINTERFACE)&Interface)==STATUS_SUCCESS);
    CHECK(Interface.Header.Size==sizeof(Interface) && Interface.Header.Version==1 &&
          Interface.Header.Context && Interface.Header.InterfaceDereference && Interface.Execute);
    ServiceCalls=0;
    CHECK(Interface.Execute(Interface.Header.Context,&Request)==MaliOk && ServiceCalls==1);
    OwnerDrainStatus=STATUS_PRM_CONCURRENT_OPERATION;
    CHECK(Pnp(IRP_MN_QUERY_STOP_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_DEVICE_BUSY && !Store->Spm.Stopping);
    OwnerDrainStatus=STATUS_SUCCESS;
    CHECK(Pnp(IRP_MN_QUERY_STOP_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS);
    CHECK(Interface.Execute(Interface.Header.Context,&Request)==MaliOffline && ServiceCalls==1);
    CHECK(Pnp(IRP_MN_CANCEL_STOP_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS);
    CHECK(Interface.Execute(Interface.Header.Context,&Request)==MaliOk && ServiceCalls==2);
    CHECK(Pnp(IRP_MN_SURPRISE_REMOVAL,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS);
    CHECK(Interface.Execute(Interface.Header.Context,&Request)==MaliOffline && ServiceCalls==2);
    CHECK(Pnp(IRP_MN_REMOVE_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS);
    RunWork();
    CHECK(!Deleted);
    Interface.Header.InterfaceDereference(Interface.Header.Context);
    RunWork();
    CHECK(Deleted && !DeviceRefs);
}

static void RetainedPrmKeepsProvider(void) {
    ResetAll();
    CHECK(MtkSpmHostAddDevice(&Driver,&Pdo)==STATUS_SUCCESS);
    CHECK(Pnp(IRP_MN_START_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS);
    OwnerDrainStatus=STATUS_PRM_CONCURRENT_OPERATION;
    CHECK(Pnp(IRP_MN_REMOVE_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS);
    RunWork();
    CHECK(!Deleted && Store->Quarantined && Store->CleanupStatus==OwnerDrainStatus);
    OwnerDrainStatus=STATUS_SUCCESS;
    ShRequestReap(Store);
    RunWork();
    CHECK(Deleted && !DeviceRefs);
}

static NTSTATUS Pass(UCHAR Major) {
    RtlZeroMemory(&PassIrp,sizeof(PassIrp));RtlZeroMemory(PassStacks,sizeof(PassStacks));
    PassIrp.Tail.Overlay.CurrentStackLocation=&PassStacks[1];PassIrp.CurrentLocation=2;PassIrp.StackCount=2;
    PassStacks[1].MajorFunction=Major;LowerPending=0;LowerResult=STATUS_SUCCESS;
    return MtkSpmHostDispatch(&Device,&PassIrp);
}
static void AddAndStart(void) {
    CHECK(MtkSpmHostAddDevice(&Driver,&Pdo)==STATUS_SUCCESS && Attached && RegistrationCount==6);
    CHECK((Device.Flags&(DO_BUFFERED_IO|DO_POWER_PAGABLE|DO_DEVICE_INITIALIZING))==(DO_BUFFERED_IO|DO_POWER_PAGABLE));
    CHECK(Pnp(IRP_MN_START_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS && MapMask==SPM_MAP_ALL && Enabled[0] && Enabled[1] && Enabled[2] && Enabled[3] && Enabled[4] && Enabled[5]);
    CHECK(DiagIndex==4 && DiagData[0]==5 && DiagData[2]==STATUS_SUCCESS && DiagData[3]==STATUS_PENDING);
    CHECK(!HardwareReads && !HardwareWrites);
}

static void HostLifecycle(void) {
    for(ULONG Pending=0;Pending<2;Pending++) {
        ResetAll();IdKind=Pending?2:0;
        CHECK(MtkSpmHostAddDevice(&Driver,&Pdo)==STATUS_SUCCESS && Attached && PdoRefs==1 && !Enabled[0] && !Enabled[1] && !Enabled[2] && !Enabled[3] && !Enabled[4] && !Enabled[5]);
        CHECK(Pnp(IRP_MN_START_DEVICE,(BOOLEAN)Pending,STATUS_UNSUCCESSFUL)==STATUS_UNSUCCESSFUL && !MapCalls);
        CHECK(Pnp(IRP_MN_START_DEVICE,(BOOLEAN)Pending,STATUS_TIMEOUT)==STATUS_UNSUCCESSFUL && !MapCalls);
        for(ULONG Cycle=0;Cycle<3;Cycle++) {
            CHECK(Pnp(IRP_MN_START_DEVICE,(BOOLEAN)Pending,STATUS_SUCCESS)==STATUS_SUCCESS && MapMask==SPM_MAP_ALL);
            CHECK(Enabled[0] && Enabled[1] && Enabled[2] && Enabled[3] && Enabled[4] && Enabled[5] && !HardwareReads && !HardwareWrites);
            CHECK(Pnp(IRP_MN_START_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_DEVICE_BUSY);
            CHECK(Power(PowerDeviceD3,(BOOLEAN)Pending,STATUS_SUCCESS)==STATUS_SUCCESS && Store->Spm.Suspended);
            CHECK(Power(PowerDeviceD0,(BOOLEAN)Pending,STATUS_UNSUCCESSFUL)==STATUS_UNSUCCESSFUL && Store->Spm.Suspended);
            CHECK(DiagIndex==3 && DiagData[0]==2 && DiagData[1]==(ULONG)STATUS_UNSUCCESSFUL && DiagData[2]==STATUS_PENDING);
            CHECK(Power(PowerDeviceD0,(BOOLEAN)Pending,STATUS_SUCCESS)==STATUS_SUCCESS && !Store->Spm.Suspended);
            CHECK(Power(PowerDeviceD3,(BOOLEAN)Pending,STATUS_UNSUCCESSFUL)==STATUS_UNSUCCESSFUL && !Store->Spm.Suspended);
            CHECK(DiagIndex==3 && DiagData[0]==2 && DiagData[1]==(ULONG)STATUS_UNSUCCESSFUL && DiagData[2]==STATUS_SUCCESS);
            CHECK(Power(PowerDeviceD2,FALSE,STATUS_SUCCESS)==STATUS_NOT_SUPPORTED && LockCount==1);
            CHECK(Pnp(IRP_MN_QUERY_STOP_DEVICE,(BOOLEAN)Pending,STATUS_SUCCESS)==STATUS_SUCCESS && Store->Spm.Stopping==IRP_MN_QUERY_STOP_DEVICE);
            CHECK(Pnp(IRP_MN_CANCEL_REMOVE_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS && Store->Spm.Stopping);
            CHECK(Pnp(IRP_MN_CANCEL_STOP_DEVICE,TRUE,STATUS_UNSUCCESSFUL)==STATUS_UNSUCCESSFUL && Store->Spm.Stopping);
            CHECK(Pnp(IRP_MN_CANCEL_STOP_DEVICE,TRUE,STATUS_SUCCESS)==STATUS_SUCCESS && !Store->Spm.Stopping);
            CHECK(Pnp(IRP_MN_STOP_DEVICE,(BOOLEAN)Pending,STATUS_SUCCESS)==STATUS_SUCCESS && !MapMask && !Enabled[0] && !Enabled[1] && !Enabled[2] && !Enabled[3] && !Enabled[4] && !Enabled[5]);
        }
        DiagFail=TRUE;
        CHECK(Pnp(IRP_MN_START_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS && MapMask==SPM_MAP_ALL);
        DiagFail=FALSE;
        CHECK(Pnp(IRP_MN_STOP_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS && !MapMask);
        CHECK(Pass(IRP_MJ_READ)==STATUS_SUCCESS && LockCount==1);
        InlineWork=Pending;
        CHECK(Pnp(IRP_MN_REMOVE_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS && Detached && LockDrained && !LockCount);
        if(!InlineWork){CHECK(WorkQueued && !Deleted);RunWork();}
        CHECK(Deleted && !DeviceRefs && !PdoRefs && Freed==6);
    }
}
/* Requests a function driver does not handle go down untouched and are not
   completed here, also while a START is still being processed. */
static void PnpPassThrough(void) {
    ResetAll();AddAndStart();
    for(UCHAR Minor=IRP_MN_QUERY_DEVICE_RELATIONS;Minor<=IRP_MN_DEVICE_ENUMERATED;Minor++) {
        if(Minor==IRP_MN_QUERY_INTERFACE || Minor==IRP_MN_SURPRISE_REMOVAL)continue;
        unsigned Before=Completed;
        Store->PnpIdle.Header.SignalState=0;
        CHECK(Pnp(Minor,FALSE,STATUS_MORE_ENTRIES)==STATUS_MORE_ENTRIES && LowerCalls==1 && LowerSawStatus==STATUS_NOT_SUPPORTED);
        CHECK(PnpIrp.IoStatus.Status==STATUS_MORE_ENTRIES && PnpIrp.IoStatus.Information==123 &&
              Completed==Before && LockCount==1 && !Store->PnpIdle.Header.SignalState && Enabled[0] && MapMask==SPM_MAP_ALL);
        Store->PnpIdle.Header.SignalState=1;
    }
    /* A state change waits for the one before it. */
    Store->PnpIdle.Header.SignalState=0;PnpWaits=0;
    CHECK(Pnp(IRP_MN_CANCEL_STOP_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS && PnpWaits==1 && Store->PnpIdle.Header.SignalState==1);
    /* The registers are unmapped before the lower drivers can move them. */
    CHECK(Pnp(IRP_MN_STOP_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS && LowerSawStatus==STATUS_SUCCESS && !LowerSawMap && !Enabled[0]);
    CHECK(Pnp(IRP_MN_START_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS && !LowerSawMap && MapMask==SPM_MAP_ALL);
    /* Neither removal request may fail. */
    ULONG Signature=Store->Spm.Signature;
    Store->Spm.Signature=0;
    CHECK(Pnp(IRP_MN_SURPRISE_REMOVAL,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS && LowerCalls==1 && Store->Spm.Quarantined && !Enabled[0]);
    Store->Spm.Signature=Signature;Store->Spm.Quarantined=0;InlineWork=1;
    CHECK(Pnp(IRP_MN_REMOVE_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS && Deleted);
}
static void AddFailures(void) {
    for(ULONG Kind=0;Kind<13;Kind++) {
        ResetAll();NTSTATUS Expected=STATUS_INSUFFICIENT_RESOURCES;
        switch(Kind) {
        case 0:IdKind=1;Expected=STATUS_NO_SUCH_DEVICE;break;
        case 1:IdKind=3;Expected=STATUS_DEVICE_CONFIGURATION_ERROR;break;
        case 2:IdKind=4;Expected=STATUS_DEVICE_CONFIGURATION_ERROR;break;
        case 3:IdKind=5;Expected=STATUS_BUFFER_TOO_SMALL;break;
        case 4:FailCreate=1;break;
        case 5:FailWork=1;break;
        case 6:RegisterFailAt=1;break;
        case 7:RegisterFailAt=2;break;
        case 8:FailAttach=1;Expected=STATUS_NO_SUCH_DEVICE;break;
        case 9:RegisterFailAt=3;break;
        case 10:RegisterFailAt=4;break;
        case 11:RegisterFailAt=5;break;
        case 12:RegisterFailAt=6;break;
        }
        CHECK(MtkSpmHostAddDevice(&Driver,&Pdo)==Expected && !Attached);
        CHECK(Created==Deleted && WorkAllocated==WorkFreed && !DeviceRefs && !PdoRefs && !WorkQueued);
        CHECK(Freed==RegistrationCount);
    }
    /* A later (MFG or CAM) link enable failure rolls the earlier links back. */
    for(ULONG FailAt=2;FailAt<=6;FailAt++) {
        ResetAll();EnableFailAt=FailAt;
        CHECK(MtkSpmHostAddDevice(&Driver,&Pdo)==STATUS_SUCCESS);
        CHECK(Pnp(IRP_MN_START_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_INSUFFICIENT_RESOURCES);
        CHECK(DiagIndex==4 && DiagData[0]==4 && DiagData[1]==FailAt &&
              DiagData[2]==(ULONG)STATUS_INSUFFICIENT_RESOURCES && DiagData[3]==(ULONG)STATUS_SUCCESS);
        CHECK(!Enabled[0] && !Enabled[1] && !Enabled[2] && !Enabled[3] && !Enabled[4] && !Enabled[5] && !MapMask && !Store->Spm.Started);
        EnableFailAt=0;
        CHECK(Pnp(IRP_MN_START_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS && Enabled[0] && Enabled[1] && Enabled[2] && Enabled[3] && Enabled[4] && Enabled[5]);
        InlineWork=1;CHECK(Pnp(IRP_MN_SURPRISE_REMOVAL,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS && !Enabled[0] && !Enabled[1] && !Enabled[2] && !Enabled[3] && !Enabled[4] && !Enabled[5]);
        CHECK(Pnp(IRP_MN_REMOVE_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS && Deleted);
    }
}
static void Validation(void) {
    ResetAll();
    CHECK(MtkSpmHostDriverEntry(0,0)==STATUS_INVALID_PARAMETER);
    Driver.DeviceObject=&Device;CHECK(MtkSpmHostDriverEntry(&Driver,0)==STATUS_INVALID_PARAMETER);Driver.DeviceObject=0;
    CHECK(MtkSpmHostAddDevice(0,&Pdo)==STATUS_INVALID_PARAMETER);
    CHECK(MtkSpmHostAddDevice(&Driver,0)==STATUS_INVALID_PARAMETER);
    CHECK(MtkSpmHostAddDevice(&Driver,&Pdo)==STATUS_SUCCESS);
    CHECK(MtkSpmHostDispatch(&Device,0)==STATUS_INVALID_PARAMETER);
    for(ULONG Kind=0;Kind<3;Kind++) {
        RtlZeroMemory(&PnpIrp,sizeof(PnpIrp));RtlZeroMemory(PnpStacks,sizeof(PnpStacks));
        PnpIrp.Tail.Overlay.CurrentStackLocation=&PnpStacks[1];PnpIrp.CurrentLocation=2;PnpIrp.StackCount=2;
        PnpIrp.RequestorMode=KernelMode;PnpStacks[1].MajorFunction=IRP_MJ_PNP;PnpStacks[1].MinorFunction=IRP_MN_REMOVE_DEVICE;
        if(Kind==0)PnpIrp.RequestorMode=UserMode;
        if(Kind==1)MockIrql=DISPATCH_LEVEL;
        if(Kind==2)PnpIrp.StackCount=1;
        CHECK(MtkSpmHostDispatch(&Device,&PnpIrp)==STATUS_INVALID_PARAMETER && !Detached && !LockRemoved && !Store->Removing && LockCount==1);
        MockIrql=PASSIVE_LEVEL;
    }
    InlineWork=1;CHECK(Pnp(IRP_MN_REMOVE_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS && Deleted);
}
static void ResourceCases(void) {
    for(ULONG Reverse=0;Reverse<2;Reverse++)for(ULONG Rotation=0;Rotation<MTK_SPM_REQUIRED_REGIONS;Rotation++) {
        ResetAll();BuildLists(Rotation,(BOOLEAN)Reverse);
        CHECK(MtkSpmHostAddDevice(&Driver,&Pdo)==STATUS_SUCCESS);
        CHECK(Pnp(IRP_MN_START_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS && MapMask==SPM_MAP_ALL && MapCalls==MTK_SPM_REQUIRED_REGIONS);
        CHECK(Pnp(IRP_MN_STOP_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS && !MapMask && UnmapCalls==MTK_SPM_REQUIRED_REGIONS);
        InlineWork=1;CHECK(Pnp(IRP_MN_REMOVE_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS && Deleted);
    }
    for(ULONG Fail=1;Fail<=MTK_SPM_REQUIRED_REGIONS;Fail++) {
        ResetAll();MapFail=Fail;
        CHECK(MtkSpmHostAddDevice(&Driver,&Pdo)==STATUS_SUCCESS);
        CHECK(Pnp(IRP_MN_START_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_INSUFFICIENT_RESOURCES);
        CHECK(!MapMask && !Store->Spm.Started && UnmapCalls==Fail-1 && !Enabled[0] && !Enabled[1] && !Enabled[2] && !Enabled[3] && !Enabled[4] && !Enabled[5]);
        InlineWork=1;CHECK(Pnp(IRP_MN_REMOVE_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS && Deleted);
    }
    for(ULONG Kind=0;Kind<16;Kind++) {
        ResetAll();
        switch(Kind) {
        case 0:RawList.List.Count=0;break;
        case 1:TranslatedList.List.List[0].PartialResourceList.Count=MTK_SPM_REQUIRED_REGIONS+1;break;
        case 2:Entry(TRUE,0)->Type=CmResourceTypePort;break;
        case 3:Entry(FALSE,0)->Type=CmResourceTypeInterrupt;break;
        case 4:Entry(TRUE,1)->ShareDisposition=CmResourceShareShared;break;
        case 5:Entry(FALSE,2)->ShareDisposition=CmResourceShareUndetermined;break;
        case 6:Entry(TRUE,3)->Flags=CM_RESOURCE_MEMORY_READ_ONLY;break;
        case 7:Entry(FALSE,0)->Flags=CM_RESOURCE_MEMORY_WRITE_ONLY;break;
        case 8:Entry(TRUE,0)->u.Memory.Length=4095;break;
        case 9:Entry(FALSE,MTK_SPM_REQUIRED_REGIONS-1)->u.Memory.Length=8192;break;
        case 10:Entry(FALSE,2)->u.Memory.Start.QuadPart+=4096;break;
        case 11:Entry(TRUE,2)->u.Memory.Start.QuadPart=Entry(FALSE,2)->u.Memory.Start.QuadPart=0x1000d000;break;
        case 12:*Entry(TRUE,3)=*Entry(TRUE,1);*Entry(FALSE,3)=*Entry(FALSE,1);break;
        case 13:Entry(TRUE,0)->u.Memory.Start.QuadPart=Entry(FALSE,0)->u.Memory.Start.QuadPart=-4096;break;
        case 14:RawList.List.List[0].PartialResourceList.Count=MTK_SPM_REQUIRED_REGIONS-1;break;
        case 15:Entry(TRUE,0)->Type=Entry(FALSE,0)->Type=CmResourceTypeDeviceSpecific;break;
        }
        CHECK(MtkSpmHostAddDevice(&Driver,&Pdo)==STATUS_SUCCESS);
        CHECK(Pnp(IRP_MN_START_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_DEVICE_CONFIGURATION_ERROR);
        CHECK(!MapMask && !Store->Spm.Started && !Enabled[0] && !Enabled[1] && !Enabled[2] && !Enabled[3] && !Enabled[4] && !Enabled[5] && !HardwareReads && !HardwareWrites);
        InlineWork=1;CHECK(Pnp(IRP_MN_REMOVE_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS && Deleted);
    }
    /* Version/Revision and extra descriptors are layout, not content. */
    ResetAll();
    CM_PARTIAL_RESOURCE_LIST *A=&RawList.List.List[0].PartialResourceList,*B=&TranslatedList.List.List[0].PartialResourceList;
    A->Version=B->Version=0;A->Revision=B->Revision=3;
    A->Count=B->Count=MTK_SPM_REQUIRED_REGIONS+1;
    Entry(TRUE,MTK_SPM_REQUIRED_REGIONS)->Type=Entry(FALSE,MTK_SPM_REQUIRED_REGIONS)->Type=CmResourceTypeDevicePrivate;
    AddAndStart();
    InlineWork=1;
    CHECK(Pnp(IRP_MN_SURPRISE_REMOVAL,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS);
    CHECK(Pnp(IRP_MN_REMOVE_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS && Deleted && !MapMask);
}

typedef struct {MTK_CONN_POWER_INTERFACE Interface;ULONGLONG Token;} CONN_CLIENT;
static int ClientRead(void *Context,MTK_CONN_REGION Region,unsigned Offset,unsigned *Value) {
    CONN_CLIENT *Client=Context;ULONG Live;
    if(Client->Interface.Read(Client->Interface.Header.Context,Client->Token,Region,Offset,&Live)!=STATUS_SUCCESS)return 1;
    *Value=Live;return 0;
}
static int ClientWrite(void *Context,MTK_CONN_REGION Region,unsigned Offset,unsigned Value) {
    CONN_CLIENT *Client=Context;
    return Client->Interface.Write(Client->Interface.Header.Context,Client->Token,Region,Offset,Value)!=STATUS_SUCCESS;
}
static int ClientWait(void *Context,unsigned Us) {(void)Context;CHECK(Us && Us<=10000);return 0;}
static void ClientBarrier(void *Context) {(void)Context;__dsb(15);}
static void ConnFixture(void) {
    ConnModel=1;
    ULONG *Spm=Regs[0],*Infra=Regs[1];
    Spm[0x304/4]=0x88000012;Spm[0x16c/4]=0x00200000;Spm[0x170/4]=0x00400000;
    Infra[0x90/4]=0x80200000;
    Infra[0x0c8/4]=0x11000000;
    Infra[0x220/4]=Infra[0x228/4]=0x80046000;
    Infra[0x250/4]=Infra[0x258/4]=0x40000400;
    Infra[0x380/4]=0xa4509999;Infra[0x388/4]=0x33211111;
    Infra[0x0f00/4]=0x12345678U;
}
static void ConnColdLease(void) {
    ResetAll();
    AddAndStart();
    ConnFixture();
    ULONG *Spm=Regs[0],*Infra=Regs[1];
    /* Same-board cold capture before the Linux CONN power-on. The first
       protect acknowledgment was partial even though both status bits were off. */
    Spm[0x304/4]=0x00000012;Spm[0x16c/4]=Spm[0x170/4]=0xf87a1bc1;
    Infra[0x220/4]=0x00000000;Infra[0x228/4]=0xe60c1806;
    Infra[0x250/4]=0x00000000;Infra[0x258/4]=0x11df0400;

    MTK_CONN_POWER_INTERFACE Iface={0};
    CHECK(Query(&GUID_MTK_CONN_POWER_INTERFACE_V1,1,sizeof(Iface),&Iface.Header)==STATUS_SUCCESS);
    void *Context=Iface.Header.Context;
    ULONGLONG Token=0,Base=0x51000000ULL;
    ULONG Writes=HardwareWrites;
    /* Left on, or halfway, without an owner: the stock power-off, then a lease. */
    static const struct {ULONG Control,Status,StatusSecond;} Left[]={{0xa50d,2,2},{0xa516,2,0},{0xa512,0,2}};
    for(ULONG I=0;I<RTL_NUMBER_OF(Left);I++) {
        Spm[0]=I?1:0x20;
        Spm[0x304/4]=Left[I].Control;
        Spm[0x16c/4]=0xf87a1bc1|Left[I].Status;Spm[0x170/4]=0xf87a1bc1|Left[I].StatusSecond;
        Infra[0x220/4]=Infra[0x250/4]=0;Infra[0x228/4]=0xe6081806;Infra[0x258/4]=0x11df0000;
        ColdProtectCount=0;Writes=HardwareWrites;
        CHECK(Iface.Acquire(Context,Base,&Token)==STATUS_SUCCESS && Token);
        /* The keyed clock enable once, three protections, five control steps. */
        CHECK(HardwareWrites==Writes+8+!I && Spm[0]==(I?1u:0x21u) && ColdProtectCount==3);
        CHECK(Spm[0x304/4]==0xa512 && Spm[0x16c/4]==0xf87a1bc1 && Spm[0x170/4]==0xf87a1bc1 &&
              Infra[0x220/4]==0x46000 && Infra[0x250/4]==0x400);
        CHECK(Iface.Release(Context,Token)==STATUS_SUCCESS);
        Token=0;
    }
    /* One that does not switch off gives no lease, and is tried again. */
    Spm[0x304/4]=0x0d;Spm[0x16c/4]|=2;Spm[0x170/4]|=2;SwitchStuck=TRUE;
    CHECK(Iface.Acquire(Context,Base,&Token)==STATUS_IO_TIMEOUT && !Token && MockTime==10000000ULL);
    SwitchStuck=FALSE;
    CHECK(Iface.Acquire(Context,Base,&Token)==STATUS_SUCCESS && Iface.Release(Context,Token)==STATUS_SUCCESS);
    Token=0;MockTime=0;ColdProtectCount=0;
    Spm[0x304/4]=0x12;Infra[0x220/4]=Infra[0x250/4]=0;Infra[0x228/4]=0xe60c1806;Infra[0x258/4]=0x11df0400;
    Writes=HardwareWrites;

    /* The first SET may have reached hardware even without all ACKs.
       Preserve isolation requests and never hand out a live token. */
    ColdAckStuck=TRUE;
    CHECK(Iface.Acquire(Context,Base,&Token)==STATUS_IO_TIMEOUT && !Token &&
          HardwareWrites==Writes+1 && ColdProtectWrites[0]==0x42000);
    CHECK(Infra[0x220/4]==0x42000 && Infra[0x228/4]==0xe60c1806 &&
          MockTime==10000000ULL && Spm[0x304/4]==0x12);

    ColdAckStuck=FALSE;ColdProtectCount=0;
    Writes=HardwareWrites;
    CHECK(Iface.Acquire(Context,Base,&Token)==STATUS_SUCCESS && Token && HardwareWrites==Writes+3);
    CHECK(ColdProtectCount==3 && ColdProtectWrites[0]==0x42000 &&
          ColdProtectWrites[1]==0x04000 && ColdProtectWrites[2]==0x00400);
    CHECK(Infra[0x220/4]==0x46000 && Infra[0x228/4]==(0xe60c1806|0x46000) &&
          Infra[0x250/4]==0x0400 && Infra[0x258/4]==0x11df0400);

    CONN_CLIENT Client={Iface,Token};
    const MTK_CONN_POWER_IO Io={&Client,ClientRead,ClientWrite,ClientWait,ClientBarrier,0};
    MTK_CONN_POWER Power;
    CHECK(MtkConnPowerInit(&Power,&Io)==MtkConnPowerOk);
    CHECK(MtkConnPowerStart(&Power,Base,MTK_CONN_EMI_SIZE)==MtkConnPowerOk);
    CHECK(MtkConnPowerStop(&Power)==MtkConnPowerOk);
    CHECK(Iface.Release(Context,Token)==STATUS_SUCCESS && DeviceRefs==1);
    CHECK(Infra[0x220/4]==0x46000 && Infra[0x250/4]==0x400 && Spm[0x304/4]==0x12);
    Iface.Header.InterfaceDereference(Context);
    CHECK(Pnp(IRP_MN_REMOVE_DEVICE,TRUE,STATUS_SUCCESS)==STATUS_SUCCESS && WorkQueued);
    RunWork();
    CHECK(Deleted && !MapMask && !DeviceRefs);
}

static void ConnDirectPath(void) {
    const GUID *Guid=&GUID_MTK_CONN_POWER_INTERFACE_V1;
    const ULONGLONG EmiBase=0x51000000;
    const ULONG Offset=MTK_CONN_MD_DIRECT_OFFSET;
    ResetAll();
    TestMdDirectBaseValue=0x91600000ULL;
    AddAndStart();
    ConnFixture();
    MTK_CONN_POWER_INTERFACE_V2 I={0};
    CHECK(TestMdDirectBaseCalls==1);
    CHECK(Query(Guid,MTK_CONN_POWER_DIRECT_VERSION,sizeof(I),&I.V1.Header)==STATUS_SUCCESS);
    CHECK(I.V1.Header.Version==MTK_CONN_POWER_DIRECT_VERSION && I.V1.Header.Size==sizeof(I) &&
          I.MdDirectBase==TestMdDirectBaseValue);
    void *Context=I.V1.Header.Context;
    CONN_CLIENT Client={I.V1,0};
    ULONG *Reg=&Regs[1][Offset/4],Value=0;
    *Reg=0x5a502345;
    CHECK(I.V1.Acquire(Context,EmiBase,&Client.Token)==STATUS_SUCCESS);
    CHECK(I.V1.Read(Context,Client.Token,MtkConnInfra,Offset,&Value)==STATUS_SUCCESS && Value==0x2345);
    CHECK(I.V1.Write(Context,Client.Token,MtkConnInfra,Offset,0x9161)==STATUS_ACCESS_DENIED);
    CHECK(I.V1.Write(Context,Client.Token,MtkConnInfra,Offset,0x80009160)==STATUS_ACCESS_DENIED);
    CHECK(*Reg==0x5a502345);
    MTK_CONN_POWER_IO Io={&Client,ClientRead,ClientWrite,ClientWait,ClientBarrier,I.MdDirectBase};
    MTK_CONN_POWER Core;
    CHECK(MtkConnPowerInit(&Core,&Io)==MtkConnPowerOk);
    CHECK(MtkConnPowerStart(&Core,EmiBase,MTK_CONN_EMI_SIZE)==MtkConnPowerOk);
    CHECK(*Reg==0x5a509160 && MtkConnPowerCheck(&Core)==MtkConnPowerOk);
    CHECK(MtkConnPowerStop(&Core)==MtkConnPowerOk && *Reg==0x5a502345);
    CHECK(I.V1.Release(Context,Client.Token)==STATUS_SUCCESS && !Store->Spm.ConnDirectLease);
    CHECK(I.V1.Acquire(Context,EmiBase,&Client.Token)==STATUS_SUCCESS && Store->Spm.ConnDirectLease);
    ULONG Reads=HardwareReads,Writes=HardwareWrites;
    CHECK(Pnp(IRP_MN_SURPRISE_REMOVAL,TRUE,STATUS_SUCCESS)==STATUS_SUCCESS);
    CHECK(!Store->Spm.ConnDirectLease && !Store->Spm.ConnToken);
    CHECK(I.V1.Read(Context,Client.Token,MtkConnInfra,Offset,&Value)==STATUS_DEVICE_REMOVED);
    CHECK(HardwareReads==Reads && HardwareWrites==Writes);
    I.V1.Header.InterfaceDereference(Context);
    CHECK(Pnp(IRP_MN_REMOVE_DEVICE,TRUE,STATUS_SUCCESS)==STATUS_SUCCESS && WorkQueued);
    RunWork();
    CHECK(Deleted && !MapMask && !DeviceRefs);
}

static void ConnLifecycle(void) {
    ResetAll();
    CHECK(MtkSpmHostAddDevice(&Driver,&Pdo)==STATUS_SUCCESS);
    CONN_CLIENT Client={0};
    const GUID *Guid=&GUID_MTK_CONN_POWER_INTERFACE_V1;
    const USHORT Bytes=sizeof(Client.Interface);
    CHECK(Query(Guid,1,Bytes,(PINTERFACE)&Client.Interface)==STATUS_DEVICE_NOT_READY && !Client.Interface.Header.Context);
    CHECK(Pnp(IRP_MN_START_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS);
    ConnFixture();
    /* Unknown interface GUIDs are forwarded untouched. */
    GUID Other=GUID_MTK_CONN_POWER_INTERFACE_V1;Other.Data1++;
    CHECK(Query(&Other,1,Bytes,(PINTERFACE)&Client.Interface)==STATUS_NOT_SUPPORTED);
    CHECK(PassIrp.IoStatus.Information==123);
    CHECK(Query(Guid,3,Bytes,(PINTERFACE)&Client.Interface)==STATUS_NOT_SUPPORTED && !DeviceRefs);
    CHECK(Query(Guid,2,Bytes,(PINTERFACE)&Client.Interface)==STATUS_BUFFER_TOO_SMALL && !DeviceRefs);
    CHECK(Query(Guid,1,Bytes-1,(PINTERFACE)&Client.Interface)==STATUS_BUFFER_TOO_SMALL && !DeviceRefs);
    CHECK(Query(Guid,1,Bytes,0)==STATUS_INVALID_PARAMETER && !DeviceRefs);
    CHECK(Query(Guid,1,Bytes,(PINTERFACE)&Client.Interface)==STATUS_SUCCESS && DeviceRefs==1 &&
        Client.Interface.Header.Size==Bytes && Client.Interface.Header.Version==1 && !PassIrp.IoStatus.Information);
    MTK_CONN_POWER_INTERFACE *Interface=&Client.Interface;
    void *Context=Interface->Header.Context;
    Interface->Header.InterfaceReference(Context);
    CHECK(DeviceRefs==2 && Store->Spm.ConnReferences==2);
    Interface->Header.InterfaceDereference(Context);
    CHECK(DeviceRefs==1 && Store->Spm.ConnReferences==1);
    ULONG *Spm=Regs[0],*Infra=Regs[1],*Top=Regs[2],*Pll=Regs[3];
    const ULONGLONG EmiBase=0x51000000;
    CHECK(Interface->Acquire(Context,0,&Client.Token)==STATUS_INVALID_PARAMETER);
    CHECK(Interface->Acquire(Context,EmiBase+4096,&Client.Token)==STATUS_INVALID_PARAMETER);
    CHECK(Interface->Acquire(Context,MTK_CONN_EMI_LIMIT,&Client.Token)==STATUS_INVALID_PARAMETER);
    CHECK(!HardwareReads && !HardwareWrites);
    Spm[0x16c/4]=MAXULONG;
    CHECK(Interface->Acquire(Context,EmiBase,&Client.Token)==STATUS_DEVICE_HARDWARE_ERROR && !HardwareWrites);
    Spm[0x16c/4]=0x00200000;
    CHECK(Interface->Acquire(Context,EmiBase,&Client.Token)==STATUS_SUCCESS && Client.Token && DeviceRefs==2 && !HardwareWrites);
    ULONGLONG Token=Client.Token,Additional=0;
    CHECK(Interface->Acquire(Context,EmiBase,&Additional)==STATUS_DEVICE_BUSY && !Additional);
    ULONG Reads=HardwareReads,Value=0;
    CHECK(Interface->Read(Context,Token+1,MtkConnSpm,0x304,&Value)==STATUS_ACCESS_DENIED);
    CHECK(Interface->Read(Context,Token,MtkConnSpm,0x300,&Value)==STATUS_ACCESS_DENIED);
    CHECK(Interface->Write(Context,Token,MtkConnSpm,0x16c,2)==STATUS_ACCESS_DENIED);
    CHECK(Interface->Write(Context,Token,MtkConnSpm,0x304,0x80)==STATUS_ACCESS_DENIED);
    CHECK(Interface->Write(Context,Token,MtkConnInfra,0x2a4,0x46000)==STATUS_ACCESS_DENIED);
    CHECK(Interface->Write(Context,Token,MtkConnInfra,0x0c4,1u<<27)==STATUS_ACCESS_DENIED);
    CHECK(Interface->Write(Context,Token,MtkConnInfra,0x380,0x5200)==STATUS_ACCESS_DENIED);
    MockIrql=DISPATCH_LEVEL;
    CHECK(Interface->Read(Context,Token,MtkConnSpm,0x304,&Value)==STATUS_INVALID_PARAMETER);
    MockIrql=PASSIVE_LEVEL;
    CHECK(HardwareReads==Reads && !HardwareWrites);
    CHECK(Interface->Read(Context,Token,MtkConnInfra,0x0f00,&Value)==STATUS_SUCCESS && Value==0);
    CHECK(Interface->Write(Context,Token,MtkConnInfra,0x0f00,0x00000400U)==STATUS_ACCESS_DENIED);
    CHECK(Interface->Write(Context,Token,MtkConnInfra,0x0f00,0x00000800U)==STATUS_SUCCESS &&
          Infra[0x0f00/4]==0x12345e78U);
    CHECK(Interface->Release(Context,Token)==STATUS_DEVICE_BUSY);
    CHECK(Interface->Write(Context,Token,MtkConnInfra,0x0f00,0U)==STATUS_SUCCESS &&
          Infra[0x0f00/4]==0x12345678U);
    Spm[0]=0x2460;Infra[0xc14/4]=0x76543210;
    ULONG Writes=HardwareWrites;
    CHECK(Interface->Read(Context,Token,MtkConnSpm,0,&Value)==STATUS_SUCCESS && Value==0x2460);
    CHECK(Interface->Write(Context,Token,MtkConnSpm,0,0x0b162460)==STATUS_ACCESS_DENIED);
    CHECK(Interface->Write(Context,Token,MtkConnSpm,0,0x0b162441)==STATUS_ACCESS_DENIED);
    CHECK(Interface->Write(Context,Token,MtkConnSpm,0,0x88162461)==STATUS_ACCESS_DENIED);
    CHECK(Interface->Write(Context,Token,MtkConnInfra,0xc14,1)==STATUS_ACCESS_DENIED);
    CHECK(HardwareWrites==Writes);
    CHECK(Interface->Write(Context,Token,MtkConnSpm,0,0x0b162461)==STATUS_SUCCESS && Spm[0]==0x2461);
    CHECK(Interface->Write(Context,Token,MtkConnSpm,0,0x0b162461)==STATUS_SUCCESS && HardwareWrites==Writes+1);
    CHECK(Interface->Write(Context,Token,MtkConnInfra,0xc14,0)==STATUS_SUCCESS && !Infra[0xc14/4]);
    /* The real stock CONN bring-up core drives the leased interface. */
    MTK_CONN_POWER PowerCore;
    MTK_CONN_POWER_IO Io={&Client,ClientRead,ClientWrite,ClientWait,ClientBarrier,0};
    CHECK(MtkConnPowerInit(&PowerCore,&Io)==MtkConnPowerOk);
    CHECK(MtkConnPowerStart(&PowerCore,EmiBase,MTK_CONN_EMI_SIZE)==MtkConnPowerOk && MtkConnPowerCheck(&PowerCore)==MtkConnPowerOk);
    CHECK(Spm[0x304/4]==0x8800000d && Spm[0x16c/4]==0x00200002 && Spm[0x170/4]==0x00400002);
    CHECK(Infra[0x0c8/4]==0x01000000 && Infra[0x220/4]==0x80000000 && Infra[0x250/4]==0x40000000);
    CHECK(Infra[0x380/4]==0xa4505100 && Infra[0x388/4]==0x33201000);
    ULONG GateWrites=HardwareWrites;
    CHECK(Interface->Read(Context,Token,MtkConnInfra,0x90,&Value)==STATUS_SUCCESS && Value==0x80000000);
    CHECK(Interface->Write(Context,Token,MtkConnInfra,0x84,0x80001000)==STATUS_ACCESS_DENIED);
    CHECK(Interface->Write(Context,Token,MtkConnInfra,0xd4,0x80000000)==STATUS_ACCESS_DENIED);
    Infra[0xd8/4]=0xffffffff;
    CHECK(Interface->Write(Context,Token,MtkConnInfra,0x84,0x80000000)==STATUS_DEVICE_HARDWARE_ERROR);
    Infra[0xd8/4]=0x80000000;
    CHECK(Interface->Write(Context,Token,MtkConnInfra,0x84,0x80000000)==STATUS_DEVICE_NOT_READY);
    Infra[0xd8/4]=0;
    Infra[0x90/4]|=1u<<12;
    CHECK(Interface->Write(Context,Token,MtkConnInfra,0x84,0x80000000)==STATUS_DEVICE_NOT_READY);
    Infra[0x90/4]&=~(1u<<12);
    Top[0x10/4]=6;
    CHECK(Interface->Write(Context,Token,MtkConnInfra,0x84,0x80000000)==STATUS_DEVICE_NOT_READY);
    Top[0x10/4]=3;
    CHECK(Interface->Write(Context,Token,MtkConnInfra,0x84,0x80000000)==STATUS_DEVICE_NOT_READY &&
          HardwareWrites==GateWrites && Infra[0x90/4]==0x80200000);
    Pll[0x340/4]=0xff800001;Pll[0x344/4]=0x160000;Pll[0x34c/4]=1;
    BtifGateStuck=1;
    CHECK(Interface->Write(Context,Token,MtkConnInfra,0x84,0x80000000)==STATUS_DEVICE_HARDWARE_ERROR);
    BtifGateStuck=0;
    CHECK(Interface->Write(Context,Token,MtkConnInfra,0x84,0x80000000)==STATUS_SUCCESS && Infra[0x90/4]==0x00200000);
    CHECK(Interface->Write(Context,Token,MtkConnInfra,0x84,0x80000000)==STATUS_SUCCESS && HardwareWrites==GateWrites+2);
    CHECK(Interface->Release(Context,Token)==STATUS_DEVICE_BUSY && DeviceRefs==2);
    CHECK(Pnp(IRP_MN_QUERY_STOP_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_DEVICE_BUSY && Enabled[0]);
    CHECK(Power(PowerDeviceD3,FALSE,STATUS_SUCCESS)==STATUS_DEVICE_BUSY && !Store->Spm.Suspended);
    CHECK(MtkConnPowerStop(&PowerCore)==MtkConnPowerOk && Spm[0x304/4]==0x88000012 && Infra[0x0c8/4]==0x11000000);
    CHECK(Infra[0x380/4]==0xa4509999 && Infra[0x388/4]==0x33211111);
    BtifGateStuck=1;
    CHECK(Interface->Write(Context,Token,MtkConnInfra,0x80,0x80000000)==STATUS_DEVICE_HARDWARE_ERROR);
    CHECK(Interface->Release(Context,Token)==STATUS_DEVICE_BUSY && DeviceRefs==2);
    BtifGateStuck=0;
    CHECK(Interface->Write(Context,Token,MtkConnInfra,0x80,0x80000000)==STATUS_SUCCESS &&
          Infra[0x90/4]==0x80200000 && !Infra[0xd8/4]);
    Infra[0x228/4]=MAXULONG;
    CHECK(Interface->Release(Context,Token)==STATUS_DEVICE_HARDWARE_ERROR && DeviceRefs==2);
    Infra[0x228/4]=0x80046000;
    CHECK(Interface->Release(Context,Token)==STATUS_SUCCESS && DeviceRefs==1 && Spm[0]==0x2461);
    CHECK(Interface->Release(Context,Token)==STATUS_ACCESS_DENIED && DeviceRefs==1);
    CHECK(Power(PowerDeviceD3,TRUE,STATUS_SUCCESS)==STATUS_SUCCESS && Store->Spm.Suspended);
    CHECK(Interface->Acquire(Context,EmiBase,&Additional)==STATUS_DEVICE_NOT_READY);
    CHECK(Power(PowerDeviceD0,TRUE,STATUS_SUCCESS)==STATUS_SUCCESS && !Store->Spm.Suspended);
    /* The gate is not opened when its parents never became ready. */
    Infra[0x90/4]=0x00200000;Top[0x10/4]=0;Pll[0x340/4]=0;
    CHECK(Interface->Acquire(Context,EmiBase,&Client.Token)==STATUS_SUCCESS && Client.Token!=Token);
    GateWrites=HardwareWrites;
    CHECK(Interface->Write(Context,Client.Token,MtkConnInfra,0x84,0x80000000)==STATUS_SUCCESS &&
          HardwareWrites==GateWrites);
    CHECK(Interface->Write(Context,Client.Token,MtkConnInfra,0x80,0x80000000)==STATUS_ACCESS_DENIED &&
          Infra[0x90/4]==0x00200000);
    CHECK(Interface->Write(Context,Token,MtkConnSpm,0x304,0x16)==STATUS_ACCESS_DENIED);
    /* Surprise removal revokes the live lease and prohibits all MMIO. */
    ULONG Reads2=HardwareReads,Writes2=HardwareWrites;
    CHECK(Pnp(IRP_MN_SURPRISE_REMOVAL,TRUE,STATUS_SUCCESS)==STATUS_SUCCESS && !Enabled[0] && !Enabled[1] && !Enabled[2] && !Enabled[3] && !Enabled[4] && !Enabled[5]);
    CHECK(DeviceRefs==1 && !Store->Spm.ConnToken && MapMask==SPM_MAP_ALL);
    CHECK(Interface->Read(Context,Client.Token,MtkConnSpm,0x304,&Value)==STATUS_DEVICE_REMOVED);
    CHECK(Interface->Write(Context,Client.Token,MtkConnSpm,0x304,0x12)==STATUS_DEVICE_REMOVED);
    CHECK(Interface->Release(Context,Client.Token)==STATUS_DEVICE_REMOVED);
    CHECK(Query(Guid,1,Bytes,(PINTERFACE)&Client.Interface)==STATUS_DEVICE_REMOVED && DeviceRefs==1);
    CHECK(HardwareReads==Reads2 && HardwareWrites==Writes2);
    CHECK(Pnp(IRP_MN_REMOVE_DEVICE,TRUE,STATUS_SUCCESS)==STATUS_SUCCESS && WorkQueued);
    RunWork();CHECK(!Deleted && MapMask==SPM_MAP_ALL);
    Interface->Header.InterfaceDereference(Context);
    RunWork();CHECK(Deleted && !MapMask && !DeviceRefs && Freed==6);
}

static void MfgLease(void) {
    ResetAll();
    CHECK(MtkSpmHostAddDevice(&Driver,&Pdo)==STATUS_SUCCESS);
    MTK_MFG_POWER_INTERFACE Mfg={0};
    const GUID *Guid=&GUID_MTK_MFG_POWER_INTERFACE_V1;
    const USHORT Bytes=sizeof(Mfg);
    CHECK(Query(Guid,1,Bytes,(PINTERFACE)&Mfg)==STATUS_DEVICE_NOT_READY);
    CHECK(Pnp(IRP_MN_START_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS);
    CHECK(Query(Guid,2,Bytes,(PINTERFACE)&Mfg)==STATUS_NOT_SUPPORTED && !DeviceRefs);
    CHECK(Query(Guid,1,Bytes-1,(PINTERFACE)&Mfg)==STATUS_BUFFER_TOO_SMALL && !DeviceRefs);
    CHECK(Query(Guid,1,Bytes,(PINTERFACE)&Mfg)==STATUS_SUCCESS && DeviceRefs==1 &&
        Mfg.Header.Size==Bytes && Mfg.Header.Version==1);
    void *Context=Mfg.Header.Context;
    Mfg.Header.InterfaceReference(Context);
    CHECK(DeviceRefs==2 && Store->Spm.MfgReferences==2);
    Mfg.Header.InterfaceDereference(Context);
    CHECK(DeviceRefs==1 && Store->Spm.MfgReferences==1);
    ULONGLONG Token=0,Additional=0;
    CHECK(Mfg.Acquire(Context,&Token)==STATUS_SUCCESS && Token && DeviceRefs==2);
    CHECK(!HardwareReads && !HardwareWrites && !PmicReads && !PmicWrites);
    CHECK(Mfg.Acquire(Context,&Additional)==STATUS_DEVICE_BUSY && !Additional);
    /* Out-of-bracket access is refused and poisons only the MFG lease. */
    ULONG Value=0;
    CHECK(Mfg.Read32(Context,Token,MtkMfgPowerSpm,0x16c,&Value)==STATUS_ACCESS_DENIED && Store->Spm.MfgQuarantined);
    CHECK(Mfg.Enter(Context,Token)==STATUS_DEVICE_NOT_READY);
    CHECK(Mfg.Release(Context,Token)==STATUS_DEVICE_BUSY && DeviceRefs==2);
    /* The CONN lease stays available to its own client while MFG is poisoned. */
    ConnFixture();
    CONN_CLIENT Conn={0};
    CHECK(Query(&GUID_MTK_CONN_POWER_INTERFACE_V1,1,sizeof(Conn.Interface),(PINTERFACE)&Conn.Interface)==STATUS_SUCCESS);
    CHECK(Conn.Interface.Acquire(Conn.Interface.Header.Context,0x51000000,&Conn.Token)==STATUS_SUCCESS && Conn.Token);
    CHECK(Conn.Interface.Release(Conn.Interface.Header.Context,Conn.Token)==STATUS_SUCCESS);
    Conn.Interface.Header.InterfaceDereference(Conn.Interface.Header.Context);
    ConnModel=0;
    /* A poisoned lease blocks STOP until the provider restarts. */
    CHECK(Pnp(IRP_MN_QUERY_STOP_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_DEVICE_BUSY);
    InlineWork=1;
    CHECK(Pnp(IRP_MN_SURPRISE_REMOVAL,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS && !Store->Spm.MfgToken);
    CHECK(Pnp(IRP_MN_REMOVE_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS && !Deleted);
    /* The poisoned lease retains the provider storage and its mappings. */
    Mfg.Header.InterfaceDereference(Context);
    CHECK(!Deleted && Store->Quarantined && MapMask==SPM_MAP_ALL);

    /* Clean lease: Enter/access/Leave across every region and the PMIC. */
    ResetAll();
    CHECK(MtkSpmHostAddDevice(&Driver,&Pdo)==STATUS_SUCCESS);
    CHECK(Pnp(IRP_MN_START_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS);
    RtlZeroMemory(&Mfg,sizeof(Mfg));
    CHECK(Query(Guid,1,Bytes,(PINTERFACE)&Mfg)==STATUS_SUCCESS);
    Context=Mfg.Header.Context;
    CHECK(Mfg.Acquire(Context,&Token)==STATUS_SUCCESS && Token);
    CHECK(Mfg.Enter(Context,Token+1)==STATUS_ACCESS_DENIED);
    CHECK(Mfg.Enter(Context,Token)==STATUS_SUCCESS);
    CHECK(Store->Spm.AccessThread==MockThreadNow() && Store->Spm.Mutex.Header.SignalState==0);
    CHECK(Mfg.Enter(Context,Token)==STATUS_DEVICE_BUSY); /* recursive mutex, single bracket */
    Regs[0][0x16c/4]=0x11;Regs[1][0x90/4]=0x22;Regs[2][0x10/4]=0x33;Regs[3][0x340/4]=0x44;
    CHECK(Mfg.Read32(Context,Token,MtkMfgPowerSpm,0x16c,&Value)==STATUS_SUCCESS && Value==0x11);
    CHECK(Mfg.Read32(Context,Token,MtkMfgPowerInfra,0x90,&Value)==STATUS_SUCCESS && Value==0x22);
    CHECK(Mfg.Read32(Context,Token,MtkMfgPowerTopckgen,0x10,&Value)==STATUS_SUCCESS && Value==0x33);
    CHECK(Mfg.Read32(Context,Token,MtkMfgPowerApmixed,0x340,&Value)==STATUS_SUCCESS && Value==0x44);
    CHECK(Mfg.Write32(Context,Token,MtkMfgPowerApmixed,0x26c,0x020f0000)==STATUS_SUCCESS && Regs[3][0x26c/4]==0x020f0000);
    CHECK(Mfg.Write32(Context,Token,MtkMfgPowerTopckgen,0x58,0x40000)==STATUS_SUCCESS && Regs[2][0x58/4]==0x40000);
    PmicRegs[0x1526/2]=28;PmicRegs[0x1bf4/2]=40;
    USHORT Word=0;
    CHECK(Mfg.PmicRead16(Context,Token,0x1526,&Word)==STATUS_SUCCESS && Word==28 && PmicReads==1);
    CHECK(Mfg.PmicWrite16(Context,Token,0x1bf4,41)==STATUS_SUCCESS && PmicRegs[0x1bf4/2]==41 && PmicWrites==1);
    /* Exact PRM status mapping, both directions. */
    static const struct {MALI_RESULT Result;NTSTATUS Status;} Map[]={
        {MaliInvalid,STATUS_INVALID_PARAMETER},{MaliUnsupported,STATUS_NOT_SUPPORTED},
        {MaliBusy,STATUS_DEVICE_BUSY},{MaliTimeout,STATUS_IO_TIMEOUT},
        {MaliFault,STATUS_DEVICE_HARDWARE_ERROR},{MaliOffline,STATUS_DEVICE_NOT_READY}};
    for(ULONG I=0;I<sizeof(Map)/sizeof(Map[0]);I++) {
        PmicForce=Map[I].Result;
        CHECK(Mfg.PmicRead16(Context,Token,0x1526,&Word)==Map[I].Status);
        CHECK(Mfg.PmicWrite16(Context,Token,0x1526,28)==Map[I].Status);
    }
    PmicForce=MaliOk;
    CHECK(!Store->Spm.MfgQuarantined);
    /* The provider gate blocks the CONN path for the whole entered bracket. */
    CHECK(Store->Spm.Mutex.Header.SignalState<1);
    Mfg.Leave(Context,Token,FALSE);
    CHECK(!Store->Spm.AccessThread && Store->Spm.Mutex.Header.SignalState==1 && !Store->Spm.MfgQuarantined);
    /* Suspend permits a held, unentered lease; Enter is refused while fenced. */
    CHECK(Power(PowerDeviceD3,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS && Store->Spm.Suspended);
    CHECK(Mfg.Enter(Context,Token)==STATUS_DEVICE_NOT_READY);
    CHECK(Power(PowerDeviceD0,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS);
    /* Bounds, alignment, region and thread checks each poison the lease. */
    CHECK(Mfg.Enter(Context,Token)==STATUS_SUCCESS);
    CHECK(Mfg.Read32(Context,Token,(MTK_MFG_POWER_REGION)4,0,&Value)==STATUS_ACCESS_DENIED && Store->Spm.MfgQuarantined);
    Store->Spm.MfgQuarantined=0;
    CHECK(Mfg.Write32(Context,Token,MtkMfgPowerSpm,4094,0)==STATUS_ACCESS_DENIED && Store->Spm.MfgQuarantined);
    Store->Spm.MfgQuarantined=0;
    CHECK(Mfg.Read32(Context,Token,MtkMfgPowerSpm,4096,&Value)==STATUS_ACCESS_DENIED && Store->Spm.MfgQuarantined);
    Store->Spm.MfgQuarantined=0;
    MockThread=2;
    CHECK(Mfg.Write32(Context,Token,MtkMfgPowerSpm,0,1)==STATUS_ACCESS_DENIED && Store->Spm.MfgQuarantined);
    Store->Spm.MfgQuarantined=0;
    Mfg.Leave(Context,Token,FALSE); /* wrong thread: never releases the gate */
    CHECK(Store->Spm.MfgQuarantined && Store->Spm.AccessThread);
    MockThread=1;Store->Spm.MfgQuarantined=0;
    Mfg.Leave(Context,Token,FALSE);
    CHECK(!Store->Spm.AccessThread && Store->Spm.Mutex.Header.SignalState==1);
    /* A clean lease is given back; a poisoned one is retained. */
    CHECK(Mfg.Release(Context,Token)==STATUS_SUCCESS && DeviceRefs==1 && !Store->Spm.MfgToken);
    CHECK(Mfg.Release(Context,Token)==STATUS_ACCESS_DENIED);
    CHECK(Mfg.Acquire(Context,&Token)==STATUS_SUCCESS && Token);
    CHECK(Mfg.Enter(Context,Token)==STATUS_SUCCESS);
    Mfg.Leave(Context,Token,TRUE);
    CHECK(Store->Spm.MfgQuarantined && !Store->Spm.AccessThread);
    CHECK(Mfg.Enter(Context,Token)==STATUS_DEVICE_NOT_READY);
    CHECK(Mfg.Release(Context,Token)==STATUS_DEVICE_BUSY);
    CHECK(Query(Guid,1,Bytes,(PINTERFACE)&Mfg)==STATUS_DEVICE_NOT_READY); /* no second factory while faulted */
    InlineWork=1;
    CHECK(Pnp(IRP_MN_SURPRISE_REMOVAL,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS);
    CHECK(Mfg.Enter(Context,Token)==STATUS_DEVICE_REMOVED);
    CHECK(Pnp(IRP_MN_REMOVE_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS && !Deleted);
    Mfg.Header.InterfaceDereference(Context);
    CHECK(!Deleted && Store->Quarantined && Store->CleanupStatus==STATUS_DEVICE_BUSY);
}

/* Policy-checked CAM lease: every allowed access, every refusal without MMIO,
   the shared gate with MFG and CONN, and revocation. */
static ULONG CamFailures(MTK_CAM_POWER_INTERFACE *Cam,void *Context,ULONGLONG Token,
    MTK_CAM_POWER_REGION Region,ULONG Offset,ULONG Value,BOOLEAN Write) {
    ULONG Reads=HardwareReads,Writes=HardwareWrites,Out=0;
    NTSTATUS Result=Write?Cam->Write32(Context,Token,Region,Offset,Value):Cam->Read32(Context,Token,Region,Offset,&Out);
    ULONG Bad=Result!=STATUS_ACCESS_DENIED || !Store->Spm.CamQuarantined || HardwareWrites!=Writes ||
        (Reads!=HardwareReads && !(Write && Region==MtkCamPowerSpm && (Offset==0 || Offset==0x35c)));
    Store->Spm.CamQuarantined=0;
    return Bad;
}
static void CamLease(void) {
    ResetAll();
    CHECK(MtkSpmHostAddDevice(&Driver,&Pdo)==STATUS_SUCCESS);
    MTK_CAM_POWER_INTERFACE Cam={0};
    const GUID *Guid=&GUID_MTK_CAM_POWER_INTERFACE_V1;
    const USHORT Bytes=sizeof(Cam);
    CHECK(Query(Guid,1,Bytes,(PINTERFACE)&Cam)==STATUS_DEVICE_NOT_READY && !Cam.Header.Context);
    CHECK(Pnp(IRP_MN_START_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS);
    CHECK(Query(Guid,2,Bytes,(PINTERFACE)&Cam)==STATUS_NOT_SUPPORTED && !DeviceRefs);
    CHECK(Query(Guid,1,Bytes-1,(PINTERFACE)&Cam)==STATUS_BUFFER_TOO_SMALL && !DeviceRefs);
    CHECK(Query(Guid,1,Bytes,0)==STATUS_INVALID_PARAMETER && !DeviceRefs);
    CHECK(Query(Guid,1,Bytes,(PINTERFACE)&Cam)==STATUS_SUCCESS && DeviceRefs==1 &&
        Cam.Header.Size==Bytes && Cam.Header.Version==1);
    void *Context=Cam.Header.Context;
    Cam.Header.InterfaceReference(Context);
    CHECK(DeviceRefs==2 && Store->Spm.CamReferences==2 && !Store->Spm.MfgReferences);
    Cam.Header.InterfaceDereference(Context);
    CHECK(DeviceRefs==1 && Store->Spm.CamReferences==1);
    ULONGLONG Token=0,Additional=0;
    CHECK(Cam.Acquire(Context,0)==STATUS_INVALID_PARAMETER);
    CHECK(Cam.Acquire(Context,&Token)==STATUS_SUCCESS && Token && DeviceRefs==2);
    CHECK(Cam.Acquire(Context,&Additional)==STATUS_DEVICE_BUSY && !Additional);
    CHECK(!HardwareReads && !HardwareWrites);
    /* Out-of-bracket access is refused and poisons only the CAM lease. */
    ULONG Value=0;
    CHECK(Cam.Read32(Context,Token,MtkCamPowerSpm,0x16c,&Value)==STATUS_ACCESS_DENIED && Store->Spm.CamQuarantined);
    CHECK(!HardwareReads && Cam.Enter(Context,Token)==STATUS_DEVICE_NOT_READY);
    CHECK(Cam.Release(Context,Token)==STATUS_DEVICE_BUSY && DeviceRefs==2);
    CHECK(Query(Guid,1,Bytes,(PINTERFACE)&Cam)==STATUS_DEVICE_NOT_READY && DeviceRefs==2);
    /* MFG and CONN stay available to their own clients. */
    MTK_MFG_POWER_INTERFACE Mfg={0};ULONGLONG MfgToken=0;
    CHECK(Query(&GUID_MTK_MFG_POWER_INTERFACE_V1,1,sizeof(Mfg),(PINTERFACE)&Mfg)==STATUS_SUCCESS);
    CHECK(Mfg.Acquire(Mfg.Header.Context,&MfgToken)==STATUS_SUCCESS && Mfg.Enter(Mfg.Header.Context,MfgToken)==STATUS_SUCCESS);
    CHECK(Mfg.Read32(Mfg.Header.Context,MfgToken,MtkMfgPowerSpm,0x16c,&Value)==STATUS_SUCCESS);
    Mfg.Leave(Mfg.Header.Context,MfgToken,FALSE);
    CHECK(!Store->Spm.MfgQuarantined && Mfg.Release(Mfg.Header.Context,MfgToken)==STATUS_SUCCESS);
    Mfg.Header.InterfaceDereference(Mfg.Header.Context);
    ConnFixture();
    CONN_CLIENT Conn={0};
    CHECK(Query(&GUID_MTK_CONN_POWER_INTERFACE_V1,1,sizeof(Conn.Interface),(PINTERFACE)&Conn.Interface)==STATUS_SUCCESS);
    CHECK(Conn.Interface.Acquire(Conn.Interface.Header.Context,0x51000000,&Conn.Token)==STATUS_SUCCESS && Conn.Token);
    CHECK(Conn.Interface.Release(Conn.Interface.Header.Context,Conn.Token)==STATUS_SUCCESS);
    Conn.Interface.Header.InterfaceDereference(Conn.Interface.Header.Context);
    ConnModel=0;
    /* A held or poisoned CAM lease blocks STOP; removal keeps the storage. */
    CHECK(Pnp(IRP_MN_QUERY_STOP_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_DEVICE_BUSY);
    InlineWork=1;
    CHECK(Pnp(IRP_MN_SURPRISE_REMOVAL,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS && !Store->Spm.CamToken && DeviceRefs==1);
    CHECK(Cam.Enter(Context,Token)==STATUS_DEVICE_REMOVED);
    CHECK(Pnp(IRP_MN_REMOVE_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS && !Deleted);
    Cam.Header.InterfaceDereference(Context);
    CHECK(!Deleted && Store->Quarantined && MapMask==SPM_MAP_ALL);

    /* Clean lease: the complete policy inside one bracket. */
    ResetAll();
    CHECK(MtkSpmHostAddDevice(&Driver,&Pdo)==STATUS_SUCCESS);
    CHECK(Pnp(IRP_MN_START_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS);
    RtlZeroMemory(&Cam,sizeof(Cam));
    CHECK(Query(Guid,1,Bytes,(PINTERFACE)&Cam)==STATUS_SUCCESS);
    MTK_CAM_POWER_INTERFACE_V2 CamV2={0};
    const GUID *GuidV2=&GUID_MTK_CAM_POWER_INTERFACE_V2;
    const USHORT CamV2Bytes=sizeof(CamV2);
    CHECK(Query(GuidV2,1,CamV2Bytes,(PINTERFACE)&CamV2)==STATUS_NOT_SUPPORTED && !CamV2.Header.Context);
    CHECK(Query(GuidV2,2,CamV2Bytes-1,(PINTERFACE)&CamV2)==STATUS_BUFFER_TOO_SMALL && !CamV2.Header.Context);
    CHECK(Query(GuidV2,2,CamV2Bytes,(PINTERFACE)&CamV2)==STATUS_SUCCESS &&
        CamV2.Header.Size==CamV2Bytes && CamV2.Header.Version==2);
    Context=Cam.Header.Context;
    CHECK(CamV2.Header.Context==Context &&
        FIELD_OFFSET(MTK_CAM_POWER_INTERFACE_V2,UpdateRawPowerCon)==sizeof(MTK_CAM_POWER_INTERFACE));
    CHECK(Cam.Acquire(Context,&Token)==STATUS_SUCCESS && Token);
    CHECK(CamV2.Acquire(Context,&Additional)==STATUS_DEVICE_BUSY && !Additional);
    CHECK(Cam.Enter(Context,Token+1)==STATUS_ACCESS_DENIED && !Store->Spm.AccessThread && !Store->Spm.CamEntered);
    CHECK(Cam.Enter(Context,Token)==STATUS_SUCCESS);
    CHECK(Store->Spm.AccessThread==MockThreadNow() && Store->Spm.CamEntered && Store->Spm.Mutex.Header.SignalState==0);
    CHECK(Cam.Enter(Context,Token)==STATUS_DEVICE_BUSY);
    CHECK(Cam.Release(Context,Token)==STATUS_DEVICE_BUSY && Store->Spm.CamToken==Token);
    static const struct {MTK_CAM_POWER_REGION Region;ULONG Offset;} Readable[]={
        {MtkCamPowerSpm,0x000},{MtkCamPowerSpm,0x16c},{MtkCamPowerSpm,0x170},{MtkCamPowerSpm,0x354},
        {MtkCamPowerSpm,0x35c},{MtkCamPowerSpm,0x360},{MtkCamPowerSpm,0x364},
        {MtkCamPowerInfra,0x2d0},{MtkCamPowerInfra,0x2ec},
        {MtkCamPowerTopckgen,0x004},{MtkCamPowerTopckgen,0x008},{MtkCamPowerTopckgen,0x030},
        {MtkCamPowerTopckgen,0x050},{MtkCamPowerTopckgen,0x060},{MtkCamPowerTopckgen,0x0b0},{MtkCamPowerTopckgen,0x0c0}};
    for(ULONG I=0;I<sizeof(Readable)/sizeof(Readable[0]);I++) {
        ULONG Reads=HardwareReads;
        Regs[Readable[I].Region][Readable[I].Offset/4]=0xc0de0000u|I;
        CHECK(Cam.Read32(Context,Token,Readable[I].Region,Readable[I].Offset,&Value)==STATUS_SUCCESS &&
            Value==(0xc0de0000u|I) && HardwareReads==Reads+1 && !HardwareWrites);
    }
    static const struct {MTK_CAM_POWER_REGION Region;ULONG Offset;} Unreadable[]={
        {MtkCamPowerSpm,0x304},{MtkCamPowerSpm,0x358},{MtkCamPowerSpm,0x368},{MtkCamPowerSpm,0x35e},
        {MtkCamPowerSpm,0x1000},{MtkCamPowerInfra,0x2d4},{MtkCamPowerInfra,0x2d8},{MtkCamPowerInfra,0x090},
        {MtkCamPowerTopckgen,0x010},{MtkCamPowerTopckgen,0x034},{MtkCamPowerTopckgen,0x0b4},
        {MtkCamPowerApmixed,0x340},{MtkCamPowerApmixed,0x000},{(MTK_CAM_POWER_REGION)4,0}};
    for(ULONG I=0;I<sizeof(Unreadable)/sizeof(Unreadable[0]);I++)
        CHECK(!CamFailures(&Cam,Context,Token,Unreadable[I].Region,Unreadable[I].Offset,0,FALSE));
    CHECK(Cam.Read32(Context,Token,MtkCamPowerSpm,0x16c,0)==STATUS_ACCESS_DENIED && Store->Spm.CamQuarantined);
    Store->Spm.CamQuarantined=0;
    /* SPM register-control key: only the stock form, bit 0 only once. */
    ULONG *Spm=Regs[0],*Infra=Regs[1],*Top=Regs[2];
    Spm[0]=0x2460;
    CHECK(!CamFailures(&Cam,Context,Token,MtkCamPowerSpm,0,0x0b162460,TRUE));
    CHECK(!CamFailures(&Cam,Context,Token,MtkCamPowerSpm,0,0x88162461,TRUE));
    CHECK(!CamFailures(&Cam,Context,Token,MtkCamPowerSpm,0,0x0b162441,TRUE) && Spm[0]==0x2460);
    ULONG Writes=HardwareWrites;
    CHECK(Cam.Write32(Context,Token,MtkCamPowerSpm,0,0x0b162461)==STATUS_SUCCESS && Spm[0]==0x0b162461 && HardwareWrites==Writes+1);
    Spm[0]=0x2461;
    CHECK(Cam.Write32(Context,Token,MtkCamPowerSpm,0,0x0b162461)==STATUS_SUCCESS && HardwareWrites==Writes+1);
    Spm[0]=MAXULONG;
    CHECK(Cam.Write32(Context,Token,MtkCamPowerSpm,0,0x0b16ffff)==STATUS_DEVICE_HARDWARE_ERROR &&
        HardwareWrites==Writes+1 && !Store->Spm.CamQuarantined);
    /* CAM PWR_CON: only the client bits may change; the ack bit is read-only. */
    Spm[0x35c/4]=0x00001112;
    CHECK(Cam.Write32(Context,Token,MtkCamPowerSpm,0x35c,0x00001116)==STATUS_SUCCESS && Spm[0x35c/4]==0x00001116);
    CHECK(Cam.Write32(Context,Token,MtkCamPowerSpm,0x35c,0x0000001f)==STATUS_SUCCESS && Spm[0x35c/4]==0x0000101f);
    Spm[0x35c/4]=0x0000000d;
    CHECK(Cam.Write32(Context,Token,MtkCamPowerSpm,0x35c,0x0000110d)==STATUS_SUCCESS && Spm[0x35c/4]==0x0000010d);
    CHECK(!CamFailures(&Cam,Context,Token,MtkCamPowerSpm,0x35c,0x0000012d,TRUE) && Spm[0x35c/4]==0x0000010d);
    CHECK(!CamFailures(&Cam,Context,Token,MtkCamPowerSpm,0x35c,0x8000010d,TRUE));
    CHECK(!CamFailures(&Cam,Context,Token,MtkCamPowerSpm,0x35c,0x0000030d,TRUE));
    Writes=HardwareWrites;Spm[0x35c/4]=MAXULONG;
    CHECK(Cam.Write32(Context,Token,MtkCamPowerSpm,0x35c,MAXULONG)==STATUS_DEVICE_HARDWARE_ERROR &&
        HardwareWrites==Writes && !Store->Spm.CamQuarantined);
    Spm[0x35c/4]=0x0000010d;
    CHECK(!CamFailures(&Cam,Context,Token,MtkCamPowerSpm,0x360,0x1,TRUE));
    CHECK(!CamFailures(&Cam,Context,Token,MtkCamPowerSpm,0x354,0x1,TRUE));
    CHECK(!CamFailures(&Cam,Context,Token,MtkCamPowerSpm,0x16c,0x1,TRUE));
    {
        ULONG ParentStatus=Spm[0x16c/4],ParentStatus2=Spm[0x170/4];
        ULONG RawReads,RawWrites,RawBefore;
        Spm[0x16c/4]=1u<<23;Spm[0x170/4]=1u<<23;
        Spm[0x360/4]=0x80005112u;
        RawWrites=HardwareWrites;
        CHECK(CamV2.UpdateRawPowerCon(Context,Token,MtkCamRawA,0,1u<<2)==STATUS_SUCCESS &&
            Spm[0x360/4]==0x80005116u && HardwareWrites==RawWrites+1);
        Spm[0x364/4]=0x20005012u;
        RawWrites=HardwareWrites;
        CHECK(CamV2.UpdateRawPowerCon(Context,Token,MtkCamRawB,1u<<4,1u<<8)==STATUS_SUCCESS &&
            Spm[0x364/4]==0x20005102u && HardwareWrites==RawWrites+1);

        RawReads=HardwareReads;RawWrites=HardwareWrites;
        CHECK(CamV2.Write32(Context,Token,MtkCamPowerSpm,0x364,1u<<2)==STATUS_ACCESS_DENIED &&
            Store->Spm.CamQuarantined && HardwareReads==RawReads && HardwareWrites==RawWrites);
        Store->Spm.CamQuarantined=0;
        CHECK(CamV2.UpdateRawPowerCon(Context,Token,(MTK_CAM_RAW_DOMAIN)2,0,1u<<2)==STATUS_ACCESS_DENIED &&
            Store->Spm.CamQuarantined && HardwareReads==RawReads && HardwareWrites==RawWrites);
        Store->Spm.CamQuarantined=0;
        CHECK(CamV2.UpdateRawPowerCon(Context,Token,MtkCamRawA,0,1u<<12)==STATUS_ACCESS_DENIED &&
            Store->Spm.CamQuarantined && HardwareWrites==RawWrites);
        Store->Spm.CamQuarantined=0;
        CHECK(CamV2.UpdateRawPowerCon(Context,Token,MtkCamRawB,0,1u<<20)==STATUS_ACCESS_DENIED &&
            Store->Spm.CamQuarantined && HardwareWrites==RawWrites);
        Store->Spm.CamQuarantined=0;
        CHECK(CamV2.UpdateRawPowerCon(Context,Token,MtkCamRawB,1u<<2,1u<<2)==STATUS_ACCESS_DENIED &&
            Store->Spm.CamQuarantined && HardwareWrites==RawWrites);
        Store->Spm.CamQuarantined=0;

        Spm[0x170/4]=0;
        RawBefore=Spm[0x360/4];RawReads=HardwareReads;RawWrites=HardwareWrites;
        CHECK(CamV2.UpdateRawPowerCon(Context,Token,MtkCamRawA,0,1u<<2)==STATUS_DEVICE_NOT_READY &&
            HardwareReads==RawReads+2 && HardwareWrites==RawWrites &&
            Spm[0x360/4]==RawBefore && !Store->Spm.CamQuarantined);
        Spm[0x16c/4]=ParentStatus;Spm[0x170/4]=ParentStatus2;

        MockThread=2;RawReads=HardwareReads;RawWrites=HardwareWrites;
        CHECK(CamV2.UpdateRawPowerCon(Context,Token,MtkCamRawA,0,1u<<2)==STATUS_ACCESS_DENIED &&
            Store->Spm.CamQuarantined && HardwareReads==RawReads && HardwareWrites==RawWrites);
        MockThread=1;Store->Spm.CamQuarantined=0;
    }
    /* Bus protection: nonzero subsets of the four CAM bits. */
    for(ULONG Offset=0x2d4;Offset<=0x2d8;Offset+=4) {
        for(ULONG Mask=1;Mask<=0xf;Mask++) {
            Writes=HardwareWrites;
            CHECK(Cam.Write32(Context,Token,MtkCamPowerInfra,Offset,Mask)==STATUS_SUCCESS &&
                Infra[Offset/4]==Mask && HardwareWrites==Writes+1);
        }
        CHECK(!CamFailures(&Cam,Context,Token,MtkCamPowerInfra,Offset,0,TRUE));
        CHECK(!CamFailures(&Cam,Context,Token,MtkCamPowerInfra,Offset,0x10,TRUE));
        CHECK(!CamFailures(&Cam,Context,Token,MtkCamPowerInfra,Offset,0x8000000f,TRUE));
    }
    CHECK(!CamFailures(&Cam,Context,Token,MtkCamPowerInfra,0x2dc,1,TRUE));
    CHECK(!CamFailures(&Cam,Context,Token,MtkCamPowerInfra,0x2ec,1,TRUE));
    CHECK(!CamFailures(&Cam,Context,Token,MtkCamPowerInfra,0x2d0,1,TRUE));
    CHECK(!CamFailures(&Cam,Context,Token,MtkCamPowerInfra,0x2d6,1,TRUE));
    /* TOPCKGEN: camera mux/gate fields through the set/clear aliases, and
       only the camera update bits. */
    static const struct {ULONG Offset,Mask;} TopFields[]={
        {0x34,0x008f0000},{0x38,0x008f0000},{0x54,0x87000000},{0x58,0x87000000},
        {0x64,0x00878787},{0x68,0x00878787},{0xb4,0x87870000},{0xb8,0x87870000},
        {0xc4,0x00008787},{0xc8,0x00008787},{0x04,0x00780400},{0x08,0x00007800}};
    for(ULONG I=0;I<sizeof(TopFields)/sizeof(TopFields[0]);I++) {
        ULONG Offset=TopFields[I].Offset,Mask=TopFields[I].Mask;
        Writes=HardwareWrites;
        CHECK(Cam.Write32(Context,Token,MtkCamPowerTopckgen,Offset,Mask)==STATUS_SUCCESS &&
            Top[Offset/4]==Mask && HardwareWrites==Writes+1);
        for(ULONG Bit=0;Bit<32;Bit++) {
            ULONG One=1u<<Bit;
            if(Mask&One) {
                CHECK(Cam.Write32(Context,Token,MtkCamPowerTopckgen,Offset,One)==STATUS_SUCCESS && Top[Offset/4]==One);
            } else {
                CHECK(!CamFailures(&Cam,Context,Token,MtkCamPowerTopckgen,Offset,One,TRUE));
                CHECK(!CamFailures(&Cam,Context,Token,MtkCamPowerTopckgen,Offset,Mask|One,TRUE));
            }
        }
        CHECK(!CamFailures(&Cam,Context,Token,MtkCamPowerTopckgen,Offset,0,TRUE));
    }
    static const ULONG TopRefused[]={0x000,0x010,0x030,0x03c,0x050,0x05c,0x060,0x06c,0x0b0,0x0bc,0x0c0,0x0cc,0x0f4,0x0f8,0x014,0x044,0x048};
    for(ULONG I=0;I<sizeof(TopRefused)/sizeof(TopRefused[0]);I++)
        CHECK(!CamFailures(&Cam,Context,Token,MtkCamPowerTopckgen,TopRefused[I],0x00010000,TRUE));
    CHECK(!CamFailures(&Cam,Context,Token,MtkCamPowerApmixed,0x340,1,TRUE));
    CHECK(!CamFailures(&Cam,Context,Token,MtkCamPowerApmixed,0x26c,0x020f0000,TRUE));
    CHECK(!CamFailures(&Cam,Context,Token,(MTK_CAM_POWER_REGION)4,0x34,0x00010000,TRUE));
    CHECK(!Store->Spm.MfgQuarantined && !Store->Spm.CamQuarantined);
    /* The shared gate: no MFG bracket inside the CAM bracket, no MFG access
       or MFG Leave on the CAM-entered thread. */
    MTK_MFG_POWER_INTERFACE Mfg2={0};ULONGLONG MfgToken2=0;
    CHECK(Query(&GUID_MTK_MFG_POWER_INTERFACE_V1,1,sizeof(Mfg2),(PINTERFACE)&Mfg2)==STATUS_SUCCESS);
    CHECK(Mfg2.Acquire(Mfg2.Header.Context,&MfgToken2)==STATUS_SUCCESS);
    CHECK(Mfg2.Enter(Mfg2.Header.Context,MfgToken2)==STATUS_DEVICE_BUSY && Store->Spm.CamEntered);
    ULONG Reads=HardwareReads;
    CHECK(Mfg2.Read32(Mfg2.Header.Context,MfgToken2,MtkMfgPowerSpm,0x16c,&Value)==STATUS_ACCESS_DENIED &&
        Store->Spm.MfgQuarantined && HardwareReads==Reads);
    Mfg2.Leave(Mfg2.Header.Context,MfgToken2,FALSE);
    CHECK(Store->Spm.AccessThread==MockThreadNow() && Store->Spm.CamEntered && Store->Spm.Mutex.Header.SignalState<1);
    CHECK(!Store->Spm.CamQuarantined);
    /* Wrong thread: refused, and Leave never releases the gate. */
    MockThread=2;
    CHECK(!CamFailures(&Cam,Context,Token,MtkCamPowerInfra,0x2d4,1,TRUE));
    Cam.Leave(Context,Token,FALSE);
    CHECK(Store->Spm.CamQuarantined && Store->Spm.AccessThread && Store->Spm.CamEntered);
    MockThread=1;Store->Spm.CamQuarantined=0;
    Cam.Leave(Context,Token+1,FALSE);
    CHECK(Store->Spm.CamQuarantined && Store->Spm.CamEntered);
    Store->Spm.CamQuarantined=0;
    Cam.Leave(Context,Token,FALSE);
    CHECK(!Store->Spm.AccessThread && !Store->Spm.CamEntered && Store->Spm.Mutex.Header.SignalState==1 && !Store->Spm.CamQuarantined);
    /* CAM accesses are refused while not entered, even on the right thread. */
    CHECK(!CamFailures(&Cam,Context,Token,MtkCamPowerSpm,0x16c,0,FALSE));
    Cam.Leave(Context,Token,FALSE);
    CHECK(Store->Spm.CamQuarantined && Store->Spm.Mutex.Header.SignalState==1);
    Store->Spm.CamQuarantined=0;
    /* Suspend keeps the held, unentered lease; Enter is refused while fenced. */
    CHECK(Power(PowerDeviceD3,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS && Store->Spm.Suspended);
    CHECK(Cam.Enter(Context,Token)==STATUS_DEVICE_NOT_READY);
    CHECK(Power(PowerDeviceD0,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS);
    CHECK(Cam.Enter(Context,Token)==STATUS_SUCCESS);
    CHECK(Power(PowerDeviceD3,FALSE,STATUS_SUCCESS)==STATUS_DEVICE_BUSY && !Store->Spm.Suspended);
    Cam.Leave(Context,Token,FALSE);
    {
        ULONG ReadsBefore=HardwareReads,WritesBefore=HardwareWrites;
        CHECK(CamV2.UpdateRawPowerCon(Context,Token,MtkCamRawA,0,1u<<2)==STATUS_ACCESS_DENIED &&
            Store->Spm.CamQuarantined && HardwareReads==ReadsBefore && HardwareWrites==WritesBefore);
        Store->Spm.CamQuarantined=0;
    }
    CamV2.Header.InterfaceDereference(Context);
    /* A clean lease is given back; a poisoned one is retained. */
    CHECK(DeviceRefs==4 && Cam.Release(Context,Token)==STATUS_SUCCESS && DeviceRefs==3 && !Store->Spm.CamToken);
    CHECK(Cam.Release(Context,Token)==STATUS_ACCESS_DENIED);
    CHECK(Cam.Acquire(Context,&Additional)==STATUS_SUCCESS && Additional && Additional!=Token);
    Token=Additional;
    CHECK(Cam.Enter(Context,Token)==STATUS_SUCCESS);
    Cam.Leave(Context,Token,TRUE);
    CHECK(Store->Spm.CamQuarantined && !Store->Spm.AccessThread && !Store->Spm.CamEntered);
    CHECK(Cam.Enter(Context,Token)==STATUS_DEVICE_NOT_READY);
    CHECK(Cam.Release(Context,Token)==STATUS_DEVICE_BUSY);
    CHECK(Query(Guid,1,Bytes,(PINTERFACE)&Cam)==STATUS_DEVICE_NOT_READY);
    /* Removal revokes both the poisoned MFG token and the poisoned CAM token. */
    InlineWork=1;
    CHECK(Pnp(IRP_MN_SURPRISE_REMOVAL,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS);
    CHECK(!Store->Spm.CamToken && !Store->Spm.MfgToken && DeviceRefs==2);
    CHECK(Cam.Enter(Context,Token)==STATUS_DEVICE_REMOVED && Cam.Release(Context,Token)==STATUS_ACCESS_DENIED);
    CHECK(Pnp(IRP_MN_REMOVE_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS && !Deleted);
    Mfg2.Header.InterfaceDereference(Mfg2.Header.Context);
    Cam.Header.InterfaceDereference(Context);
    CHECK(!Deleted && Store->Quarantined && Store->CleanupStatus==STATUS_DEVICE_BUSY);

    /* A clean, unpoisoned lease revoked by removal lets the device go. */
    ResetAll();
    CHECK(MtkSpmHostAddDevice(&Driver,&Pdo)==STATUS_SUCCESS);
    CHECK(Pnp(IRP_MN_START_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS);
    RtlZeroMemory(&Cam,sizeof(Cam));
    CHECK(Query(Guid,1,Bytes,(PINTERFACE)&Cam)==STATUS_SUCCESS);
    Context=Cam.Header.Context;
    CHECK(Cam.Acquire(Context,&Token)==STATUS_SUCCESS && DeviceRefs==2);
    CHECK(Pnp(IRP_MN_QUERY_REMOVE_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_DEVICE_BUSY);
    CHECK(Pnp(IRP_MN_SURPRISE_REMOVAL,TRUE,STATUS_SUCCESS)==STATUS_SUCCESS && !Enabled[2] && !Enabled[3] && !Enabled[4] && !Enabled[5]);
    CHECK(!Store->Spm.CamToken && DeviceRefs==1 && MapMask==SPM_MAP_ALL);
    CHECK(Cam.Acquire(Context,&Additional)==STATUS_DEVICE_REMOVED);
    CHECK(Pnp(IRP_MN_REMOVE_DEVICE,TRUE,STATUS_SUCCESS)==STATUS_SUCCESS && WorkQueued);
    RunWork();CHECK(!Deleted && MapMask==SPM_MAP_ALL);
    Cam.Header.InterfaceDereference(Context);
    RunWork();CHECK(Deleted && !MapMask && !DeviceRefs && Freed==6);
}

static void VcodecLease(void) {
    MTK_VCODEC_POWER_INTERFACE V={0};
    ULONGLONG Token=0,Other=0;
    ULONG Word=0;
    const GUID *Guid=&GUID_MTK_VCODEC_POWER_INTERFACE_V1;
    ResetAll();AddAndStart();
    CHECK(Query(Guid,4,sizeof(V),(PINTERFACE)&V)==STATUS_NOT_SUPPORTED);
    CHECK(Query(Guid,1,sizeof(V)-1,(PINTERFACE)&V)==STATUS_BUFFER_TOO_SMALL);
    CHECK(Query(Guid,1,sizeof(V),(PINTERFACE)&V)==STATUS_SUCCESS && DeviceRefs==1);
    void *Context=V.Header.Context;
    CHECK(V.Acquire(Context,&Token)==STATUS_SUCCESS && Token && DeviceRefs==2);
    CHECK(V.Acquire(Context,&Other)==STATUS_DEVICE_BUSY && !Other);
    CHECK(V.Enter(Context,Token+1)==STATUS_ACCESS_DENIED);
    CHECK(V.Enter(Context,Token)==STATUS_SUCCESS);
    Regs[0][0x16c/4]=1u<<21;Regs[0][0x170/4]=0;
    Regs[0][0x354/4]=0xd;
    CHECK(V.ParentGet(Context,Token)==STATUS_DEVICE_NOT_READY && !HardwareWrites);
    Regs[0][0x170/4]=1u<<21;
    CHECK(V.ParentGet(Context,Token)==STATUS_SUCCESS);
    CHECK(V.ParentGet(Context,Token)==STATUS_DEVICE_BUSY);
    CHECK(V.SetVcoreFloor(Context,Token,550000)==STATUS_NOT_SUPPORTED && !HardwareWrites);
    CHECK(V.SetVcoreFloor(Context,Token,0)==STATUS_SUCCESS);
    Regs[0][0x340/4]=0x1000;
    CHECK(V.Write32(Context,Token,MtkVcodecPowerSpm,0x340,0x100)==STATUS_SUCCESS);
    CHECK(V.Read32(Context,Token,MtkVcodecPowerSpm,0x340,&Word)==STATUS_SUCCESS && Word==0x1100);
    CHECK(V.Write32(Context,Token,MtkVcodecPowerInfra,0x2d4,1u<<24)==STATUS_SUCCESS);
    CHECK(V.Write32(Context,Token,MtkVcodecPowerTopckgen,0xf8,0x8000)==STATUS_SUCCESS);
    CHECK(V.Write32(Context,Token,MtkVcodecPowerTopckgen,8,1u<<26)==STATUS_SUCCESS);
    V.Leave(Context,Token,FALSE);
    CHECK(MtkSpmSuspend(Context)==STATUS_DEVICE_BUSY && V.Release(Context,Token)==STATUS_DEVICE_BUSY);
    CHECK(V.Enter(Context,Token)==STATUS_SUCCESS && V.ParentPut(Context,Token)==STATUS_SUCCESS);
    V.Leave(Context,Token,FALSE);
    CHECK(V.Release(Context,Token)==STATUS_SUCCESS && DeviceRefs==1);
    CHECK(V.Acquire(Context,&Other)==STATUS_SUCCESS && Other && Other!=Token);
    CHECK(V.Enter(Context,Other)==STATUS_SUCCESS && V.ParentGet(Context,Other)==STATUS_SUCCESS);
    ULONG Writes=HardwareWrites;
    CHECK(V.Write32(Context,Other,MtkVcodecPowerInfra,0x2d8,1)==STATUS_ACCESS_DENIED && HardwareWrites==Writes);
    V.Leave(Context,Other,TRUE);
    CHECK(Store->Spm.VcodecQuarantined && !Store->Spm.CamQuarantined && !Store->Spm.MfgQuarantined);
    CHECK(Pnp(IRP_MN_SURPRISE_REMOVAL,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS && !Enabled[3] &&
        !Store->Spm.VcodecToken && !Store->Spm.VcodecParent && DeviceRefs==1);
    CHECK(Pnp(IRP_MN_REMOVE_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS);
    V.Header.InterfaceDereference(Context);
    RunWork();CHECK(!Deleted && Store->Quarantined && Store->CleanupStatus==STATUS_DEVICE_BUSY && !DeviceRefs);
    /* A clean client releases its parent before the provider goes away. */
    ResetAll();AddAndStart();RtlZeroMemory(&V,sizeof(V));
    CHECK(Query(Guid,1,sizeof(V),(PINTERFACE)&V)==STATUS_SUCCESS);
    Context=V.Header.Context;
    CHECK(V.Acquire(Context,&Token)==STATUS_SUCCESS);
    CHECK(Pnp(IRP_MN_SURPRISE_REMOVAL,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS && !Store->Spm.VcodecToken);
    CHECK(V.Enter(Context,Token)==STATUS_DEVICE_REMOVED);
    CHECK(Pnp(IRP_MN_REMOVE_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS);
    V.Header.InterfaceDereference(Context);
    RunWork();CHECK(Deleted && !MapMask && !DeviceRefs && Freed==6);
}

static void VcodecClockInterface(void) {
    const GUID *Guid=&GUID_MTK_VCODEC_POWER_INTERFACE_V1;
    MTK_VCODEC_POWER_INTERFACE V={0};
    ULONGLONG Token=0;
    ULONG Value=0, Writes=0;
    ResetAll();AddAndStart();
    CHECK(Query(Guid,2,sizeof(V),(PINTERFACE)&V)==STATUS_SUCCESS && V.Header.Version==2);
    PVOID Context=V.Header.Context;
    CHECK(V.Acquire(Context,&Token)==STATUS_SUCCESS && V.Enter(Context,Token)==STATUS_SUCCESS);
    Regs[0][0x16c/4]=Regs[0][0x170/4]=1u<<21;
    Regs[0][0x354/4]=0xd;
    CHECK(V.ParentGet(Context,Token)==STATUS_SUCCESS);
    Regs[3][0x340/4]=0xff800001;
    Regs[3][0x344/4]=0x150000;
    Regs[3][0x34c/4]=1;
    CHECK(V.Read32(Context,Token,MtkVcodecPowerApmixed,0x340,&Value)==STATUS_SUCCESS && Value==0xff800001);
    CHECK(V.Read32(Context,Token,MtkVcodecPowerApmixed,0x344,&Value)==STATUS_SUCCESS && Value==0x150000);
    CHECK(V.Read32(Context,Token,MtkVcodecPowerApmixed,0x34c,&Value)==STATUS_SUCCESS && Value==1);
    CHECK(V.Write32(Context,Token,MtkVcodecPowerTopckgen,0xf4,0x400)==STATUS_DEVICE_BUSY && !HardwareWrites);
    Regs[2][0xf0/4]=0x8000;
    CHECK(V.Write32(Context,Token,MtkVcodecPowerTopckgen,0xf8,0xf00)==STATUS_SUCCESS);
    CHECK(V.Write32(Context,Token,MtkVcodecPowerTopckgen,0xf4,0x400)==STATUS_SUCCESS);
    CHECK(V.Write32(Context,Token,MtkVcodecPowerTopckgen,0x8,1u<<26)==STATUS_SUCCESS);
    Writes=HardwareWrites;
    CHECK(V.Write32(Context,Token,MtkVcodecPowerTopckgen,0xf4,2)==STATUS_DEVICE_BUSY && HardwareWrites==Writes);
    CHECK(V.Write32(Context,Token,MtkVcodecPowerTopckgen,0xf8,0x8400)==STATUS_ACCESS_DENIED && HardwareWrites==Writes);
    CHECK(V.Write32(Context,Token,MtkVcodecPowerApmixed,0x344,0)==STATUS_ACCESS_DENIED && HardwareWrites==Writes);
    V.Leave(Context,Token,TRUE);
    V.Header.InterfaceDereference(Context);
}

static void AddDvfsrcResource(void) {
    CM_PARTIAL_RESOURCE_LIST *A=&RawList.List.List[0].PartialResourceList;
    CM_PARTIAL_RESOURCE_LIST *B=&TranslatedList.List.List[0].PartialResourceList;
    A->Count=B->Count=MTK_SPM_REGIONS;
    CM_PARTIAL_RESOURCE_DESCRIPTOR *R=Entry(TRUE,MTK_SPM_DVFSRC_REGION);
    R->Type=CmResourceTypeMemory;
    R->ShareDisposition=CmResourceShareDeviceExclusive;
    R->Flags=CM_RESOURCE_MEMORY_READ_WRITE;
    R->u.Memory.Start.QuadPart=MTK_DVFSRC_BASE;
    R->u.Memory.Length=MTK_DVFSRC_BYTES;
    *Entry(FALSE,MTK_SPM_DVFSRC_REGION)=*R;
}

static void VcodecGceInterface(void) {
    const GUID *Guid=&GUID_MTK_VCODEC_POWER_INTERFACE_V1;
    MTK_VCODEC_POWER_INTERFACE Legacy={0};
    MTK_VCODEC_POWER_GCE_INTERFACE Gce={0};
    ULONGLONG Token=0;
    ULONG Value=0,Writes=0,Reads=0;
    ResetAll();AddAndStart();
    CHECK(FIELD_OFFSET(MTK_VCODEC_POWER_GCE_INTERFACE,Codec)==0 &&
          sizeof(Gce)>sizeof(Legacy));
    CHECK(Query(Guid,1,sizeof(Legacy),(PINTERFACE)&Legacy)==STATUS_SUCCESS &&
          Legacy.Header.Size==sizeof(Legacy) && Legacy.Header.Version==1);
    Legacy.Header.InterfaceDereference(Legacy.Header.Context);
    RtlZeroMemory(&Legacy,sizeof(Legacy));
    CHECK(Query(Guid,2,sizeof(Legacy),(PINTERFACE)&Legacy)==STATUS_SUCCESS &&
          Legacy.Header.Size==sizeof(Legacy) && Legacy.Header.Version==2);
    Legacy.Header.InterfaceDereference(Legacy.Header.Context);
    CHECK(Query(Guid,3,sizeof(Legacy),(PINTERFACE)&Gce)==STATUS_BUFFER_TOO_SMALL && !DeviceRefs);
    CHECK(Query(Guid,3,sizeof(Gce)-1,(PINTERFACE)&Gce)==STATUS_BUFFER_TOO_SMALL && !DeviceRefs);
    CHECK(Query(Guid,4,sizeof(Gce),(PINTERFACE)&Gce)==STATUS_NOT_SUPPORTED && !DeviceRefs);
    CHECK(Query(Guid,3,sizeof(Gce),(PINTERFACE)&Gce)==STATUS_SUCCESS && DeviceRefs==1);
    CHECK((PVOID)&Gce.Codec==(PVOID)&Gce && Gce.Codec.Header.Size==sizeof(Gce) &&
          Gce.Codec.Header.Version==MTK_VCODEC_POWER_GCE_VERSION && Gce.SetGceClocks);
    PVOID Context=Gce.Codec.Header.Context;
    CHECK(Gce.Codec.Acquire(Context,&Token)==STATUS_SUCCESS && Token);
    CHECK(Gce.Codec.Enter(Context,Token)==STATUS_SUCCESS);
    Regs[0][0x16c/4]=Regs[0][0x170/4]=1u<<21;
    Regs[0][0x354/4]=0xd;
    Regs[1][0x90/4]=1u<<8; /* bit 27 was already ungated before this lease */
    CHECK((Regs[1][0x90/4]&VCODEC_GCE_GATE_MASK)==(1u<<8));
    CHECK(Gce.Codec.ParentGet(Context,Token)==STATUS_SUCCESS);
    Regs[3][0x340/4]=0xff800001;
    CHECK(Gce.Codec.Read32(Context,Token,MtkVcodecPowerApmixed,0x340,&Value)==STATUS_SUCCESS &&
          Value==0xff800001); /* V3 retains V2 clock permissions */

    GceClearStuck=1;Writes=HardwareWrites;
    CHECK(Gce.SetGceClocks(Context,Token,TRUE)==STATUS_DEVICE_HARDWARE_ERROR &&
          HardwareWrites==Writes+2 && Regs[1][0x90/4]==(1u<<8));
    CHECK(!Store->Spm.VcodecGceActive && !Store->Spm.VcodecGceSaved && !Store->Spm.VcodecQuarantined);
    GceClearStuck=0;Writes=HardwareWrites;
    CHECK(Gce.SetGceClocks(Context,Token,TRUE)==STATUS_SUCCESS &&
          HardwareWrites==Writes+1 && Regs[1][0x90/4]==0 &&
          Store->Spm.VcodecGceActive && Store->Spm.VcodecGceSaved==(1u<<8));
    Writes=HardwareWrites;
    CHECK(Gce.SetGceClocks(Context,Token,TRUE)==STATUS_SUCCESS && HardwareWrites==Writes);
    CHECK(Gce.Codec.ParentPut(Context,Token)==STATUS_DEVICE_BUSY);
    Gce.Codec.Leave(Context,Token,FALSE);
    CHECK(Gce.Codec.Release(Context,Token)==STATUS_DEVICE_BUSY);
    CHECK(Gce.Codec.Enter(Context,Token)==STATUS_SUCCESS);
    CHECK(Gce.SetGceClocks(Context,Token,FALSE)==STATUS_SUCCESS &&
          Regs[1][0x90/4]==(1u<<8) && !Store->Spm.VcodecGceActive && !Store->Spm.VcodecGceSaved);
    CHECK(Gce.Codec.ParentPut(Context,Token)==STATUS_SUCCESS);
    Gce.Codec.Leave(Context,Token,FALSE);
    CHECK(Gce.Codec.Release(Context,Token)==STATUS_SUCCESS);
    Gce.Codec.Header.InterfaceDereference(Context);
    CHECK(Pnp(IRP_MN_REMOVE_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS && WorkQueued);
    RunWork();CHECK(Deleted && !MapMask && !DeviceRefs);

    /* If the write cannot be confirmed and the snapshot cannot be restored,
       poison the lease. Withdrawal then revokes it without a late MMIO cleanup. */
    ResetAll();AddAndStart();RtlZeroMemory(&Gce,sizeof(Gce));Token=0;
    CHECK(Query(Guid,3,sizeof(Gce),(PINTERFACE)&Gce)==STATUS_SUCCESS);
    Context=Gce.Codec.Header.Context;
    CHECK(Gce.Codec.Acquire(Context,&Token)==STATUS_SUCCESS &&
          Gce.Codec.Enter(Context,Token)==STATUS_SUCCESS);
    Regs[0][0x16c/4]=Regs[0][0x170/4]=1u<<21;
    Regs[0][0x354/4]=0xd;
    Regs[1][0x90/4]=1u<<8;
    CHECK(Gce.Codec.ParentGet(Context,Token)==STATUS_SUCCESS);
    GceReadCount=0;GceReadFailAt=2;GceSetStuck=1;
    CHECK(Gce.SetGceClocks(Context,Token,TRUE)==STATUS_DEVICE_HARDWARE_ERROR &&
          Store->Spm.VcodecQuarantined && !Store->Spm.VcodecGceActive &&
          Regs[1][0x90/4]==0);
    Gce.Codec.Leave(Context,Token,TRUE);
    Reads=HardwareReads;Writes=HardwareWrites;
    CHECK(Pnp(IRP_MN_SURPRISE_REMOVAL,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS &&
          !Store->Spm.VcodecToken && !Store->Spm.VcodecParent &&
          !Store->Spm.VcodecGceSaved && !Store->Spm.VcodecGceActive);
    CHECK(HardwareReads==Reads && HardwareWrites==Writes);
    CHECK(Gce.SetGceClocks(Context,Token,FALSE)==STATUS_DEVICE_REMOVED &&
          HardwareReads==Reads && HardwareWrites==Writes);
    CHECK(Pnp(IRP_MN_REMOVE_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS);
    Gce.Codec.Header.InterfaceDereference(Context);
    RunWork();CHECK(!Deleted && Store->Quarantined && Store->CleanupStatus==STATUS_DEVICE_BUSY && !DeviceRefs);
}

static void VcodecVcoreLease(void) {
    MTK_VCODEC_POWER_INTERFACE V={0};
    ULONGLONG Token=0;
    ResetAll();
    AddDvfsrcResource();
    CHECK(MtkSpmHostAddDevice(&Driver,&Pdo)==STATUS_SUCCESS);
    CHECK(Pnp(IRP_MN_START_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS);
    CHECK(MapMask==(SPM_MAP_ALL|(1u<<MTK_SPM_DVFSRC_REGION)) && !HardwareReads && !HardwareWrites);
    CHECK(Query(&GUID_MTK_VCODEC_POWER_INTERFACE_V1,1,sizeof(V),(PINTERFACE)&V)==STATUS_SUCCESS);
    PVOID Context=V.Header.Context;
    CHECK(V.Acquire(Context,&Token)==STATUS_SUCCESS && V.Enter(Context,Token)==STATUS_SUCCESS);
    Regs[0][0x16c/4]=Regs[0][0x170/4]=1u<<21;
    Regs[0][0x354/4]=0xd;
    CHECK(V.ParentGet(Context,Token)==STATUS_SUCCESS);
    ULONG *D=Regs[MTK_SPM_DVFSRC_REGION];
    const ULONG Original=0x12345013;
    D[MTK_DVFSRC_SW_REQ/4]=Original;
    D[MTK_DVFSRC_LEVEL/4]=1u<<19;
    CHECK(V.SetVcoreFloor(Context,Token,600000)==STATUS_DEVICE_NOT_READY && !HardwareWrites);
    Regs[0][MTK_SPM_DVFS_MISC/4]=MTK_SPM_DVFSRC_ENABLED;
    D[MTK_DVFSRC_BASIC_CONTROL/4]=MTK_DVFSRC_FORCED;
    CHECK(V.SetVcoreFloor(Context,Token,600000)==STATUS_DEVICE_NOT_READY && !HardwareWrites);
    D[MTK_DVFSRC_BASIC_CONTROL/4]=0;
    CHECK(V.SetVcoreFloor(Context,Token,725001)==STATUS_NOT_SUPPORTED && !HardwareWrites);
    CHECK(V.SetVcoreFloor(Context,Token,650001)==STATUS_SUCCESS && Store->Spm.VcoreHeld);
    CHECK(DvfsStalls>=2 && D[MTK_DVFSRC_SW_REQ/4]==((Original&~MTK_DVFSRC_VCORE_MASK)|0x30u));
    CHECK(V.ParentPut(Context,Token)==STATUS_DEVICE_BUSY);
    /* Changing the floor cannot undercut the inherited AP vote. Preserve
       a DRAM field change while restoring only the codec's vote. */
    CHECK(V.SetVcoreFloor(Context,Token,550000)==STATUS_SUCCESS);
    CHECK(D[MTK_DVFSRC_SW_REQ/4]==Original);
    D[MTK_DVFSRC_SW_REQ/4]^=0x1000;
    CHECK(V.SetVcoreFloor(Context,Token,0)==STATUS_SUCCESS && !Store->Spm.VcoreHeld);
    CHECK(D[MTK_DVFSRC_SW_REQ/4]==(Original^0x1000));
    DvfsStuckSelector=3;
    CHECK(V.SetVcoreFloor(Context,Token,725000)==STATUS_IO_TIMEOUT &&
          !Store->Spm.VcoreHeld && !Store->Spm.VcodecQuarantined);
    CHECK(D[MTK_DVFSRC_SW_REQ/4]==(Original^0x1000) && DvfsStalls>=1000);
    CHECK(V.ParentPut(Context,Token)==STATUS_SUCCESS);
    V.Leave(Context,Token,FALSE);
    CHECK(V.Release(Context,Token)==STATUS_SUCCESS);
    V.Header.InterfaceDereference(Context);
    CHECK(Pnp(IRP_MN_STOP_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS && !MapMask);

    ResetAll();
    AddDvfsrcResource();
    MapFail=MTK_SPM_REGIONS;
    CHECK(MtkSpmHostAddDevice(&Driver,&Pdo)==STATUS_SUCCESS);
    CHECK(Pnp(IRP_MN_START_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS);
    CHECK(Store->Spm.Started && MapMask==SPM_MAP_ALL && !UnmapCalls);
    CHECK(Query(&GUID_MTK_VCODEC_POWER_INTERFACE_V1,1,sizeof(V),(PINTERFACE)&V)==STATUS_SUCCESS);
    Context=V.Header.Context;
    CHECK(V.Acquire(Context,&Token)==STATUS_SUCCESS && V.Enter(Context,Token)==STATUS_SUCCESS);
    Regs[0][0x16c/4]=Regs[0][0x170/4]=1u<<21;
    Regs[0][0x354/4]=0xd;
    CHECK(V.ParentGet(Context,Token)==STATUS_SUCCESS);
    CHECK(V.SetVcoreFloor(Context,Token,600000)==STATUS_NOT_SUPPORTED && !HardwareWrites);
    CHECK(V.ParentPut(Context,Token)==STATUS_SUCCESS);
    V.Leave(Context,Token,FALSE);
    CHECK(V.Release(Context,Token)==STATUS_SUCCESS);
    V.Header.InterfaceDereference(Context);
    CHECK(Pnp(IRP_MN_STOP_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS && !MapMask);

    /* An appended device-owned page must not expand the older MFG ABI. */
    ResetAll();
    AddDvfsrcResource();
    CHECK(MtkSpmHostAddDevice(&Driver,&Pdo)==STATUS_SUCCESS);
    CHECK(Pnp(IRP_MN_START_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS);
    MTK_MFG_POWER_INTERFACE Mfg={0};
    CHECK(Query(&GUID_MTK_MFG_POWER_INTERFACE_V1,1,sizeof(Mfg),(PINTERFACE)&Mfg)==STATUS_SUCCESS);
    CHECK(Mfg.Acquire(Mfg.Header.Context,&Token)==STATUS_SUCCESS);
    CHECK(Mfg.Enter(Mfg.Header.Context,Token)==STATUS_SUCCESS);
    ULONG Value=0;
    CHECK(Mfg.Read32(Mfg.Header.Context,Token,(MTK_MFG_POWER_REGION)MTK_SPM_DVFSRC_REGION,
                     MTK_DVFSRC_SW_REQ,&Value)==STATUS_ACCESS_DENIED);
    CHECK(Mfg.Write32(Mfg.Header.Context,Token,(MTK_MFG_POWER_REGION)MTK_SPM_DVFSRC_REGION,
                      MTK_DVFSRC_SW_REQ,0)==STATUS_ACCESS_DENIED);
    CHECK(!HardwareReads && !HardwareWrites);
    Mfg.Leave(Mfg.Header.Context,Token,FALSE);
}

typedef struct {MTK_MD_POWER_INTERFACE Interface;ULONGLONG Token;} MD_CLIENT;
static NTSTATUS MdRead(MD_CLIENT *C,MTK_MD_POWER_REGION Region,ULONG Offset,ULONG *Value) {
    return C->Interface.Read(C->Interface.Header.Context,C->Token,Region,Offset,Value);
}
static NTSTATUS MdWrite(MD_CLIENT *C,MTK_MD_POWER_REGION Region,ULONG Offset,ULONG Value) {
    return C->Interface.Write(C->Interface.Header.Context,C->Token,Region,Offset,Value);
}
#define MD_STEP(Expression) do { NTSTATUS Step=(Expression);if(Step!=STATUS_SUCCESS)return Step; } while(0)
static NTSTATUS MdPoll(MD_CLIENT *C,MTK_MD_POWER_REGION Region,ULONG Offset,ULONG Expected) {
    for(ULONG Try=0;Try<4;Try++) {
        ULONG Value=0;MD_STEP(MdRead(C,Region,Offset,&Value));
        if(Value==Expected)return STATUS_SUCCESS;
    }
    return STATUS_IO_TIMEOUT;
}
static NTSTATUS MdPowerOn(MD_CLIENT *C) {
    ULONG Value=0;
    /* srclken_o1_on; md1_topclkgen_on is bypassed (TOP_CLK_GEN_ON). */
    MD_STEP(MdRead(C,MtkMdPowerSpm,0x000,&Value));
    MD_STEP(MdWrite(C,MtkMdPowerSpm,0x000,0x0b160000|Value|1u));
    MD_STEP(MdWrite(C,MtkMdPowerSpm,0x008,0x00200000));
    /* scpsys_md_power_on: buck isolation down, RST_B before PWR_ON, ack,
       bus protection cleared from the last step back to the first. */
    MD_STEP(MdWrite(C,MtkMdPowerSpm,0x398,0));
    MD_STEP(MdRead(C,MtkMdPowerSpm,0x300,&Value));
    Value=(Value&0x5u)|0x1u;MD_STEP(MdWrite(C,MtkMdPowerSpm,0x300,Value));
    Value|=0x4u;MD_STEP(MdWrite(C,MtkMdPowerSpm,0x300,Value));
    MD_STEP(MdPoll(C,MtkMdPowerSpm,0x16c,1));
    MD_STEP(MdWrite(C,MtkMdPowerInfra,0xb88,0x8401));
    MD_STEP(MdWrite(C,MtkMdPowerInfra,0x2a4,0x80));
    /* ccif_set_clk_on, the DPMAIF clock and dpmaif_late_init routing. */
    MD_STEP(MdWrite(C,MtkMdPowerInfra,0x08c,0x04803000));
    MD_STEP(MdWrite(C,MtkMdPowerInfra,0x0c4,0x20000400));
    MD_STEP(MdWrite(C,MtkMdPowerTopckgen,0x0e8,0x80000000));
    MD_STEP(MdWrite(C,MtkMdPowerTopckgen,0x008,1u<<24));
    MD_STEP(MdWrite(C,MtkMdPowerInfra,0x0c4,0x04000000));
    MD_STEP(MdRead(C,MtkMdPowerInfra,0xc00,&Value));
    MD_STEP(MdWrite(C,MtkMdPowerInfra,0xc00,(Value|0x3000u)&~0x2000u));
    return STATUS_SUCCESS;
}
static NTSTATUS MdHifReset(MD_CLIENT *C) {
    /* dpmaif_hw_reset (AO, then PD) and ccci_reset_ccif_hw (CCIF0). */
    MD_STEP(MdWrite(C,MtkMdPowerInfra,0x140,1u<<6));
    MD_STEP(MdWrite(C,MtkMdPowerInfra,0x144,1u<<6));
    MD_STEP(MdWrite(C,MtkMdPowerInfra,0x150,1u<<2));
    MD_STEP(MdWrite(C,MtkMdPowerInfra,0x154,1u<<2));
    MD_STEP(MdWrite(C,MtkMdPowerInfra,0x150,1u<<8));
    MD_STEP(MdWrite(C,MtkMdPowerInfra,0x154,1u<<8));
    return STATUS_SUCCESS;
}
static NTSTATUS MdPowerOff(MD_CLIENT *C) {
    ULONG Value=0;
    MD_STEP(MdWrite(C,MtkMdPowerInfra,0x0c0,0x04000000));
    MD_STEP(MdWrite(C,MtkMdPowerTopckgen,0x0e4,0x80000000));
    MD_STEP(MdWrite(C,MtkMdPowerTopckgen,0x008,1u<<24));
    MD_STEP(MdWrite(C,MtkMdPowerInfra,0x088,0x04803000));
    MD_STEP(MdWrite(C,MtkMdPowerInfra,0x0c0,0x20000400));
    /* scpsys_md_power_off: protection in step order with acks, PWR_ON off,
       ack, isolation up before RST_B. */
    MD_STEP(MdWrite(C,MtkMdPowerInfra,0x2a0,0x80));
    MD_STEP(MdPoll(C,MtkMdPowerInfra,0x228,0x80));
    MD_STEP(MdWrite(C,MtkMdPowerInfra,0xb84,0x8401));
    MD_STEP(MdPoll(C,MtkMdPowerInfra,0xb90,0x8401));
    MD_STEP(MdRead(C,MtkMdPowerSpm,0x300,&Value));
    Value&=0x5u;Value&=~0x4u;MD_STEP(MdWrite(C,MtkMdPowerSpm,0x300,Value));
    MD_STEP(MdPoll(C,MtkMdPowerSpm,0x16c,0));
    MD_STEP(MdWrite(C,MtkMdPowerSpm,0x398,0x3));
    Value&=~0x1u;MD_STEP(MdWrite(C,MtkMdPowerSpm,0x300,Value));
    /* srclken_o1 released; md1_topclkgen_off is bypassed (TOP_CLK_GEN_ON). */
    MD_STEP(MdWrite(C,MtkMdPowerSpm,0x008,0));
    return STATUS_SUCCESS;
}
/* MD-only registers get explicit values; registers shared with the CONN
   lease keep their CONN fixture bits and gain the MD bits. */
static void MdFixture(void) {
    MdModel=1;
    ULONG *Spm=Regs[0],*Infra=Regs[1],*Top=Regs[2];
    Spm[0]=0x2460;Spm[0x008/4]=0x8a5a5a5a;Spm[0x300/4]=0xa5a50012;Spm[0x398/4]=0xf0f0f0f3;
    Spm[0x16c/4]&=~1u;Spm[0x170/4]&=~1u;
    Infra[0x220/4]|=0x80;Infra[0x228/4]|=0x80;Infra[0x0c8/4]|=0x24000400;
    Infra[0xb80/4]=Infra[0xb90/4]=0x12348401;Infra[0x094/4]=0x84803000;Infra[0xc00/4]=0x00002005;
    Top[0]=0x00000f00;Top[0xe0/4]=0x81010101;
}
static int MdFixtureRestored(void) {
    ULONG *Spm=Regs[0],*Infra=Regs[1],*Top=Regs[2];
    return Spm[0]==0x2461 && Spm[0x008/4]==0x8a5a5a5a && Spm[0x300/4]==0xa5a50012 &&
        Spm[0x16c/4]==0x00200000 && Spm[0x170/4]==0x00400000 && Spm[0x398/4]==0xf0f0f0f3 &&
        Infra[0x220/4]==0x80046080 && Infra[0x228/4]==0x80046080 && Infra[0xb80/4]==0x12348401 &&
        Infra[0xb90/4]==0x12348401 && Infra[0x094/4]==0x84803000 && Infra[0x0c8/4]==0x35000400 &&
        Infra[0xc00/4]==0x00001005 && Top[0]==0x00000f00 && Top[0xe0/4]==0x81010101;
}
static void MdLease(void) {
    static const struct {MTK_MD_POWER_REGION Region;ULONG Offset,Mask,WriteMask;} Fields[]={
        {MtkMdPowerSpm,0x000,0x0000ffff,0},{MtkMdPowerSpm,0x008,0x00200000,0x00200000},
        {MtkMdPowerSpm,0x300,0x0000001f,0x00000005},{MtkMdPowerSpm,0x16c,0x1,0},
        {MtkMdPowerSpm,0x170,0x1,0},{MtkMdPowerSpm,0x398,0x3,0x3},
        {MtkMdPowerInfra,0x220,0x80,0},{MtkMdPowerInfra,0x228,0x80,0},
        {MtkMdPowerInfra,0xb80,0x8421,0},{MtkMdPowerInfra,0xb90,0x8421,0},
        {MtkMdPowerInfra,0x094,0x04803000,0},{MtkMdPowerInfra,0x0c8,0x24000400,0},
        {MtkMdPowerInfra,0xc00,0x3000,0x3000},
        {MtkMdPowerTopckgen,0x0e0,0x87000000,0}};
    static const struct {MTK_MD_POWER_REGION Region;ULONG Offset,Value;} Accepted[]={
        {MtkMdPowerInfra,0x2a0,0x80},{MtkMdPowerInfra,0x2a4,0x80},
        {MtkMdPowerInfra,0xb84,0x8401},{MtkMdPowerInfra,0xb88,0x8401},
        {MtkMdPowerInfra,0xb84,0x20},{MtkMdPowerInfra,0xb88,0x20},
        {MtkMdPowerInfra,0x088,0x04803000},{MtkMdPowerInfra,0x08c,1u<<23},{MtkMdPowerInfra,0x08c,0x00003000},
        {MtkMdPowerInfra,0x0c0,0x24000400},{MtkMdPowerInfra,0x0c4,1u<<26},{MtkMdPowerInfra,0x0c0,1u<<10},
        {MtkMdPowerInfra,0x150,1u<<8},{MtkMdPowerInfra,0x150,1u<<2},
        {MtkMdPowerInfra,0x154,1u<<8},{MtkMdPowerInfra,0x154,1u<<2},
        {MtkMdPowerInfra,0x140,1u<<6},{MtkMdPowerInfra,0x144,1u<<6},
        {MtkMdPowerTopckgen,0x0e4,0x80000000},{MtkMdPowerTopckgen,0x0e8,0x80000000},
        {MtkMdPowerTopckgen,0x008,1u<<24}};
    static const struct {MTK_MD_POWER_REGION Region;ULONG Offset,Value;} Rejected[]={
        {MtkMdPowerInfra,0x2a0,0x42000},{MtkMdPowerInfra,0x2a4,0x04000},{MtkMdPowerInfra,0x2a0,0x81},
        {MtkMdPowerInfra,0x2a4,0},{MtkMdPowerInfra,0x2a8,0x80},{MtkMdPowerInfra,0x2a1,0x80},
        {MtkMdPowerInfra,0xb84,0x8400},{MtkMdPowerInfra,0xb88,0x18401},{MtkMdPowerInfra,0xb84,0x0401},
        {MtkMdPowerInfra,0xb84,0x8421},{MtkMdPowerInfra,0xb88,0x40},
        {MtkMdPowerInfra,0x088,0},{MtkMdPowerInfra,0x088,0x04803001},{MtkMdPowerInfra,0x08c,1u<<31},
        {MtkMdPowerInfra,0x080,1u<<31},{MtkMdPowerInfra,0x084,1u<<23},
        {MtkMdPowerInfra,0x0c0,0},{MtkMdPowerInfra,0x0c0,1u<<28},{MtkMdPowerInfra,0x0c4,1u<<28},
        {MtkMdPowerInfra,0x0c4,0x24000401},
        {MtkMdPowerInfra,0x150,(1u<<8)|(1u<<2)},{MtkMdPowerInfra,0x150,1u<<6},{MtkMdPowerInfra,0x154,0},
        {MtkMdPowerInfra,0x154,1u<<3},{MtkMdPowerInfra,0x140,1u<<2},{MtkMdPowerInfra,0x144,1u<<8},
        {MtkMdPowerInfra,0x140,0x41},{MtkMdPowerInfra,0x144,0},{MtkMdPowerInfra,0x148,1u<<6},
        {MtkMdPowerInfra,0xc14,0},{MtkMdPowerInfra,0x380,0x5100},{MtkMdPowerInfra,0x0f00,0x800},
        {MtkMdPowerSpm,0x304,0x1d},{MtkMdPowerSpm,0x2a0,0x80},
        {MtkMdPowerTopckgen,0x0e4,0x80000001},{MtkMdPowerTopckgen,0x0e8,0},{MtkMdPowerTopckgen,0x0e4,1u<<24},
        {MtkMdPowerTopckgen,0x008,1u<<23},{MtkMdPowerTopckgen,0x008,(1u<<24)|1u},{MtkMdPowerTopckgen,0x010,1},
        {MtkMdPowerTopckgen,0x000,0x300},{MtkMdPowerTopckgen,0x000,0},
        {(MTK_MD_POWER_REGION)3,0x000,0x300},{(MTK_MD_POWER_REGION)3,0x2a0,0x80},
        {(MTK_MD_POWER_REGION)4,0x008,1u<<24},{MtkMdPowerInfra,0x1000,0x80}};
    const ULONG FieldCount=sizeof(Fields)/sizeof(Fields[0]);
    ResetAll();
    CHECK(MtkSpmHostAddDevice(&Driver,&Pdo)==STATUS_SUCCESS);
    MD_CLIENT Client={0};
    const GUID *Guid=&GUID_MTK_MD_POWER_INTERFACE_V1;
    const USHORT Bytes=sizeof(Client.Interface);
    CHECK(Query(Guid,1,Bytes,(PINTERFACE)&Client.Interface)==STATUS_DEVICE_NOT_READY && !Client.Interface.Header.Context);
    CHECK(Pnp(IRP_MN_START_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS && Enabled[4]);
    CHECK(Query(Guid,2,Bytes,(PINTERFACE)&Client.Interface)==STATUS_NOT_SUPPORTED && !DeviceRefs);
    CHECK(Query(Guid,1,Bytes-1,(PINTERFACE)&Client.Interface)==STATUS_BUFFER_TOO_SMALL && !DeviceRefs);
    CHECK(Query(Guid,1,Bytes,0)==STATUS_INVALID_PARAMETER && !DeviceRefs);
    CHECK(Query(Guid,1,Bytes,(PINTERFACE)&Client.Interface)==STATUS_SUCCESS && DeviceRefs==1 &&
        Client.Interface.Header.Size==Bytes && Client.Interface.Header.Version==1 && !PassIrp.IoStatus.Information);
    MTK_MD_POWER_INTERFACE *Interface=&Client.Interface;
    void *Context=Interface->Header.Context;
    Interface->Header.InterfaceReference(Context);
    CHECK(DeviceRefs==2 && Store->Spm.MdReferences==2);
    Interface->Header.InterfaceDereference(Context);
    CHECK(DeviceRefs==1 && Store->Spm.MdReferences==1);
    /* Acquire is exclusive and does no MMIO. */
    CHECK(Interface->Acquire(Context,0)==STATUS_INVALID_PARAMETER);
    MockIrql=DISPATCH_LEVEL;
    CHECK(Interface->Acquire(Context,&Client.Token)==STATUS_INVALID_PARAMETER && !Client.Token);
    MockIrql=PASSIVE_LEVEL;
    CHECK(Interface->Acquire(Context,&Client.Token)==STATUS_SUCCESS && Client.Token && DeviceRefs==2);
    ULONGLONG Token=Client.Token,Additional=0;
    CHECK(Interface->Acquire(Context,&Additional)==STATUS_DEVICE_BUSY && !Additional);
    CHECK(!HardwareReads && !HardwareWrites);
    ULONG Value=0;
    CHECK(Interface->Read(Context,Token+1,MtkMdPowerSpm,0x300,&Value)==STATUS_ACCESS_DENIED);
    CHECK(Interface->Write(Context,Token+1,MtkMdPowerSpm,0x300,1)==STATUS_ACCESS_DENIED);
    CHECK(Interface->Read(Context,Token,MtkMdPowerSpm,0x300,0)==STATUS_INVALID_PARAMETER);
    MockIrql=DISPATCH_LEVEL;
    CHECK(Interface->Read(Context,Token,MtkMdPowerSpm,0x300,&Value)==STATUS_INVALID_PARAMETER);
    CHECK(Interface->Write(Context,Token,MtkMdPowerSpm,0x300,1)==STATUS_INVALID_PARAMETER);
    MockIrql=PASSIVE_LEVEL;
    CHECK(!HardwareReads && !HardwareWrites);
    /* Every readable field returns exactly its masked live value. */
    static const ULONG Patterns[]={0x7fffffff,0xfffffffe,0x5a5a5a5a,0xa5a5a5a5};
    for(ULONG F=0;F<FieldCount;F++)for(ULONG P=0;P<sizeof(Patterns)/sizeof(Patterns[0]);P++) {
        Regs[Fields[F].Region][Fields[F].Offset/4]=Patterns[P];
        CHECK(Interface->Read(Context,Token,Fields[F].Region,Fields[F].Offset,&Value)==STATUS_SUCCESS &&
              Value==(Patterns[P]&Fields[F].Mask));
    }
    for(ULONG F=0;F<FieldCount;F++) {
        Regs[Fields[F].Region][Fields[F].Offset/4]=MAXULONG;Value=7;
        CHECK(Interface->Read(Context,Token,Fields[F].Region,Fields[F].Offset,&Value)==STATUS_DEVICE_HARDWARE_ERROR && Value==7);
    }
    CHECK(!HardwareWrites);
    /* No other offset of the three regions, and nothing in APMIXED, is readable. */
    ULONG Reads=HardwareReads;
    for(ULONG Region=0;Region<MTK_SPM_REGIONS+1;Region++) {
        ULONG Denied=0,Total=0;
        for(ULONG Offset=0;Offset<4096;Offset+=4) {
            ULONG Listed=0;
            for(ULONG F=0;F<FieldCount;F++)Listed|=Fields[F].Region==(MTK_MD_POWER_REGION)Region && Fields[F].Offset==Offset;
            if(Listed)continue;
            ++Total;Denied+=Interface->Read(Context,Token,(MTK_MD_POWER_REGION)Region,Offset,&Value)==STATUS_ACCESS_DENIED;
        }
        CHECK(Total && Denied==Total);
    }
    CHECK(Interface->Read(Context,Token,MtkMdPowerSpm,0x301,&Value)==STATUS_ACCESS_DENIED);
    CHECK(Interface->Read(Context,Token,MtkMdPowerSpm,0x16e,&Value)==STATUS_ACCESS_DENIED);
    CHECK(Interface->Read(Context,Token,MtkMdPowerInfra,0x1000,&Value)==STATUS_ACCESS_DENIED);
    CHECK(Interface->Read(Context,Token,MtkMdPowerTopckgen,0xffffffff,&Value)==STATUS_ACCESS_DENIED);
    CHECK(HardwareReads==Reads && !HardwareWrites);
    /* Read-modify-write fields replace only their writable bits, write only
       on change, and refuse foreign bits and bus errors without MMIO. */
    for(ULONG F=0;F<FieldCount;F++) {
        ULONG Mask=Fields[F].WriteMask,*Register=&Regs[Fields[F].Region][Fields[F].Offset/4];
        if(!Fields[F].Offset && Fields[F].Region==MtkMdPowerSpm)continue;
        ULONG Writes=HardwareWrites;Reads=HardwareReads;
        if(!Mask) {
            CHECK(Interface->Write(Context,Token,Fields[F].Region,Fields[F].Offset,Fields[F].Mask)==STATUS_ACCESS_DENIED);
            CHECK(Interface->Write(Context,Token,Fields[F].Region,Fields[F].Offset,0)==STATUS_ACCESS_DENIED);
            CHECK(HardwareWrites==Writes && HardwareReads==Reads);
            continue;
        }
        const ULONG Foreign=0x5a5a5a5a&~Mask;
        for(ULONG Sub=Mask;;Sub=(Sub-1)&Mask) {
            *Register=Foreign|(Mask&~Sub);Writes=HardwareWrites;
            CHECK(Interface->Write(Context,Token,Fields[F].Region,Fields[F].Offset,Sub)==STATUS_SUCCESS &&
                  *Register==(Foreign|Sub) && HardwareWrites==Writes+1);
            Writes=HardwareWrites;
            CHECK(Interface->Write(Context,Token,Fields[F].Region,Fields[F].Offset,Sub)==STATUS_SUCCESS &&
                  *Register==(Foreign|Sub) && HardwareWrites==Writes);
            if(!Sub)break;
        }
        ULONG Outside=(~Mask)&(Mask+1u); /* lowest bit outside the writable mask */
        Writes=HardwareWrites;Reads=HardwareReads;
        CHECK(Interface->Write(Context,Token,Fields[F].Region,Fields[F].Offset,Mask|Outside)==STATUS_ACCESS_DENIED);
        CHECK(Interface->Write(Context,Token,Fields[F].Region,Fields[F].Offset,1u<<31)==STATUS_ACCESS_DENIED);
        CHECK(HardwareWrites==Writes && HardwareReads==Reads && *Register==(Foreign|0));
        *Register=MAXULONG;
        CHECK(Interface->Write(Context,Token,Fields[F].Region,Fields[F].Offset,0)==STATUS_DEVICE_HARDWARE_ERROR &&
              HardwareWrites==Writes && *Register==MAXULONG);
    }
    CHECK(Interface->Write(Context,Token,MtkMdPowerSpm,0x300,0x2)==STATUS_ACCESS_DENIED); /* ISO stays */
    /* Set/clear aliases: only the stock values, one write each, no read. */
    for(ULONG I=0;I<sizeof(Accepted)/sizeof(Accepted[0]);I++) {
        ULONG Writes=HardwareWrites;Reads=HardwareReads;
        Regs[Accepted[I].Region][Accepted[I].Offset/4]=0;
        CHECK(Interface->Write(Context,Token,Accepted[I].Region,Accepted[I].Offset,Accepted[I].Value)==STATUS_SUCCESS &&
              HardwareWrites==Writes+1 && HardwareReads==Reads &&
              Regs[Accepted[I].Region][Accepted[I].Offset/4]==Accepted[I].Value);
    }
    for(ULONG I=0;I<sizeof(Rejected)/sizeof(Rejected[0]);I++) {
        ULONG Writes=HardwareWrites;Reads=HardwareReads;
        CHECK(Interface->Write(Context,Token,Rejected[I].Region,Rejected[I].Offset,Rejected[I].Value)==STATUS_ACCESS_DENIED &&
              HardwareWrites==Writes && HardwareReads==Reads);
    }
    /* The shared keyed enable: stock key, bit 0 only, low half preserved. */
    Regs[0][0]=0x2460;ULONG Writes=HardwareWrites;
    CHECK(Interface->Read(Context,Token,MtkMdPowerSpm,0,&Value)==STATUS_SUCCESS && Value==0x2460);
    CHECK(Interface->Write(Context,Token,MtkMdPowerSpm,0,0x0b162460)==STATUS_ACCESS_DENIED);
    CHECK(Interface->Write(Context,Token,MtkMdPowerSpm,0,0x0b160001)==STATUS_ACCESS_DENIED);
    CHECK(Interface->Write(Context,Token,MtkMdPowerSpm,0,0x88162461)==STATUS_ACCESS_DENIED && HardwareWrites==Writes);
    CHECK(Interface->Write(Context,Token,MtkMdPowerSpm,0,0x0b162461)==STATUS_SUCCESS && Regs[0][0]==0x0b162461);
    /* Release does no MMIO and no restore check; the token is spent. */
    Reads=HardwareReads;Writes=HardwareWrites;
    CHECK(Interface->Release(Context,Token+1)==STATUS_ACCESS_DENIED && DeviceRefs==2);
    CHECK(Interface->Release(Context,Token)==STATUS_SUCCESS && DeviceRefs==1 && !Store->Spm.MdToken);
    CHECK(Interface->Release(Context,Token)==STATUS_ACCESS_DENIED);
    CHECK(Interface->Read(Context,Token,MtkMdPowerSpm,0x300,&Value)==STATUS_ACCESS_DENIED);
    CHECK(HardwareReads==Reads && HardwareWrites==Writes);

    /* The stock sequence through the lease against the live model, with the
       CONN lease and the real stock CONN core active on the shared pages. */
    RtlZeroMemory(Regs,sizeof(Regs));
    ConnFixture();MdFixture();
    CONN_CLIENT Conn={0};
    CHECK(Query(&GUID_MTK_CONN_POWER_INTERFACE_V1,1,sizeof(Conn.Interface),(PINTERFACE)&Conn.Interface)==STATUS_SUCCESS);
    void *ConnContext=Conn.Interface.Header.Context;
    CHECK(Conn.Interface.Acquire(ConnContext,0x51000000,&Conn.Token)==STATUS_SUCCESS && Conn.Token);
    CHECK(Interface->Acquire(Context,&Client.Token)==STATUS_SUCCESS && Client.Token>Token && DeviceRefs==4);
    Token=Client.Token;
    CHECK(MdPowerOn(&Client)==STATUS_SUCCESS);
    CHECK(Regs[0][0]==0x2461 && Regs[0][0x008/4]==0x8a7a5a5a && Regs[0][0x300/4]==0xa5a50017 &&
          Regs[0][0x16c/4]==0x00200001 && Regs[0][0x170/4]==0x00400001 && Regs[0][0x398/4]==0xf0f0f0f0);
    CHECK(Regs[1][0x220/4]==0x80046000 && Regs[1][0x228/4]==0x80046000 && Regs[1][0xb80/4]==0x12340000 &&
          Regs[1][0xb90/4]==0x12340000 && Regs[1][0x094/4]==0x80000000 && Regs[1][0x0c8/4]==0x11000000 &&
          Regs[1][0xc00/4]==0x00001005);
    CHECK(Regs[2][0]==0x00000f00 && Regs[2][0xe0/4]==0x01010101 && Regs[2][0x008/4]==(1u<<24));
    CHECK(MdHifReset(&Client)==STATUS_SUCCESS && MdResetPulses==6 && Regs[1][0x154/4]==(1u<<8));
    MTK_CONN_POWER PowerCore;
    MTK_CONN_POWER_IO Io={&Conn,ClientRead,ClientWrite,ClientWait,ClientBarrier,0};
    CHECK(MtkConnPowerInit(&PowerCore,&Io)==MtkConnPowerOk);
    CHECK(MtkConnPowerStart(&PowerCore,0x51000000,MTK_CONN_EMI_SIZE)==MtkConnPowerOk);
    CHECK(Regs[0][0x304/4]==0x8800000d && Regs[0][0x16c/4]==0x00200003 && Regs[0][0x300/4]==0xa5a50017);
    CHECK(Regs[1][0x0c8/4]==0x01000000 && Regs[1][0x220/4]==0x80000000);
    /* Each lease refuses the other's alias values on the shared registers. */
    Writes=HardwareWrites;
    CHECK(MdWrite(&Client,MtkMdPowerInfra,0x0c0,1u<<28)==STATUS_ACCESS_DENIED);
    CHECK(MdWrite(&Client,MtkMdPowerInfra,0x2a0,0x42000)==STATUS_ACCESS_DENIED);
    CHECK(Conn.Interface.Write(ConnContext,Conn.Token,MtkConnInfra,0x0c0,1u<<29)==STATUS_ACCESS_DENIED);
    CHECK(Conn.Interface.Write(ConnContext,Conn.Token,MtkConnInfra,0x0c4,0x24000400)==STATUS_ACCESS_DENIED);
    CHECK(Conn.Interface.Write(ConnContext,Conn.Token,MtkConnInfra,0x2a0,0x80)==STATUS_ACCESS_DENIED);
    CHECK(Conn.Interface.Write(ConnContext,Conn.Token,MtkConnInfra,0xb84,0x8401)==STATUS_ACCESS_DENIED);
    CHECK(Conn.Interface.Read(ConnContext,Conn.Token,MtkConnSpm,0x300,&Value)==STATUS_ACCESS_DENIED);
    CHECK(HardwareWrites==Writes);
    CHECK(MtkConnPowerStop(&PowerCore)==MtkConnPowerOk && Regs[0][0x304/4]==0x88000012);
    CHECK(Conn.Interface.Release(ConnContext,Conn.Token)==STATUS_SUCCESS);
    /* An active MD lease vetoes the provider fence and STOP. */
    CHECK(Pnp(IRP_MN_QUERY_STOP_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_DEVICE_BUSY && Enabled[4]);
    CHECK(Power(PowerDeviceD3,FALSE,STATUS_SUCCESS)==STATUS_DEVICE_BUSY && !Store->Spm.Suspended);
    CHECK(MtkSpmFencePower(&Store->Spm)==STATUS_DEVICE_BUSY && !Store->Spm.Suspended);
    CHECK(MdPowerOff(&Client)==STATUS_SUCCESS && MdFixtureRestored());
    /* A stuck MTCMOS acknowledgement is visible to the client poll. */
    MdAckStuck=1;
    CHECK(MdPowerOn(&Client)==STATUS_IO_TIMEOUT && (Regs[0][0x300/4]&5)==5 && !(Regs[0][0x16c/4]&1));
    MdAckStuck=0;
    CHECK(MdPowerOff(&Client)==STATUS_SUCCESS && Regs[0][0x300/4]==0xa5a50012 && Regs[0][0x398/4]==0xf0f0f0f3);
    Reads=HardwareReads;Writes=HardwareWrites;
    CHECK(Interface->Release(Context,Token)==STATUS_SUCCESS && HardwareReads==Reads && HardwareWrites==Writes);
    Conn.Interface.Header.InterfaceDereference(ConnContext);
    CHECK(DeviceRefs==1);
    CHECK(Power(PowerDeviceD3,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS && Store->Spm.Suspended);
    CHECK(Interface->Acquire(Context,&Additional)==STATUS_DEVICE_NOT_READY && !Additional);
    CHECK(Power(PowerDeviceD0,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS && !Store->Spm.Suspended);
    /* Surprise removal revokes the held token and prohibits all MMIO. */
    CHECK(Interface->Acquire(Context,&Client.Token)==STATUS_SUCCESS && Client.Token>Token && DeviceRefs==2);
    Reads=HardwareReads;Writes=HardwareWrites;
    CHECK(Pnp(IRP_MN_SURPRISE_REMOVAL,TRUE,STATUS_SUCCESS)==STATUS_SUCCESS && !Enabled[0] && !Enabled[1] && !Enabled[2] && !Enabled[3] && !Enabled[4] && !Enabled[5]);
    CHECK(DeviceRefs==1 && !Store->Spm.MdToken && MapMask==SPM_MAP_ALL);
    CHECK(MdRead(&Client,MtkMdPowerSpm,0x300,&Value)==STATUS_DEVICE_REMOVED);
    CHECK(MdWrite(&Client,MtkMdPowerSpm,0x300,0)==STATUS_DEVICE_REMOVED);
    CHECK(Interface->Release(Context,Client.Token)==STATUS_DEVICE_REMOVED);
    CHECK(Interface->Acquire(Context,&Additional)==STATUS_DEVICE_REMOVED && !Additional);
    CHECK(Query(Guid,1,Bytes,(PINTERFACE)&Client.Interface)==STATUS_DEVICE_REMOVED && DeviceRefs==1);
    CHECK(HardwareReads==Reads && HardwareWrites==Writes);
    CHECK(Pnp(IRP_MN_REMOVE_DEVICE,TRUE,STATUS_SUCCESS)==STATUS_SUCCESS && WorkQueued);
    RunWork();CHECK(!Deleted && MapMask==SPM_MAP_ALL);
    Interface->Header.InterfaceDereference(Context);
    RunWork();CHECK(Deleted && !MapMask && !DeviceRefs && Freed==6);
}

static void MfgHop(void) {
    ResetAll();
    CHECK(MtkSpmHostAddDevice(&Driver,&Pdo)==STATUS_SUCCESS);
    MTK_MFG_POWER_INTERFACE_V2 Mfg={0};
    CHECK(Query(&GUID_MTK_MFG_POWER_INTERFACE_V2,2,sizeof(Mfg),(PINTERFACE)&Mfg)==STATUS_DEVICE_NOT_READY);
    CHECK(Pnp(IRP_MN_START_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS);
    CHECK(Query(&GUID_MTK_MFG_POWER_INTERFACE_V2,1,sizeof(Mfg),(PINTERFACE)&Mfg)==STATUS_NOT_SUPPORTED);
    CHECK(Query(&GUID_MTK_MFG_POWER_INTERFACE_V1,2,sizeof(Mfg),(PINTERFACE)&Mfg)==STATUS_NOT_SUPPORTED);
    CHECK(Query(&GUID_MTK_MFG_POWER_INTERFACE_V2,2,sizeof(Mfg)-1,(PINTERFACE)&Mfg)==STATUS_BUFFER_TOO_SMALL);
    CHECK(Query(&GUID_MTK_MFG_POWER_INTERFACE_V2,2,sizeof(Mfg),(PINTERFACE)&Mfg)==STATUS_SUCCESS &&
        Mfg.V1.Header.Size==sizeof(Mfg) && Mfg.V1.Header.Version==2 && Mfg.MfgPllHop!=NULL);
    /* The version 1 query of the same lease is unaffected. */
    MTK_MFG_POWER_INTERFACE Old={0};
    CHECK(Query(&GUID_MTK_MFG_POWER_INTERFACE_V1,1,sizeof(Old),(PINTERFACE)&Old)==STATUS_SUCCESS &&
        Old.Header.Version==1 && Old.Header.Size==sizeof(Old));
    void *Context=Mfg.V1.Header.Context;
    ULONGLONG Token=0;
    CHECK(Mfg.V1.Acquire(Context,&Token)==STATUS_SUCCESS && Token && DeviceRefs==3);
    CHECK(Mfg.V1.Enter(Context,Token)==STATUS_SUCCESS);
    Regs[3][SPM_MFGPLL_CON0/4]=1;
    Regs[3][SPM_MFGPLL_CON3/4]=1;
    const ULONG Base=0x180000u,Target=0x1f4000u;
    Regs[3][SPM_MFGPLL_CON1/4]=(3u<<24)|Base;
    Regs[3][SPM_FHCTL_MFG_MON/4]=Target;
    const ULONG Writes0=HardwareWrites;
    const ULONG MfgBit=1u<<SPM_MFG_HOPPER_MFGPLL;
    Regs[3][SPM_FHCTL_CLK_CON/4]=0;
    CHECK(Mfg.MfgPllHop(Context,Token,Target)==STATUS_DEVICE_NOT_READY && HardwareWrites==Writes0);
    Regs[3][SPM_FHCTL_CLK_CON/4]=Regs[3][SPM_FHCTL_RST_CON/4]=MfgBit;
    Regs[3][SPM_FHCTL_HP_EN/4]=MfgBit;
    CHECK(Mfg.MfgPllHop(Context,Token,Target)==STATUS_DEVICE_BUSY && HardwareWrites==Writes0);
    Regs[3][SPM_FHCTL_HP_EN/4]=2;
    CHECK(Mfg.MfgPllHop(Context,Token,Target)==STATUS_SUCCESS);
    CHECK(Regs[3][0xE10/4]==0x06003c97u && Regs[3][0xE14/4]==0x06003c97u);
    CHECK(Regs[3][SPM_FHCTL_HP_EN/4]==2);
    CHECK(Regs[3][SPM_FHCTL_MFG_DDS/4]==((Base&SPM_FHCTL_DDS_MASK)|SPM_FHCTL_TGL_ORG));
    CHECK((Regs[3][SPM_FHCTL_MFG_CFG/4]&(SPM_FHCTL_SFSTRX_EN|SPM_FHCTL_FHCTLX_EN))==
        (SPM_FHCTL_SFSTRX_EN|SPM_FHCTL_FHCTLX_EN));
    CHECK((Regs[3][SPM_FHCTL_HP_EN/4]&(1u<<SPM_MFG_HOPPER_MFGPLL))==0);
    CHECK(Regs[3][SPM_FHCTL_MFG_DVFS/4]==(Target|SPM_FHCTL_DVFS_TRI));
    CHECK(Regs[3][SPM_MFGPLL_CON1/4]==(((3u<<24)&~SPM_FHCTL_DDS_MASK)|(Target&SPM_FHCTL_DDS_MASK)|SPM_FHCTL_PCWCHG));
    CHECK(HardwareWrites==Writes0+8);
    CHECK(Mfg.MfgPllHop(Context,Token,0x10)==STATUS_INVALID_PARAMETER && HardwareWrites==Writes0+8);
    ULONG Good=Regs[3][SPM_MFGPLL_CON1/4];
    HopWaitUs=0;
    Regs[3][SPM_FHCTL_MFG_MON/4]=0;
    CHECK(Mfg.MfgPllHop(Context,Token,Base)==STATUS_IO_TIMEOUT && HopWaitUs==1000);
    CHECK(Regs[3][SPM_MFGPLL_CON1/4]==Good && Regs[3][SPM_FHCTL_HP_EN/4]==2);
    Regs[3][SPM_FHCTL_MFG_MON/4]=(Base+Target)/2;
    CHECK(Mfg.MfgPllHop(Context,Token,Base)==STATUS_IO_TIMEOUT && HopWaitUs==2000);
    CHECK((Regs[3][SPM_MFGPLL_CON1/4]&SPM_FHCTL_DDS_MASK)==(Base+Target)/2 &&
          Regs[3][SPM_FHCTL_HP_EN/4]==2);
    Mfg.V1.Leave(Context,Token,FALSE);
    CHECK(Mfg.V1.Release(Context,Token)==STATUS_SUCCESS && DeviceRefs==2);
    Mfg.V1.Header.InterfaceDereference(Context);
    Old.Header.InterfaceDereference(Old.Header.Context);
    CHECK(Pnp(IRP_MN_REMOVE_DEVICE,TRUE,STATUS_SUCCESS)==STATUS_SUCCESS && WorkQueued);
    RunWork();CHECK(Deleted && !MapMask && !DeviceRefs && Freed==6);
}

static void SystemPowerTransitions(void) {
    MTK_PMIC_INTERFACE Interface={0};
    MTK_PMIC_REQUEST Request={.Operation=MtkPmicQueryKey};
    ResetAll();
    CHECK(MtkSpmHostAddDevice(&Driver,&Pdo)==STATUS_SUCCESS);
    CHECK(Pnp(IRP_MN_START_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS);
    CHECK(Query(&GUID_MTK_PMIC_INTERFACE_V1,1,sizeof(Interface),(PINTERFACE)&Interface)==STATUS_SUCCESS);
    CHECK(Store->DevicePowerState==PowerDeviceD0 && !Store->Spm.Suspended);
    /* S4 sleep: asynchronously requests D3, suspends SPM & gates PMIC, forwards S-IRP. */
    RtlZeroMemory(&PassIrp,sizeof(PassIrp));RtlZeroMemory(PassStacks,sizeof(PassStacks));
    PassIrp.Tail.Overlay.CurrentStackLocation=&PassStacks[1];PassIrp.CurrentLocation=2;PassIrp.StackCount=2;
    PassStacks[1].MajorFunction=IRP_MJ_POWER;PassStacks[1].MinorFunction=IRP_MN_SET_POWER;
    PassStacks[1].Parameters.Power.Type=SystemPowerState;PassStacks[1].Parameters.Power.State.SystemState=PowerSystemHibernate;
    LowerPending=FALSE;LowerResult=STATUS_SUCCESS;CurrentEvent=0;
    CHECK(MtkSpmHostDispatch(&Device,&PassIrp)==STATUS_PENDING);
    CHECK(Store->DevicePowerState==PowerDeviceD3 && Store->Spm.Suspended && LockCount==1 && !Store->SystemPowerIrp);
    ServiceCalls=0;
    CHECK(Interface.Execute(Interface.Header.Context,&Request)==MaliOffline && ServiceCalls==0);
    /* S0 wake: forwards S-IRP, asynchronously requests D0, resumes SPM & ungates PMIC. */
    RtlZeroMemory(&PassIrp,sizeof(PassIrp));RtlZeroMemory(PassStacks,sizeof(PassStacks));
    PassIrp.Tail.Overlay.CurrentStackLocation=&PassStacks[1];PassIrp.CurrentLocation=2;PassIrp.StackCount=2;
    PassStacks[1].MajorFunction=IRP_MJ_POWER;PassStacks[1].MinorFunction=IRP_MN_SET_POWER;
    PassStacks[1].Parameters.Power.Type=SystemPowerState;PassStacks[1].Parameters.Power.State.SystemState=PowerSystemWorking;
    LowerPending=FALSE;LowerResult=STATUS_SUCCESS;CurrentEvent=0;
    CHECK(MtkSpmHostDispatch(&Device,&PassIrp)==STATUS_PENDING);
    CHECK(Store->DevicePowerState==PowerDeviceD0 && !Store->Spm.Suspended && LockCount==1 && !Store->SystemPowerIrp);
    CHECK(Interface.Execute(Interface.Header.Context,&Request)==MaliOk && ServiceCalls==1);
    Interface.Header.InterfaceDereference(Interface.Header.Context);
    CHECK(Pnp(IRP_MN_REMOVE_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS && WorkQueued);
    RunWork();CHECK(Deleted && !MapMask && !DeviceRefs && Freed==6);
}

static NTSTATUS AwakeDispatch(UCHAR Major,PFILE_OBJECT File,ULONG Code,ULONG Input)
{
    RtlZeroMemory(&PassIrp,sizeof(PassIrp));RtlZeroMemory(PassStacks,sizeof(PassStacks));
    PassIrp.Tail.Overlay.CurrentStackLocation=&PassStacks[1];
    PassIrp.CurrentLocation=2;PassIrp.StackCount=2;
    PassIrp.RequestorMode=UserMode;
    PassStacks[1].MajorFunction=Major;
    PassStacks[1].FileObject=File;
    PassStacks[1].Parameters.DeviceIoControl.IoControlCode=Code;
    PassStacks[1].Parameters.DeviceIoControl.InputBufferLength=Input;
    return MtkSpmHostDispatch(&Device,&PassIrp);
}

static void ScpAwakeLifecycle(void)
{
    FILE_OBJECT First={0},Second={0},OldInterface={0};
    const UNICODE_STRING Name=RTL_CONSTANT_STRING(L"\\" MTK_SCP_AWAKE_REFERENCE);
    const ULONG Acquire=IOCTL_MTK_SCP_AWAKE_ACQUIRE, Release=IOCTL_MTK_SCP_AWAKE_RELEASE;
    First.FileName=Second.FileName=Name;
    ResetAll();
    CHECK(MtkSpmHostAddDevice(&Driver,&Pdo)==STATUS_SUCCESS);
    CHECK(AwakeDispatch(IRP_MJ_CREATE,&First,0,0)==STATUS_DEVICE_NOT_READY &&
          !First.FsContext && !AwakeWrites);
    CHECK(Pnp(IRP_MN_START_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS);
    unsigned Before=LowerCalls;
    CHECK(AwakeDispatch(IRP_MJ_CREATE,&OldInterface,0,0)==STATUS_SUCCESS && LowerCalls==Before+1 &&
          !OldInterface.FsContext);
    Before=LowerCalls;
    CHECK(AwakeDispatch(IRP_MJ_CREATE,&First,0,0)==STATUS_SUCCESS && LowerCalls==Before &&
          First.FsContext==&Store->ScpAwakeLink && PassIrp.IoStatus.Information==FILE_OPENED);
    CHECK(AwakeDispatch(IRP_MJ_CREATE,&Second,0,0)==STATUS_SUCCESS && LowerCalls==Before &&
          Second.FsContext==&Store->ScpAwakeLink);
    CHECK(AwakeDispatch(IRP_MJ_DEVICE_CONTROL,&OldInterface,Acquire,0)==STATUS_ACCESS_DENIED && !AwakeWrites);
    CHECK(AwakeDispatch(IRP_MJ_DEVICE_CONTROL,&First,Acquire,1)==STATUS_INVALID_PARAMETER && !AwakeWrites);
    CHECK(AwakeDispatch(IRP_MJ_READ,&First,0,0)==STATUS_INVALID_DEVICE_REQUEST && LowerCalls==Before);
    AwakeStuck=SCP_AWAKE_LOCK;
    CHECK(AwakeDispatch(IRP_MJ_DEVICE_CONTROL,&First,Acquire,0)==STATUS_IO_TIMEOUT);
    CHECK(!Store->Spm.ScpAwakeOwner && AwakeWrites==1 && AwakeClears==1 && !AwakeCommand);

    AwakeStuck=0;
    CHECK(AwakeDispatch(IRP_MJ_DEVICE_CONTROL,&First,Acquire,0)==STATUS_SUCCESS);
    CHECK(AwakeDispatch(IRP_MJ_DEVICE_CONTROL,&First,Acquire,0)==STATUS_SUCCESS && AwakeWrites==2);
    CHECK(AwakeDispatch(IRP_MJ_DEVICE_CONTROL,&Second,Acquire,0)==STATUS_DEVICE_BUSY);
    CHECK(AwakeDispatch(IRP_MJ_DEVICE_CONTROL,&Second,Release,0)==STATUS_ACCESS_DENIED);
    CHECK(MtkSpmSuspend(&Store->Spm)==STATUS_DEVICE_BUSY && AwakeWrites==2);
    CHECK(Pnp(IRP_MN_QUERY_STOP_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_DEVICE_BUSY);
    AwakeStuck=SCP_AWAKE_UNLOCK;
    CHECK(AwakeDispatch(IRP_MJ_DEVICE_CONTROL,&First,Release,0)==STATUS_IO_TIMEOUT &&
          !Store->Spm.ScpAwakeOwner && Store->Spm.ScpAwakeReleasePending);
    AwakeStuck=0;
    CHECK(AwakeDispatch(IRP_MJ_DEVICE_CONTROL,&Second,Acquire,0)==STATUS_SUCCESS);
    CHECK(AwakeWrites==5 && AwakeClears==5 && !Store->Spm.ScpAwakeReleasePending);
    CHECK(AwakeDispatch(IRP_MJ_CLEANUP,&Second,0,0)==STATUS_SUCCESS);
    CHECK(AwakeWrites==6 && AwakeClears==6 && !Store->Spm.ScpAwakeOwner);
    Second.Flags=FO_CLEANUP_COMPLETE;
    CHECK(AwakeDispatch(IRP_MJ_DEVICE_CONTROL,&Second,Acquire,0)==STATUS_FILE_CLOSED && AwakeWrites==6);
    Before=LowerCalls;
    CHECK(AwakeDispatch(IRP_MJ_CLOSE,&Second,0,0)==STATUS_SUCCESS && AwakeWrites==6 &&
          LowerCalls==Before && !Second.FsContext);
    CHECK(MtkSpmSuspend(&Store->Spm)==STATUS_SUCCESS);
    CHECK(AwakeDispatch(IRP_MJ_DEVICE_CONTROL,&First,Acquire,0)==STATUS_DEVICE_NOT_READY && AwakeWrites==6);
    CHECK(MtkSpmResume(&Store->Spm)==STATUS_SUCCESS);
    CHECK(AwakeDispatch(IRP_MJ_DEVICE_CONTROL,&First,Acquire,0)==STATUS_SUCCESS && AwakeWrites==7);
    CHECK(Pnp(IRP_MN_SURPRISE_REMOVAL,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS && AwakeWrites==7 &&
          !Store->Spm.ScpAwakeOwner);
    CHECK(Pnp(IRP_MN_REMOVE_DEVICE,FALSE,STATUS_SUCCESS)==STATUS_SUCCESS);
    RunWork();
    CHECK(Deleted && !MapMask && AwakeWrites==7 && AwakeClears==7);
}

int TestMain(void) {
    ScpAwakeLifecycle();if(Failure)return (int)Failure;
    PmicInterfaceLifecycle();if(Failure)return (int)Failure;
    SystemPowerTransitions();if(Failure)return (int)Failure;
    RetainedPrmKeepsProvider();if(Failure)return (int)Failure;
    HostLifecycle();if(Failure)return (int)Failure;
    PnpPassThrough();if(Failure)return (int)Failure;
    AddFailures();if(Failure)return (int)Failure;
    Validation();if(Failure)return (int)Failure;
    ResourceCases();if(Failure)return (int)Failure;
    ConnColdLease();if(Failure)return (int)Failure;
    ConnDirectPath();if(Failure)return (int)Failure;
    ConnLifecycle();if(Failure)return (int)Failure;
    MfgLease();if(Failure)return (int)Failure;
    MfgHop();if(Failure)return (int)Failure;
    CamLease();if(Failure)return (int)Failure;
    VcodecLease();
    VcodecClockInterface();
    VcodecGceInterface();
    VcodecVcoreLease();if(Failure)return (int)Failure;
    MdLease();return (int)Failure;
}
