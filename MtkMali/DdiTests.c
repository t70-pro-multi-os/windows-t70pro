/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Real production DDIs; only kernel synchronization, command preparation,
   cache hooks, GPU MMIO and the Dxgkrnl callbacks are test boundaries. */
#include "Worker.h"
static unsigned FirstFailure;
unsigned MtkMaliDdiAssertionCount;
#define CHECK(X) do { ++MtkMaliDdiAssertionCount; if(!(X) && !FirstFailure) FirstFailure=__LINE__; } while(0)
#include "TestGpu.h"
static KIRQL Irql;
static MALI_DDI_WORKER Worker;
static MALI_DDI_WORKER *ActiveWorker;
static NTSTATUS (*EventWait)(PLARGE_INTEGER Timeout);
static unsigned GateHeld,Waits,WakeCount,Prepared,Released,Notified,DpcsQueued,DpcsNotified;
static unsigned SyncFailure,PrepareFailure,QueueDpcFalse,CacheClean,Barriers,SyncPreemptFence;
static NTSTATUS TestWait(PVOID Object,KWAIT_REASON Why,KPROCESSOR_MODE Mode,BOOLEAN Alert,PLARGE_INTEGER Timeout) {
    CHECK(Object && Why==Executive && Mode==KernelMode && !Alert);
    CHECK(Irql==PASSIVE_LEVEL && !GateHeld);
    if(Object==&Worker.Signal){CHECK(EventWait!=0);return EventWait ? EventWait(Timeout) : STATUS_UNSUCCESSFUL;}
    CHECK(!Timeout);GateHeld=1;++Waits;return STATUS_SUCCESS;
}
static LONG TestRelease(PKMUTEX Mutex,BOOLEAN Wait) {CHECK(Mutex && !Wait && GateHeld);GateHeld=0;return 0;}
static void TestInitMutex(PKMUTEX Mutex,ULONG Level) {CHECK(Mutex && !Level);}
#define KeGetCurrentIrql() Irql
#define KeWaitForSingleObject TestWait
#define KeReleaseMutex TestRelease
#define KeInitializeMutex TestInitMutex
#include "TestPool.h"
/* The software aperture table is the only other pool user of Ddi.c. */
static __declspec(align(16)) uint32_t ApertureBytes[64];
static unsigned ApertureLive,ApertureFail;
static void *DdiPoolAllocate(POOL_FLAGS F,SIZE_T N,ULONG Tag) {
    if(Tag!=0x41503754u)return TestPoolAllocate(F,N,Tag);
    CHECK(GateHeld && Irql==PASSIVE_LEVEL && F==POOL_FLAG_NON_PAGED && N<=sizeof(ApertureBytes) && !ApertureLive);
    if(ApertureFail)return 0;
    for(unsigned I=0;I<64;I++)ApertureBytes[I]=0xeeeeeeeeu;
    ++ApertureLive;return ApertureBytes;
}
static void DdiPoolFree(void *P,ULONG Tag) {
    if(Tag!=0x41503754u){TestPoolFree(P,Tag);return;}
    CHECK(GateHeld && P==ApertureBytes && ApertureLive);ApertureLive=0;
}
#undef ExAllocatePool2
#undef ExFreePoolWithTag
#define ExAllocatePool2 DdiPoolAllocate
#define ExFreePoolWithTag DdiPoolFree
#include "Allocation.c"
#include "Vm.c"
#include "Ddi.c"
static MALI_DDI_ADAPTER Adapter;
static GPU G;
static MALI_JM D;
static DXGKRNL_INTERFACE K;
static DXGKARGCB_NOTIFY_INTERRUPT_DATA LastNotify;
static HANDLE P,V,C;
static unsigned Lease[40],Reasons[5];
static MALI_EXEC_PACKET Private;
static unsigned ManagedMode,SyncIrqFailure,SyncInjectBank,SyncInjectBits,SyncInjectFire;
static KIRQL SyncLevel=5;
static uint32_t DropMaskOffset=UINT32_MAX,DropMaskValue;
/* A DIRQL the shared lock can use (one of the validated translated levels). */
static int Lockable(KIRQL L) {
    return L>DISPATCH_LEVEL && L<=Adapter.InterruptSyncIrql && (Adapter.InterruptLevelMask&(1u<<L));
}
static unsigned LockFreeReads,LockFreeWrites;
static uint32_t InterruptRead(void *X,uint32_t O) {
    if(Irql>DISPATCH_LEVEL && !Lockable(Irql)) {
        /* The ISR's lock-free path reads only the three status registers. */
        CHECK((O==0x2c || O==0x100c || O==0x200c) && !TestIrqLockHeld);++LockFreeReads;
    } else if(Irql>=DISPATCH_LEVEL) {
        CHECK(O==0x28 || O==0x1008 || O==0x2008 || O==0x2c || O==0x100c || O==0x200c);
        CHECK(Irql==Adapter.InterruptSyncIrql && TestIrqLockHeld && TestIrqOwnedLock==&Adapter.InterruptGate);
    }
    return Read(X,O);
}
static void InterruptWrite(void *X,uint32_t O,uint32_t Value) {
    if(Value && (O==0x28 || O==0x1008 || O==0x2008))CHECK(Irql>DISPATCH_LEVEL);
    if(Irql>DISPATCH_LEVEL && !Lockable(Irql)) {
        /* ...and may only remove enables, never arm a source. */
        CHECK((O==0x28 || O==0x1008 || O==0x2008) && !Value && !TestIrqLockHeld);++LockFreeWrites;
    } else if(Irql>=DISPATCH_LEVEL) {
        CHECK(O==0x28 || O==0x1008 || O==0x2008);
        CHECK(Irql==Adapter.InterruptSyncIrql && TestIrqLockHeld && TestIrqOwnedLock==&Adapter.InterruptGate);
    }
    if(O==DropMaskOffset && Value==DropMaskValue)return;
    Write(X,O,Value);
}
static int InterruptPowerReady(void *X) {CHECK(Irql==PASSIVE_LEVEL);return Ready(X);}

static NTSTATUS APIENTRY Sync(HANDLE H,PKSYNCHRONIZE_ROUTINE Routine,PVOID Data,ULONG Message,PBOOLEAN Return) {
    CHECK(H==(HANDLE)0x777 && Message==0 && Irql==PASSIVE_LEVEL && GateHeld);
    unsigned Failure=Routine==IrqAtInterrupt && SyncIrqFailure?SyncIrqFailure:SyncFailure;
    if(Failure==1){*Return=FALSE;return STATUS_UNSUCCESSFUL;}
    KIRQL Saved=Irql;Irql=SyncLevel;*Return=Routine(Data);
    CHECK(Irql==SyncLevel && !TestIrqLockHeld);
    if(Routine==IrqAtInterrupt && ((IRQ_CHANGE*)Data)->Action==IrqRearm && SyncInjectBank) {
        static const uint32_t Raw[3]={0x20,0x1000,0x2000};
        G.Reg[Raw[SyncInjectBank-1]/4]|=SyncInjectBits;SyncInjectBank=0;
        if(SyncInjectFire)CHECK(MtkMaliDdiInterruptRoutine(&Adapter,0));
    }
    Irql=Saved;
    if(SyncPreemptFence) {
        DXGKARG_PREEMPTCOMMAND A={0};A.PreemptionFenceId=SyncPreemptFence;SyncPreemptFence=0;
        Irql=DISPATCH_LEVEL;CHECK(MtkMaliDdiPreemptCommand(&Adapter,&A)==STATUS_SUCCESS);Irql=Saved;
    }
    return Failure==2 ? STATUS_UNSUCCESSFUL : STATUS_SUCCESS;
}
static VOID APIENTRY NotifyInterrupt(HANDLE H,DXGKARGCB_NOTIFY_INTERRUPT_DATA *A) {
    CHECK(H==(HANDLE)0x777 && A && Irql==5 && GateHeld);
    LastNotify=*A;++Notified;
}
static BOOLEAN APIENTRY QueueDpc(HANDLE H) {CHECK(H==(HANDLE)0x777 && Irql>DISPATCH_LEVEL && Irql<PROFILE_LEVEL && !TestIrqLockHeld);++DpcsQueued;return QueueDpcFalse?FALSE:TRUE;}
static VOID APIENTRY NotifyDpc(HANDLE H) {CHECK(H==(HANDLE)0x777 && Irql==DISPATCH_LEVEL);++DpcsNotified;}
static void Wake(void *X) {
    CHECK(X==&Adapter && Irql<=DISPATCH_LEVEL && (Irql==DISPATCH_LEVEL || !GateHeld));++WakeCount;
    if(ActiveWorker)MtkMaliWorkerWake(ActiveWorker);
}
static void Clean(void *X,const void *A,size_t N) {CHECK(X==&Adapter && A && N && GateHeld);++CacheClean;}
static void CacheBarrier(void *X) {CHECK(X==&Adapter && GateHeld);++Barriers;}
static NTSTATUS Prepare(void *X,HANDLE Process,uint64_t Id,uint64_t Root,const DXGKARG_SUBMITCOMMANDVIRTUAL *A,
                        MALI_DDI_PREPARED *Out) {
    CHECK(X==&Adapter && Process==(HANDLE)0x1234 && Id && (Root==0x40001000 || Root==0x40002000) && A && Out && !Out->Cookie);
    CHECK(Irql==PASSIVE_LEVEL && GateHeld);++Prepared;
    if(PrepareFailure)return STATUS_ACCESS_DENIED;
    /* Fixture only: production must implement the GPU command/residency
       validator, which these tests deliberately do not pretend to provide. */
    if(A->DmaBufferPrivateDataSize!=MALI_EXEC_PACKET_BYTES(1) || !A->pDmaBufferPrivateData)
        return STATUS_INVALID_PARAMETER;
    Out->Packet=Private;Out->ExecutionRoot=Root;Out->DmaVa=0x90000000;Out->DmaBytes=4096;
    for(unsigned I=0;I<Out->Packet.StepCount && I<MALI_EXEC_MAX_STEPS;I++)
        Out->Packet.Steps[I].Chain+=0x10000000;
    for(unsigned I=0;I<40;I++)if(!Lease[I]){Lease[I]=1;Out->Cookie=&Lease[I];return STATUS_SUCCESS;}
    return STATUS_INSUFFICIENT_RESOURCES;
}
static void Release(void *X,void *Cookie,MALI_DDI_RELEASE_REASON Why) {
    CHECK(X==&Adapter && Cookie && GateHeld && Irql==PASSIVE_LEVEL);
    unsigned *L=Cookie;
    CHECK(L>=Lease && L<Lease+40 && *L==1 && Why>=MaliDdiRejected && Why<=MaliDdiReset);
    for(unsigned I=0;I<3;I++)CHECK(!D.Jobs[I].Active || Why==MaliDdiRejected);
    if(L>=Lease && L<Lease+40)*L=0;
    ++Released;++Reasons[Why];
}
static void Begin(void) {
    Irql=PASSIVE_LEVEL;SyncLevel=5;SyncFailure=0;PrepareFailure=0;QueueDpcFalse=0;SyncPreemptFence=0;
    CHECK(!TestIrqLockHeld && TestIrqAcquires==TestIrqReleases && !TestIrqBeforeAcquire && !TestIrqAfterLower);
    GateHeld=0;RtlZeroMemory(Lease,sizeof(Lease));RtlZeroMemory(Reasons,sizeof(Reasons));
    WakeCount=Prepared=Released=Notified=DpcsQueued=DpcsNotified=CacheClean=Barriers=0;
    DropMaskOffset=UINT32_MAX;SyncIrqFailure=SyncInjectBank=SyncInjectBits=SyncInjectFire=0;
    Init(&G,&D);
    if(ManagedMode) {
        D.Io.Read32=InterruptRead;D.Io.Write32=InterruptWrite;D.Io.PowerReady=InterruptPowerReady;
        CHECK(MaliJmSetManagedInterrupts(&D,1)==MaliOk);
    }
    CHECK(MaliJmStart(&D)==MaliOk);
    RtlZeroMemory(&K,sizeof(K));K.Size=sizeof(K);K.DeviceHandle=(HANDLE)0x777;
    K.DxgkCbSynchronizeExecution=Sync;K.DxgkCbNotifyInterrupt=NotifyInterrupt;
    K.DxgkCbQueueDpc=QueueDpc;K.DxgkCbNotifyDpc=NotifyDpc;
    MALI_DDI_HOOKS Hooks={&Adapter,Prepare,Release,Wake};
    MALI_WDDM_CACHE_OPS Cache={&Adapter,Clean,CacheBarrier};
    CHECK(MtkMaliDdiInitialize(&Adapter,&D,100,&K,0,&Hooks,&Cache)==MaliOk);
    DXGKARG_CREATEPROCESS Process={0};Process.hDxgkProcess=(HANDLE)0x1234;
    CHECK(MtkMaliDdiCreateProcess(&Adapter,&Process)==STATUS_SUCCESS);P=Process.hKmdProcess;
    DXGKARG_CREATEDEVICE Device={0};Device.hKmdProcess=P;
    CHECK(MtkMaliDdiCreateDevice(&Adapter,&Device)==STATUS_SUCCESS);V=Device.hDevice;
    DXGKARG_CREATECONTEXT Context={0};Context.Flags.VirtualAddressing=1;Context.EngineAffinity=1;
    CHECK(MtkMaliDdiCreateContext(V,&Context)==STATUS_SUCCESS);C=Context.hContext;
    CHECK(Context.ContextInfo.Caps.NoPatchingRequired && !Context.ContextInfo.Caps.DriverManagesResidency);
    CHECK(Context.ContextInfo.DmaBufferSize==MALI_DDI_DMA_BYTES && !Context.ContextInfo.DmaBufferSegmentSet);
    DXGKARG_SETROOTPAGETABLE Root={0};Root.hContext=C;Root.Address.SegmentOffset=0x40001000;Root.NumEntries=512;
    MtkMaliDdiSetRootPageTable(&Adapter,&Root);CHECK(Adapter.LastRootStatus==STATUS_SUCCESS);
    RtlZeroMemory(&Private,sizeof(Private));Private.Version=1;Private.Bytes=MALI_EXEC_PACKET_BYTES(1);Private.StepCount=1;
    Private.Steps[0].Chain=0x80000000;
}
static NTSTATUS Submit(unsigned Fence) {
    DXGKARG_SUBMITCOMMANDVIRTUAL A={0};A.hContext=C;A.DmaBufferVirtualAddress=0x80000000;
    A.DmaBufferSize=4096;A.pDmaBufferPrivateData=&Private;A.DmaBufferPrivateDataSize=Private.Bytes;
    A.SubmissionFenceId=Fence;return MtkMaliDdiSubmitCommandVirtual(&Adapter,&A);
}
static void End(void) {
    CHECK(MtkMaliDdiDestroyContext(C)==STATUS_SUCCESS);
    CHECK(MtkMaliDdiDestroyDevice(V)==STATUS_SUCCESS);
    CHECK(MtkMaliDdiDestroyProcess(&Adapter,P)==STATUS_SUCCESS);
    CHECK(MtkMaliDdiShutdown(&Adapter)==STATUS_SUCCESS);
    CHECK(!CanSchedule(&Adapter) && !GateHeld);
    for(unsigned I=0;I<40;I++)CHECK(!Lease[I]);
    ManagedMode=0;
}
static void LifecycleAndCompletion(void) {
    Begin();CHECK(MtkMaliDdiShutdown(&Adapter)==STATUS_DEVICE_BUSY);
    CHECK(MtkMaliDdiDestroyProcess(&Adapter,P)==STATUS_DEVICE_BUSY);
    CHECK(MtkMaliDdiDestroyDevice(V)==STATUS_DEVICE_BUSY);
    CHECK(Submit(UINT32_MAX)==STATUS_SUCCESS && WakeCount==1 && Prepared==1 && !Released);
    CHECK(MtkMaliDdiDestroyContext(C)==STATUS_DEVICE_BUSY);
    Private.Steps[0].Chain+=64;
    CHECK(MtkMaliDdiPump(&Adapter,1)==STATUS_SUCCESS && D.Jobs[0].Active);
    CHECK(D.Jobs[0].Chain==0x90000000);Private.Steps[0].Chain-=64;
    DXGKARG_QUERYCURRENTFENCE Fence={0};CHECK(MtkMaliDdiQueryCurrentFence(&Adapter,&Fence)==STATUS_SUCCESS && !Fence.CurrentFence);
    Completion(&G,0,1,0);SyncFailure=1;
    CHECK(MtkMaliDdiPump(&Adapter,2)==STATUS_UNSUCCESSFUL && !D.Jobs[0].Active);
    CHECK(!Notified && !Released && Adapter.Queue.EventPending);
    CHECK(MtkMaliDdiDestroyContext(C)==STATUS_DEVICE_BUSY);
    SyncFailure=0;QueueDpcFalse=1;
    CHECK(MtkMaliDdiPump(&Adapter,3)==STATUS_SUCCESS && Notified==1 && Released==1 && DpcsQueued==1);
    CHECK(LastNotify.InterruptType==DXGK_INTERRUPT_DMA_COMPLETED && LastNotify.DmaCompleted.SubmissionFenceId==UINT32_MAX);
    CHECK(Reasons[MaliDdiCompleted]==1 && !Adapter.Queue.EventPending);
    CHECK(MtkMaliDdiPump(&Adapter,4)==STATUS_SUCCESS && Notified==1 && Released==1);
    CHECK(MtkMaliDdiQueryCurrentFence(&Adapter,&Fence)==STATUS_SUCCESS && Fence.CurrentFence==UINT32_MAX);
    Irql=DISPATCH_LEVEL;MtkMaliDdiDpcRoutine(&Adapter);Irql=PASSIVE_LEVEL;CHECK(DpcsNotified==1);
    CHECK(Submit(0)==STATUS_SUCCESS && MtkMaliDdiPump(&Adapter,5)==STATUS_SUCCESS);
    Completion(&G,0,1,0);SyncFailure=2;CHECK(MtkMaliDdiPump(&Adapter,6)==STATUS_SUCCESS);
    CHECK(Adapter.LastNotifyStatus==STATUS_UNSUCCESSFUL);
    CHECK(Notified==2 && Released==2 && LastNotify.DmaCompleted.SubmissionFenceId==0);
    End();
}
static void PreemptionAndReset(void) {
    Begin();CHECK(Submit(10)==STATUS_SUCCESS && Submit(11)==STATUS_SUCCESS);
    CHECK(MtkMaliDdiPump(&Adapter,1)==STATUS_SUCCESS);unsigned W=G.Writes;
    DXGKARG_PREEMPTCOMMAND A={0};A.PreemptionFenceId=100;
    Irql=DISPATCH_LEVEL;CHECK(MtkMaliDdiPreemptCommand(&Adapter,&A)==STATUS_SUCCESS && G.Writes==W);
    A.PreemptionFenceId=101;CHECK(MtkMaliDdiPreemptCommand(&Adapter,&A)==STATUS_DEVICE_BUSY);
    Irql=PASSIVE_LEVEL;CHECK(Submit(12)==STATUS_DEVICE_BUSY);
    CHECK(MtkMaliDdiPump(&Adapter,2)==STATUS_SUCCESS && !Released && !Notified);
    Completion(&G,0,1,0);CHECK(MtkMaliDdiPump(&Adapter,3)==STATUS_SUCCESS);
    CHECK(Notified==2 && Released==2 && Reasons[MaliDdiCompleted]==1 && Reasons[MaliDdiPreempted]==1);
    CHECK(LastNotify.InterruptType==DXGK_INTERRUPT_DMA_PREEMPTED);
    CHECK(LastNotify.DmaPreempted.PreemptionFenceId==100 && LastNotify.DmaPreempted.LastCompletedFenceId==10);
    CHECK(!Adapter.Queue.Count && !(State(&Adapter)&REQUEST_BIT) && !D.Jobs[0].Active);
    CHECK(Submit(20)==STATUS_SUCCESS && Submit(21)==STATUS_SUCCESS);
    CHECK(MtkMaliDdiPump(&Adapter,4)==STATUS_SUCCESS);Completion(&G,0,0x42,1);
    CHECK(MtkMaliDdiPump(&Adapter,5)==STATUS_GRAPHICS_GPU_EXCEPTION_ON_DEVICE);
    CHECK(Notified==3 && Released==2 && LastNotify.InterruptType==DXGK_INTERRUPT_DMA_FAULTED);
    CHECK(LastNotify.DmaFaulted.FaultedFenceId==20 && D.Jobs[0].Active);
    DXGKARG_RESETENGINE Reset={0};Reset.LastAbortedFenceId=99;G.ResetStuck=1;
    CHECK(MtkMaliDdiResetEngine(&Adapter,&Reset)==STATUS_IO_TIMEOUT && Reset.LastAbortedFenceId==99);
    CHECK(Released==2 && D.Jobs[0].Active && !CanSchedule(&Adapter));
    CHECK(MtkMaliDdiDestroyContext(C)==STATUS_DEVICE_BUSY);
    G.ResetStuck=0;CHECK(MtkMaliDdiResetEngine(&Adapter,&Reset)==STATUS_SUCCESS);
    CHECK(Reset.LastAbortedFenceId==20 && Released==4 && Reasons[MaliDdiReset]==2 && CanSchedule(&Adapter));
    CHECK(!Adapter.Queue.Count && !D.Jobs[0].Active);
    DXGKARG_QUERYCURRENTFENCE Current={0};
    CHECK(MtkMaliDdiQueryCurrentFence(&Adapter,&Current)==STATUS_SUCCESS && Current.CurrentFence==20);
    A.PreemptionFenceId=200; Irql=DISPATCH_LEVEL;
    CHECK(MtkMaliDdiPreemptCommand(&Adapter,&A)==STATUS_SUCCESS);
    Irql=PASSIVE_LEVEL;
    CHECK(MtkMaliDdiPump(&Adapter,6)==STATUS_SUCCESS);
    CHECK(LastNotify.InterruptType==DXGK_INTERRUPT_DMA_PREEMPTED &&
          LastNotify.DmaPreempted.PreemptionFenceId==200 && LastNotify.DmaPreempted.LastCompletedFenceId==20);
    CHECK(MtkMaliDdiResetEngine(&Adapter,&Reset)==STATUS_SUCCESS && Reset.LastAbortedFenceId==20);
    /* OS can now resubmit fence 21; it was not incorrectly included in 20. */
    CHECK(Submit(21)==STATUS_SUCCESS && MtkMaliDdiPump(&Adapter,7)==STATUS_SUCCESS);
    Completion(&G,0,1,0);CHECK(MtkMaliDdiPump(&Adapter,8)==STATUS_SUCCESS);End();
}
static void RejectedAndRoot(void) {
    Begin();unsigned W=G.Writes;PrepareFailure=1;
    CHECK(Submit(1)==STATUS_ACCESS_DENIED && !Released && !Adapter.Queue.Count && G.Writes==W);
    PrepareFailure=0;Private.Steps[0].Chain++;
    CHECK(Submit(1)==STATUS_INVALID_PARAMETER && Reasons[MaliDdiRejected]==1 && !Adapter.Queue.Count);
    Private.Steps[0].Chain--;
    DXGKARG_SETROOTPAGETABLE Root={0};Root.hContext=C;Root.NumEntries=512;
    Root.Address.SegmentId=1;Root.Address.SegmentOffset=0x40001000;
    MtkMaliDdiSetRootPageTable(&Adapter,&Root);
    unsigned N=Prepared;CHECK(Submit(1)==STATUS_NOT_SUPPORTED && Prepared==N && G.Writes==W);
    Root.Address.SegmentId=0;Root.Address.SegmentOffset=0x40001001;MtkMaliDdiSetRootPageTable(&Adapter,&Root);
    CHECK(Submit(1)==STATUS_INVALID_PARAMETER && Prepared==N);
    Root.Address.SegmentOffset=0x40001000;MtkMaliDdiSetRootPageTable(&Adapter,&Root);
    CHECK(Submit(1)==STATUS_SUCCESS && MtkMaliDdiPump(&Adapter,1)==STATUS_SUCCESS);
    Root.Address.SegmentOffset=0x40002000;MtkMaliDdiSetRootPageTable(&Adapter,&Root);
    CHECK(Adapter.LastRootStatus==STATUS_DEVICE_BUSY && D.Roots[0]==0x40001000);
    Completion(&G,0,1,0);CHECK(MtkMaliDdiPump(&Adapter,2)==STATUS_SUCCESS);
    CHECK(Submit(2)==STATUS_DEVICE_BUSY);
    MtkMaliDdiSetRootPageTable(&Adapter,&Root);CHECK(Adapter.LastRootStatus==STATUS_SUCCESS);
    CHECK(Submit(2)==STATUS_SUCCESS && MtkMaliDdiPump(&Adapter,3)==STATUS_SUCCESS && D.Roots[0]==0x40002000);
    Completion(&G,0,1,0);CHECK(MtkMaliDdiPump(&Adapter,4)==STATUS_SUCCESS);End();
}
__declspec(align(4096)) static uint64_t Table[512];
static void PagingAndArguments(void) {
    Begin();DXGKARG_BUILDPAGINGBUFFER B={0};DXGK_PTE E={0};
    B.Operation=DXGK_OPERATION_UPDATE_PAGE_TABLE;B.UpdatePageTable.UpdateMode=DXGK_PAGETABLEUPDATE_CPU_VIRTUAL;
    B.UpdatePageTable.PageTableAddress.CpuVirtual=Table;B.UpdatePageTable.pPageTableEntries=&E;
    B.UpdatePageTable.NumPageTableEntries=1;E.Valid=1;E.PageAddress=0x50001000;E.NoExecute=1;
    CHECK(MtkMaliDdiBuildPagingBuffer(&Adapter,&B)==STATUS_SUCCESS && CacheClean==1 && Barriers==1);
    CHECK(Table[0]==UINT64_C(0x00400000500014cb));
    CHECK(Submit(1)==STATUS_SUCCESS);
    CHECK(MtkMaliDdiBuildPagingBuffer(&Adapter,&B)==STATUS_DEVICE_BUSY && CacheClean==1);
    DXGKARG_RESETENGINE Reset={0};CHECK(MtkMaliDdiResetEngine(&Adapter,&Reset)==STATUS_SUCCESS && !Reset.LastAbortedFenceId);
    RtlZeroMemory(&B,sizeof(B));B.Operation=DXGK_OPERATION_FLUSH_TLB;B.FlushTlb.hProcess=P;
    B.FlushTlb.RootPageTableAddress.SegmentOffset=0x40001000;
    CHECK(MtkMaliDdiBuildPagingBuffer(&Adapter,&B)==STATUS_SUCCESS);
    B.FlushTlb.StartVirtualAddress=4096;B.FlushTlb.EndVirtualAddress=2048;
    CHECK(MtkMaliDdiBuildPagingBuffer(&Adapter,&B)==STATUS_INVALID_PARAMETER);
    B.FlushTlb.StartVirtualAddress=0;B.FlushTlb.EndVirtualAddress=4096;B.FlushTlb.hProcess=(HANDLE)((char*)P+1);
    CHECK(MtkMaliDdiBuildPagingBuffer(&Adapter,&B)==STATUS_INVALID_PARAMETER);
    /* A real paging buffer (non-NULL pDmaBuffer) is accepted; nothing is written. */
    uint64_t Dma[2]={1,2};B.FlushTlb.hProcess=P;B.pDmaBuffer=Dma;B.DmaSize=sizeof(Dma);
    CHECK(MtkMaliDdiBuildPagingBuffer(&Adapter,&B)==STATUS_SUCCESS && B.pDmaBuffer==Dma && Dma[0]==1 && Dma[1]==2);
    B.Operation=DXGK_OPERATION_DISCARD_CONTENT;
    CHECK(MtkMaliDdiBuildPagingBuffer(&Adapter,&B)==STATUS_SUCCESS && B.pDmaBuffer==Dma);
    DXGKARG_GETROOTPAGETABLESIZE Size={0};
    CHECK(MtkMaliDdiGetRootPageTableSize(&Adapter,&Size)==4096 && Size.NumberOfPte==512);
    Size.NumberOfPte=513;CHECK(MtkMaliDdiGetRootPageTableSize(&Adapter,&Size)==0);
    DXGKARG_CREATECONTEXT Context={0};Context.EngineAffinity=1;
    CHECK(MtkMaliDdiCreateContext(V,&Context)==STATUS_NOT_SUPPORTED);
    DXGKARG_CREATEPROCESS Process={0};Process.hDxgkProcess=(HANDLE)0x1234;Process.Flags.VirtualMachineProcess=1;
    CHECK(MtkMaliDdiCreateProcess(&Adapter,&Process)==STATUS_NOT_SUPPORTED);
    DXGKARG_SUBMITCOMMANDVIRTUAL A={0};A.hContext=C;A.DmaBufferVirtualAddress=0x80000000;A.DmaBufferSize=4096;
    A.pDmaBufferPrivateData=&Private;A.DmaBufferPrivateDataSize=MALI_COMMAND_MAX_PRIVATE+1;
    unsigned N=Prepared;CHECK(MtkMaliDdiSubmitCommandVirtual(&Adapter,&A)==STATUS_INVALID_PARAMETER && Prepared==N);
    A.DmaBufferPrivateDataSize=32;A.Flags.Paging=1;A.Flags.Present=1;
    CHECK(MtkMaliDdiSubmitCommandVirtual(&Adapter,&A)==STATUS_NOT_SUPPORTED && Prepared==N);
    A.Flags.Present=0;A.NodeOrdinal=1;
    CHECK(MtkMaliDdiSubmitCommandVirtual(&Adapter,&A)==STATUS_NOT_SUPPORTED && Prepared==N);A.NodeOrdinal=0;
    DXGKARG_PREEMPTCOMMAND Preempt={0};
    CHECK(MtkMaliDdiPreemptCommand(&Adapter,&Preempt)==STATUS_INVALID_PARAMETER);
    Irql=DISPATCH_LEVEL;unsigned WaitCount=Waits;
    CHECK(MtkMaliDdiPump(&Adapter,1)==STATUS_INVALID_PARAMETER && Waits==WaitCount);
    CHECK(MtkMaliDdiSubmitCommandVirtual(&Adapter,&A)==STATUS_INVALID_PARAMETER && Waits==WaitCount);
    Irql=PASSIVE_LEVEL;End();
}
static void ResetThenRestartFailure(void) {
    Begin();CHECK(Submit(30)==STATUS_SUCCESS && Submit(31)==STATUS_SUCCESS);
    CHECK(MtkMaliDdiPump(&Adapter,1)==STATUS_SUCCESS);
    G.PowerStuck=1;G.Reg[0x140/4]=G.Reg[0x150/4]=G.Reg[0x160/4]=0;
    DXGKARG_RESETENGINE Reset={0};Reset.LastAbortedFenceId=99;
    CHECK(MtkMaliDdiResetEngine(&Adapter,&Reset)==STATUS_IO_TIMEOUT);
    CHECK(!CanSchedule(&Adapter) && Adapter.Queue.ResetEpoch==1 && !Adapter.Queue.ActiveValid);
    CHECK(Released==2 && Reasons[MaliDdiReset]==2 && Reset.LastAbortedFenceId==99);
    CHECK(!D.Jobs[0].Active && !D.Started && D.Poisoned);
    CHECK(Submit(32)==STATUS_DEVICE_NOT_READY);End();
}
static MALI_DDI_WORKER *TestWorker=&Worker;
#include "TestWorker.h"
static NTSTATUS WorkerWait(PLARGE_INTEGER Timeout) {
    ++WaitStage;
    if(WaitStage==1) {
        CHECK(!Timeout);CHECK(Submit(40)==STATUS_SUCCESS);return STATUS_SUCCESS;
    }
    if(WaitStage==2) {
        CHECK(Timeout && Timeout->QuadPart==-500000 && D.Jobs[0].Active);
        Completion(&G,0,WorkerFault?0x42:1,WorkerFault!=0);return STATUS_TIMEOUT;
    }
    CHECK(WaitStage==3 && !Timeout);
    InterlockedExchange(&Worker.StopRequested,1);return STATUS_SUCCESS;
}
static void WorkerLifecycle(void) {
    for(WorkerFault=0;WorkerFault<2;WorkerFault++) {
        Begin();RtlZeroMemory(&Worker,sizeof(Worker));ActiveWorker=&Worker;
        ThreadCreateFailure=ThreadWaitFailure=Terminated=Closed=Signals=0;
        WaitStage=0;CounterTicks=0;EventWait=WorkerWait;
        CHECK(MtkMaliWorkerStart(&Worker,&Adapter)==STATUS_SUCCESS);
        CHECK(Worker.Frequency.QuadPart==1000 && Worker.Thread);
        CHECK(MtkMaliWorkerStart(&Worker,&Adapter)==STATUS_DEVICE_BUSY);
        Irql=5;MtkMaliWorkerWake(&Worker);CHECK(!Signals);
        Irql=DISPATCH_LEVEL;MtkMaliWorkerWake(&Worker);CHECK(Signals==1);
        Irql=PASSIVE_LEVEL;ThreadRoutine(ThreadContext);
        CHECK(Terminated==1 && WaitStage==3 && Notified==1);
        CHECK(Released==(WorkerFault?0u:1u));
        CHECK(Worker.LastStatus==(WorkerFault?STATUS_GRAPHICS_GPU_EXCEPTION_ON_DEVICE:STATUS_SUCCESS));
        CHECK(MtkMaliWorkerStop(&Worker)==STATUS_SUCCESS && Closed==1 && !Worker.Thread);
        CHECK(!Worker.Initialized && !CallRefs && Closing);
        unsigned N=Signals;MtkMaliWorkerWake(&Worker);CHECK(Signals==N);
        CHECK(MtkMaliWorkerStop(&Worker)==STATUS_SUCCESS && Closed==1);
        if(WorkerFault) {
            /* Joining CPU work must not pretend the GPU stopped on a fault. */
            CHECK(D.Jobs[0].Active && Lease[0]);DXGKARG_RESETENGINE Reset={0};
            CHECK(MtkMaliDdiResetEngine(&Adapter,&Reset)==STATUS_SUCCESS && Released==1);
        }
        ActiveWorker=0;End();
    }
}
static void WorkerFailures(void) {
    Begin();RtlZeroMemory(&Worker,sizeof(Worker));ActiveWorker=&Worker;
    ThreadCreateFailure=1;Terminated=Closed=Signals=0;CounterTicks=0;
    CHECK(MtkMaliWorkerStart(&Worker,&Adapter)==STATUS_INSUFFICIENT_RESOURCES);
    CHECK(!Worker.Thread && !Worker.Initialized && !CallRefs && Closing);
    ThreadCreateFailure=0;CounterFrequency=0;
    CHECK(MtkMaliWorkerStart(&Worker,&Adapter)==STATUS_INVALID_PARAMETER && !Worker.Thread);
    CounterFrequency=1000;CHECK(MtkMaliWorkerStart(&Worker,&Adapter)==STATUS_SUCCESS);
    Irql=DISPATCH_LEVEL;CHECK(MtkMaliWorkerStop(&Worker)==STATUS_INVALID_PARAMETER && Worker.Thread);
    Irql=PASSIVE_LEVEL;ThreadWaitFailure=1;
    CHECK(MtkMaliWorkerStop(&Worker)==STATUS_UNSUCCESSFUL && Worker.Thread && Worker.Initialized && !Closed);
    unsigned Before=Signals;MtkMaliWorkerWake(&Worker);CHECK(Signals==Before && !CallRefs);
    ThreadWaitFailure=2;
    CHECK(MtkMaliWorkerStop(&Worker)==STATUS_UNSUCCESSFUL && Worker.Thread && Worker.Initialized && !Closed);
    ThreadWaitFailure=0;CHECK(MtkMaliWorkerStop(&Worker)==STATUS_SUCCESS && Closed==1 && Terminated==1);
    ActiveWorker=0;End();
}
static void PreemptArrivesDuringCompletion(void) {
    Begin();CHECK(Submit(50)==STATUS_SUCCESS && Submit(51)==STATUS_SUCCESS);
    CHECK(MtkMaliDdiPump(&Adapter,1)==STATUS_SUCCESS);
    SyncPreemptFence=200;Completion(&G,0,1,0);
    CHECK(MtkMaliDdiPump(&Adapter,2)==STATUS_SUCCESS);
    CHECK(Notified==2 && Released==2 && !Adapter.Queue.Count && !D.Jobs[0].Active);
    CHECK(LastNotify.InterruptType==DXGK_INTERRUPT_DMA_PREEMPTED);
    CHECK(LastNotify.DmaPreempted.PreemptionFenceId==200 && LastNotify.DmaPreempted.LastCompletedFenceId==50);
    End();
}
static void BeginManaged(void) {
    ManagedMode=1;Begin();CHECK(!G.Reg[0x28/4] && !G.Reg[0x1008/4] && !G.Reg[0x2008/4]);
    CM_PARTIAL_RESOURCE_DESCRIPTOR R[3];TestIrqResources(R);
    CHECK(MtkMaliDdiConfigureInterruptDomain(&Adapter,R,3)==STATUS_SUCCESS);
    CHECK(Adapter.InterruptSyncIrql==7 && Adapter.InterruptLevelMask==((1u<<5)|(1u<<6)|(1u<<7)));
}
static void InterruptLifecycle(void) {
    Begin();unsigned W=G.Writes;
    CHECK(MtkMaliDdiConnectInterrupts(&Adapter)==STATUS_NOT_SUPPORTED && G.Writes==W);
    End();BeginManaged();W=G.Writes;G.Powered=0;
    CHECK(MtkMaliDdiConnectInterrupts(&Adapter)==STATUS_DEVICE_NOT_READY && G.Writes==W);
    G.Powered=1;Adapter.Queue.Faulted=1;
    CHECK(MtkMaliDdiConnectInterrupts(&Adapter)==STATUS_DEVICE_NOT_READY && G.Writes==W);
    Adapter.Queue.Faulted=0;Adapter.InterruptMessage=1;
    CHECK(MtkMaliDdiConnectInterrupts(&Adapter)==STATUS_NOT_SUPPORTED && G.Writes==W);
    Adapter.InterruptMessage=0;Irql=DISPATCH_LEVEL;
    CHECK(MtkMaliDdiConnectInterrupts(&Adapter)==STATUS_INVALID_PARAMETER && G.Writes==W);
    Irql=PASSIVE_LEVEL;CHECK(MtkMaliDdiConnectInterrupts(&Adapter)==STATUS_SUCCESS && IrqConnected(&Adapter));
    CHECK(G.Reg[0x28/4]==0x81 && G.Reg[0x1008/4]==0x70007 && G.Reg[0x2008/4]==0xff00ff);
    W=G.Writes;CHECK(MtkMaliDdiConnectInterrupts(&Adapter)==STATUS_DEVICE_BUSY && G.Writes==W);
    unsigned R=G.Reads;
    CHECK(!MtkMaliDdiInterruptRoutine(&Adapter,0) && !MtkMaliDdiInterruptRoutine(0,0));
    Irql=DISPATCH_LEVEL;CHECK(!MtkMaliDdiInterruptRoutine(&Adapter,0) && G.Reads==R && G.Writes==W);
    Irql=5;CHECK(!MtkMaliDdiInterruptRoutine(&Adapter,1) && G.Reads==R && G.Writes==W);
    CHECK(!MtkMaliDdiInterruptRoutine(&Adapter,0) && !Adapter.InterruptPending);
    G.Reg[0x20/4]=256;CHECK(!MtkMaliDdiInterruptRoutine(&Adapter,0) && G.Reg[0x20/4]==256);
    Irql=PASSIVE_LEVEL;G.Reg[0x20/4]=0;
    CHECK(Submit(1)==STATUS_SUCCESS && MtkMaliDdiPump(&Adapter,1)==STATUS_SUCCESS);
    unsigned N=Notified,L=Released,A=Waits;Completion(&G,0,1,0);QueueDpcFalse=1;
    Irql=5;CHECK(MtkMaliDdiInterruptRoutine(&Adapter,0));
    CHECK(Adapter.InterruptPending==2 && !G.Reg[0x1008/4] && G.Reg[0x1000/4]==1);
    CHECK(Notified==N && Released==L && Waits==A && !GateHeld);
    CHECK(!MtkMaliDdiInterruptRoutine(&Adapter,0));
    Irql=DISPATCH_LEVEL;unsigned WakeBefore=WakeCount;MtkMaliDdiDpcRoutine(&Adapter);
    CHECK(WakeCount==WakeBefore+1 && DpcsNotified==1);Irql=PASSIVE_LEVEL;
    BOOLEAN Pending=FALSE;CHECK(MtkMaliDdiHasWork(&Adapter,&Pending)==STATUS_SUCCESS && Pending);
    CHECK(MtkMaliDdiPump(&Adapter,2)==STATUS_SUCCESS && Notified==N+1 && Released==L+1);
    CHECK(!Adapter.InterruptPending && !G.Reg[0x1000/4] && G.Reg[0x1008/4]==0x70007);
    CHECK(MtkMaliDdiHasWork(&Adapter,&Pending)==STATUS_SUCCESS && !Pending);
    Irql=DISPATCH_LEVEL;WakeBefore=WakeCount;MtkMaliDdiDpcRoutine(&Adapter);
    CHECK(WakeCount==WakeBefore);Irql=PASSIVE_LEVEL;
    CHECK(MtkMaliDdiDisconnectInterrupts(&Adapter)==STATUS_SUCCESS && !IrqConnected(&Adapter));
    CHECK(!G.Reg[0x28/4] && !G.Reg[0x1008/4] && !G.Reg[0x2008/4]);
    R=G.Reads;W=G.Writes;G.Reg[0x1000/4]=1;Irql=5;
    CHECK(!MtkMaliDdiInterruptRoutine(&Adapter,0) && G.Reads==R && G.Writes==W);
    Irql=DISPATCH_LEVEL;MtkMaliDdiDpcRoutine(&Adapter);CHECK(WakeCount==WakeBefore);Irql=PASSIVE_LEVEL;
    CHECK(MtkMaliDdiDisconnectInterrupts(&Adapter)==STATUS_SUCCESS);G.Reg[0x1000/4]=0;End();
}
static void InterruptFailures(void) {
    BeginManaged();unsigned W=G.Writes;SyncIrqFailure=1;
    CHECK(MtkMaliDdiConnectInterrupts(&Adapter)==STATUS_UNSUCCESSFUL && !IrqConnected(&Adapter) && G.Writes==W);
    SyncIrqFailure=2;CHECK(MtkMaliDdiConnectInterrupts(&Adapter)==STATUS_UNSUCCESSFUL && IrqConnected(&Adapter));
    CHECK(Adapter.InterruptRetry && G.Reg[0x1008/4]==0x70007);
    SyncIrqFailure=0;CHECK(MtkMaliDdiDisconnectInterrupts(&Adapter)==STATUS_SUCCESS);
    DropMaskOffset=0x1008;DropMaskValue=0x70007;
    CHECK(MtkMaliDdiConnectInterrupts(&Adapter)==STATUS_IO_DEVICE_ERROR && IrqConnected(&Adapter));
    CHECK(Adapter.InterruptRetry && Adapter.InterruptPaused && !G.Reg[0x28/4] && !G.Reg[0x1008/4]);
    DropMaskOffset=UINT32_MAX;CHECK(MtkMaliDdiDisconnectInterrupts(&Adapter)==STATUS_SUCCESS);
    CHECK(MtkMaliDdiConnectInterrupts(&Adapter)==STATUS_SUCCESS);
    DropMaskOffset=0x28;DropMaskValue=0;
    CHECK(MtkMaliDdiDisconnectInterrupts(&Adapter)==STATUS_IO_DEVICE_ERROR && IrqConnected(&Adapter));
    CHECK(Adapter.InterruptRetry && G.Reg[0x28/4]==0x81);
    DropMaskOffset=UINT32_MAX;CHECK(MtkMaliDdiDisconnectInterrupts(&Adapter)==STATUS_SUCCESS);
    CHECK(MtkMaliDdiConnectInterrupts(&Adapter)==STATUS_SUCCESS);
    CHECK(Submit(1)==STATUS_SUCCESS && MtkMaliDdiPump(&Adapter,1)==STATUS_SUCCESS);
    Completion(&G,0,1,0);Irql=5;CHECK(MtkMaliDdiInterruptRoutine(&Adapter,0));Irql=PASSIVE_LEVEL;
    DropMaskOffset=0x1008;DropMaskValue=0x70007;
    CHECK(MtkMaliDdiPump(&Adapter,2)==STATUS_IO_DEVICE_ERROR && Released==1 && Notified==1);
    BOOLEAN Pending=FALSE;CHECK(MtkMaliDdiHasWork(&Adapter,&Pending)==STATUS_SUCCESS && Pending);
    CHECK(Adapter.InterruptRetry && Adapter.InterruptPending==2 && !G.Reg[0x1008/4]);
    DropMaskOffset=UINT32_MAX;CHECK(MtkMaliDdiPump(&Adapter,3)==STATUS_SUCCESS && !Adapter.InterruptRetry);
    CHECK(!Adapter.InterruptPending && Released==1 && Notified==1 && G.Reg[0x1008/4]==0x70007);
    CHECK(MtkMaliDdiHasWork(&Adapter,&Pending)==STATUS_SUCCESS && !Pending);
    SyncIrqFailure=1;CHECK(MtkMaliDdiPump(&Adapter,4)==STATUS_UNSUCCESSFUL && Adapter.InterruptRetry);
    CHECK(MtkMaliDdiHasWork(&Adapter,&Pending)==STATUS_SUCCESS && Pending);
    SyncIrqFailure=0;CHECK(MtkMaliDdiPump(&Adapter,5)==STATUS_SUCCESS && !Adapter.InterruptRetry);End();
}
static void InterruptFaultAndReset(void) {
    BeginManaged();CHECK(MtkMaliDdiConnectInterrupts(&Adapter)==STATUS_SUCCESS);
    CHECK(Submit(10)==STATUS_SUCCESS && Submit(11)==STATUS_SUCCESS && MtkMaliDdiPump(&Adapter,1)==STATUS_SUCCESS);
    G.Reg[0x20/4]=1;G.Reg[0x3c/4]=0x42;G.Reg[0x2000/4]=1;G.Reg[0x241c/4]=0xc1;
    Completion(&G,0,0x42,1);Irql=5;CHECK(MtkMaliDdiInterruptRoutine(&Adapter,0));
    CHECK(Adapter.InterruptPending==7 && !G.Reg[0x28/4] && !G.Reg[0x1008/4] && !G.Reg[0x2008/4]);
    Irql=PASSIVE_LEVEL;CHECK(MtkMaliDdiPump(&Adapter,2)==STATUS_GRAPHICS_GPU_EXCEPTION_ON_DEVICE);
    CHECK(Adapter.Queue.Faulted && D.Poisoned && D.Jobs[0].Active && !Released && Notified==1);
    CHECK(!Adapter.InterruptPending && Adapter.InterruptPaused);
    BOOLEAN Pending=TRUE;CHECK(MtkMaliDdiHasWork(&Adapter,&Pending)==STATUS_SUCCESS && !Pending);
    DXGKARG_RESETENGINE Reset={0};Reset.LastAbortedFenceId=99;G.ResetStuck=1;unsigned Start=G.Writes;
    CHECK(MtkMaliDdiResetEngine(&Adapter,&Reset)==STATUS_IO_TIMEOUT && Reset.LastAbortedFenceId==99);
    CHECK(!Released && D.Jobs[0].Active && IrqConnected(&Adapter) && !CanSchedule(&Adapter));
    G.ResetStuck=0;SyncIrqFailure=1;unsigned W=G.Writes;
    CHECK(MtkMaliDdiResetEngine(&Adapter,&Reset)==STATUS_UNSUCCESSFUL && G.Writes==W && !Released);
    SyncIrqFailure=0;CHECK(MtkMaliDdiResetEngine(&Adapter,&Reset)==STATUS_SUCCESS);
    CHECK(Reset.LastAbortedFenceId==10 && Released==2 && Reasons[MaliDdiReset]==2 && CanSchedule(&Adapter));
    unsigned FirstUnmask=G.Writes;
    for(unsigned I=Start;I<G.Writes;I++)if((G.Offsets[I]==0x28 || G.Offsets[I]==0x1008 || G.Offsets[I]==0x2008) && G.Values[I]) {FirstUnmask=I;break;}
    CHECK(FirstUnmask<G.Writes && G.Offsets[FirstUnmask]==0x28 && !Adapter.InterruptPaused);
    CHECK(G.Reg[0x28/4]==0x81 && G.Reg[0x1008/4]==0x70007 && G.Reg[0x2008/4]==0xff00ff);End();
}
static void InterruptArrivalDuringRearm(void) {
    BeginManaged();CHECK(MtkMaliDdiConnectInterrupts(&Adapter)==STATUS_SUCCESS);
    SyncInjectBank=1;SyncInjectBits=1;SyncInjectFire=1;
    CHECK(MtkMaliDdiPump(&Adapter,1)==STATUS_SUCCESS && Adapter.InterruptPending==1 && !Adapter.Queue.Faulted);
    unsigned WakeBefore=WakeCount;Irql=DISPATCH_LEVEL;MtkMaliDdiDpcRoutine(&Adapter);Irql=PASSIVE_LEVEL;
    CHECK(WakeCount==WakeBefore+1);
    CHECK(MtkMaliDdiPump(&Adapter,2)==STATUS_GRAPHICS_GPU_EXCEPTION_ON_DEVICE);
    CHECK(Adapter.Queue.Faulted && D.Poisoned && !Notified && !Released && !G.Reg[0x20/4]);
    CHECK(!Adapter.Queue.EventPending && !Adapter.InterruptPending && Adapter.InterruptPaused);
    BOOLEAN Pending=TRUE;CHECK(MtkMaliDdiHasWork(&Adapter,&Pending)==STATUS_SUCCESS && !Pending);
    DXGKARG_RESETENGINE Reset={0};CHECK(MtkMaliDdiResetEngine(&Adapter,&Reset)==STATUS_SUCCESS && !Reset.LastAbortedFenceId);
    CHECK(CanSchedule(&Adapter) && !Adapter.InterruptPaused);End();
}
static void InterruptDomainValidation(void) {
    CM_PARTIAL_RESOURCE_DESCRIPTOR R[3];TestIrqResources(R);Begin();unsigned W=G.Writes;
    CHECK(MtkMaliDdiConfigureInterruptDomain(&Adapter,R,3)==STATUS_NOT_SUPPORTED && G.Writes==W);End();
    ManagedMode=1;Begin();W=G.Writes;
    CHECK(MtkMaliDdiConnectInterrupts(&Adapter)==STATUS_DEVICE_CONFIGURATION_ERROR && G.Writes==W);
    const UINT Counts[]={0,1,2,4,UINT32_MAX};
    for(UINT I=0;I<sizeof(Counts)/sizeof(Counts[0]);I++)
        CHECK(MtkMaliDdiConfigureInterruptDomain(&Adapter,R,Counts[I])==STATUS_INVALID_PARAMETER);
    CHECK(MtkMaliDdiConfigureInterruptDomain(&Adapter,0,3)==STATUS_INVALID_PARAMETER);
    CHECK(MtkMaliDdiConfigureInterruptDomain(&Adapter,(void*)((uintptr_t)R+1),3)==STATUS_INVALID_PARAMETER);
    CHECK(MtkMaliDdiConfigureInterruptDomain(&Adapter,(void*)(UINTPTR_MAX-7u),3)==STATUS_INVALID_PARAMETER);
    for(UINT I=0;I<16;I++) {
        TestIrqResources(R);
        switch(I) {
        case 0:R[2].Type=CmResourceTypeMemory;break;
        case 1:R[2].Flags=CM_RESOURCE_INTERRUPT_LATCHED;break;
        case 2:R[2].Flags=CM_RESOURCE_INTERRUPT_MESSAGE;break;
        case 3:R[2].Flags=CM_RESOURCE_INTERRUPT_SECONDARY_INTERRUPT;break;
        case 4:R[2].Flags=0x8000;break;
        case 5:R[2].u.Interrupt.Level=0;break;
        case 6:R[2].u.Interrupt.Level=DISPATCH_LEVEL;break;
        case 7:R[2].u.Interrupt.Level=PROFILE_LEVEL;break;
        case 8:R[2].u.Interrupt.Level=255;break;
        case 9:
#if defined(NT_PROCESSOR_GROUPS)
            R[2].u.Interrupt.Group=1;
#else
            R[2].u.Interrupt.Level|=1u<<16;
#endif
            break;
        case 10:R[2].u.Interrupt.Vector=0;break;
        case 11:R[2].u.Interrupt.Vector=R[0].u.Interrupt.Vector;break;
        case 12:R[2].u.Interrupt.Affinity=0;break;
        case 13:R[2].ShareDisposition=CmResourceShareUndetermined;break;
        case 14:R[2].ShareDisposition=255;break;
        case 15:R[0].u.Interrupt.Level=DISPATCH_LEVEL;break;
        }
        CHECK(MtkMaliDdiConfigureInterruptDomain(&Adapter,R,3)==STATUS_DEVICE_CONFIGURATION_ERROR);
        CHECK(!Adapter.InterruptLevelMask && !Adapter.InterruptSyncIrql && G.Writes==W);
    }
    TestIrqResources(R);Irql=DISPATCH_LEVEL;
    CHECK(MtkMaliDdiConfigureInterruptDomain(&Adapter,R,3)==STATUS_INVALID_PARAMETER);Irql=PASSIVE_LEVEL;
    R[0].ShareDisposition=CmResourceShareShared;R[0].Flags=CM_RESOURCE_INTERRUPT_POLICY_INCLUDED;
    R[1].ShareDisposition=CmResourceShareDriverExclusive;R[1].Flags=CM_RESOURCE_INTERRUPT_WAKE_HINT;
    CHECK(MtkMaliDdiConfigureInterruptDomain(&Adapter,R,3)==STATUS_SUCCESS && G.Writes==W);
    R[2].u.Interrupt.Level=8;
    CHECK(MtkMaliDdiConfigureInterruptDomain(&Adapter,R,3)==STATUS_DEVICE_BUSY && Adapter.InterruptSyncIrql==7);
    SyncLevel=4;CHECK(MtkMaliDdiConnectInterrupts(&Adapter)==STATUS_DEVICE_CONFIGURATION_ERROR && !IrqConnected(&Adapter) && G.Writes==W);
    SyncLevel=5;CHECK(MtkMaliDdiConnectInterrupts(&Adapter)==STATUS_SUCCESS);End();
}
static void InterruptPriorityBoundaries(void) {
    for(UINT Variant=0;Variant<3;Variant++) {
        ManagedMode=1;Begin();CM_PARTIAL_RESOURCE_DESCRIPTOR R[3];TestIrqResources(R);
        for(UINT I=0;I<3;I++)R[I].u.Interrupt.Level=Variant==0?DISPATCH_LEVEL+1:PROFILE_LEVEL-1;
        if(Variant==2){R[1].u.Interrupt.Level=DISPATCH_LEVEL+1;R[2].u.Interrupt.Level=7;}
        KIRQL Maximum=(KIRQL)R[0].u.Interrupt.Level;
        CHECK(MtkMaliDdiConfigureInterruptDomain(&Adapter,R,3)==STATUS_SUCCESS);
        CHECK(Adapter.InterruptSyncIrql==Maximum);
        SyncLevel=Maximum;CHECK(MtkMaliDdiConnectInterrupts(&Adapter)==STATUS_SUCCESS);
        /* Descriptors are consumed during configuration, never retained. */
        RtlZeroMemory(R,sizeof(R));G.Reg[0x1000/4]=1;
        KIRQL Source=Variant==2?DISPATCH_LEVEL+1:Maximum;Irql=Source;
        CHECK(MtkMaliDdiInterruptRoutine(&Adapter,0) && Irql==Source && !TestIrqLockHeld);
        CHECK(Adapter.InterruptPending==2 && G.Reg[0x1000/4]==1);
        G.Reg[0x1000/4]=0;Irql=PASSIVE_LEVEL;
        CHECK(MtkMaliDdiDisconnectInterrupts(&Adapter)==STATUS_SUCCESS);End();
    }
}
static void InterruptDeferredSource(void) {
    /* A level-6 source deferred while the level-5 ISR held the lock at 7. */
    CHECK(Irql==5 && !TestIrqLockHeld);G.Reg[0x20/4]=1;Irql=6;
    CHECK(MtkMaliDdiInterruptRoutine(&Adapter,0));CHECK(Irql==6 && !TestIrqLockHeld);Irql=5;
}
static void InterruptOtherCpuDisconnect(void) {
    /* Deterministic interleaving: another CPU wins the lock after our initial
       connected check, then disconnects before this CPU acquires it. */
    IRQ_CHANGE C={&Adapter,IrqDisconnect,0,STATUS_SUCCESS};
    CHECK(Irql==7 && !TestIrqLockHeld && IrqAtInterrupt(&C) && C.Called && C.Status==STATUS_SUCCESS);
}
static void InterruptDistinctLevels(void) {
    BeginManaged();CHECK(MtkMaliDdiConnectInterrupts(&Adapter)==STATUS_SUCCESS);
    unsigned R=G.Reads,W=G.Writes,A=TestIrqAcquires;
    const KIRQL Bad[]={DISPATCH_LEVEL,3,4,8,PROFILE_LEVEL,HIGH_LEVEL};
    for(UINT I=0;I<sizeof(Bad)/sizeof(Bad[0]);I++) {
        /* Not a DIRQL: untouched. Above the lock: status only, nothing asserted. */
        Irql=Bad[I];CHECK(!MtkMaliDdiInterruptRoutine(&Adapter,0));
        CHECK(G.Reads==R+(Bad[I]>DISPATCH_LEVEL?3u:0u) && G.Writes==W && TestIrqAcquires==A && Irql==Bad[I]);
        R=G.Reads;
    }
    CHECK(!Adapter.InterruptIrqlFault && !Adapter.InterruptPending);
    static const uint32_t Raw[3]={0x20,0x1000,0x2000};
    for(UINT I=0;I<3;I++) {
        G.Reg[Raw[I]/4]=1;Irql=(KIRQL)(5+I);CHECK(MtkMaliDdiInterruptRoutine(&Adapter,0));
        CHECK(Irql==5+I && !TestIrqLockHeld && Adapter.InterruptPending==((1u<<(I+1))-1));
        CHECK(G.Reg[Raw[I]/4]==1);
    }
    CHECK(TestIrqAcquires==A+3 && TestIrqAcquires==TestIrqReleases);
    for(UINT I=0;I<3;I++)G.Reg[Raw[I]/4]=0;
    Irql=PASSIVE_LEVEL;CHECK(MtkMaliDdiDisconnectInterrupts(&Adapter)==STATUS_SUCCESS);
    CHECK(MtkMaliDdiConnectInterrupts(&Adapter)==STATUS_SUCCESS);
    unsigned Q=DpcsQueued;G.Reg[0x1000/4]=1;Irql=5;TestIrqAfterLower=InterruptDeferredSource;
    CHECK(MtkMaliDdiInterruptRoutine(&Adapter,0));
    CHECK(Irql==5 && !TestIrqLockHeld && Adapter.InterruptPending==3 && DpcsQueued==Q+2);
    CHECK(G.Reg[0x20/4]==1 && G.Reg[0x1000/4]==1);
    G.Reg[0x20/4]=G.Reg[0x1000/4]=0;Irql=PASSIVE_LEVEL;
    CHECK(MtkMaliDdiDisconnectInterrupts(&Adapter)==STATUS_SUCCESS);
    CHECK(MtkMaliDdiConnectInterrupts(&Adapter)==STATUS_SUCCESS);
    R=G.Reads;W=G.Writes;Q=DpcsQueued;Irql=5;TestIrqBeforeAcquire=InterruptOtherCpuDisconnect;
    CHECK(!MtkMaliDdiInterruptRoutine(&Adapter,0));
    CHECK(Irql==5 && !IrqConnected(&Adapter) && !TestIrqLockHeld && DpcsQueued==Q);
    CHECK(G.Reads==R+3 && G.Writes==W+3 && !Adapter.InterruptPending);
    Irql=PASSIVE_LEVEL;End();
}
/* ---- CPU paging operations ------------------------------------------- */
static __declspec(align(4096)) uint8_t FakePages[4][4096];
static const uint64_t FakePa[4]={0x50010000,0x50011000,0x50012000,0x50013000};
static unsigned PageMaps,PageUnmaps,PageCleans,PageInvalidates,PageUncached,PageLive,PageMapFail;
static int PageIoContext;
static NTSTATUS FakeMap(void *X,uint64_t Pa,uint32_t Flags,void **Cpu) {
    CHECK(X==&PageIoContext && Cpu && GateHeld && Irql==PASSIVE_LEVEL && !(Pa&4095u) && PageLive<2 && !(Flags&~3u));
    if(PageMapFail && ++PageMaps==PageMapFail)return STATUS_INSUFFICIENT_RESOURCES;
    for(unsigned I=0;I<4;I++)if(FakePa[I]==Pa) {
        if(!PageMapFail)++PageMaps;++PageLive;
        if(Flags&MALI_DDI_PAGE_DEVICE_WROTE)++PageInvalidates;
        if(Flags&MALI_DDI_PAGE_UNCACHED)++PageUncached;
        *Cpu=FakePages[I];return STATUS_SUCCESS;
    }
    CHECK(0);return STATUS_INVALID_PARAMETER;
}
static void FakeUnmap(void *X,void *Cpu,BOOLEAN Written) {
    CHECK(X==&PageIoContext && Cpu && PageLive && GateHeld);--PageLive;++PageUnmaps;if(Written)++PageCleans;
}
static struct {MDL Mdl;PFN_NUMBER Pfn[2];} TestMdl;
static void PagingReset(void) {
    for(unsigned I=0;I<4;I++)for(unsigned J=0;J<4096;J++)FakePages[I][J]=(uint8_t)(0x10*I+(J&15));
    PageMaps=PageUnmaps=PageCleans=PageInvalidates=PageUncached=PageLive=PageMapFail=0;
    RtlZeroMemory(&TestMdl,sizeof(TestMdl));TestMdl.Mdl.ByteCount=8192;TestMdl.Pfn[0]=0x50012;TestMdl.Pfn[1]=0x50013;
}
static NTSTATUS Paging(DXGKARG_BUILDPAGINGBUFFER *B) {return MtkMaliDdiBuildPagingBuffer(&Adapter,B);}
static void PagingOperations(void) {
    Begin();PagingReset();DXGKARG_BUILDPAGINGBUFFER B;
    /* Every operation value VidMm can send: never refused as unsupported. */
    for(UINT Op=0;Op<=DXGK_OPERATION_NOTIFY_ALLOC;Op++) {
        RtlZeroMemory(&B,sizeof(B));B.Operation=(DXGK_BUILDPAGINGBUFFER_OPERATION)Op;
        if(Op==DXGK_OPERATION_UPDATE_PAGE_TABLE || Op==DXGK_OPERATION_FLUSH_TLB)continue;
        CHECK(Paging(&B)!=STATUS_NOT_SUPPORTED && !PageMaps && !ApertureLive);
    }
    RtlZeroMemory(&B,sizeof(B));B.Operation=DXGK_OPERATION_NOTIFY_RESIDENCY;B.NotifyResidency.Resident=1;
    CHECK(Paging(&B)==STATUS_SUCCESS && Adapter.LastPagingStatus==STATUS_SUCCESS);
    MALI_DDI_PAGE_IO Io={&PageIoContext,FakeMap,FakeUnmap},Bad={&PageIoContext,FakeMap,0};
    CHECK(MtkMaliDdiSetPageIo(&Adapter,&Bad)==STATUS_INVALID_PARAMETER && MtkMaliDdiSetPageIo(&Adapter,0)==STATUS_INVALID_PARAMETER);
    /* No aperture limit yet: the table cannot be created. */
    CHECK(MtkMaliDdiSetPageIo(&Adapter,&Io)==STATUS_SUCCESS);
    struct {MDL Mdl;PFN_NUMBER Pfn[2];} Map={0};Map.Mdl.ByteCount=8192;Map.Pfn[0]=0x50010;Map.Pfn[1]=0x50011;
    RtlZeroMemory(&B,sizeof(B));B.Operation=DXGK_OPERATION_MAP_APERTURE_SEGMENT;B.MapApertureSegment.SegmentId=1;
    B.MapApertureSegment.OffsetInPages=2;B.MapApertureSegment.NumberOfPages=2;B.MapApertureSegment.pMdl=&Map.Mdl;
    CHECK(Paging(&B)==STATUS_DEVICE_NOT_READY && !ApertureLive);
    Adapter.ApertureCommitLimit=16u*4096u;ApertureFail=1;CHECK(Paging(&B)==STATUS_NO_MEMORY && !ApertureLive);ApertureFail=0;
    B.MapApertureSegment.SegmentId=2;CHECK(Paging(&B)==STATUS_INVALID_PARAMETER && !ApertureLive);
    B.MapApertureSegment.SegmentId=1;B.MapApertureSegment.OffsetInPages=15;
    CHECK(Paging(&B)==STATUS_INVALID_PARAMETER && ApertureLive && Adapter.AperturePages==16);
    for(unsigned I=0;I<16;I++)CHECK(!Adapter.Aperture[I]);
    B.MapApertureSegment.OffsetInPages=2;B.MapApertureSegment.MdlOffset=1;CHECK(Paging(&B)==STATUS_INVALID_PARAMETER);
    Map.Pfn[1]=0;B.MapApertureSegment.MdlOffset=0;CHECK(Paging(&B)==STATUS_INVALID_PARAMETER && !Adapter.Aperture[2]);
    Map.Pfn[1]=0x50011;B.MapApertureSegment.pMdl=0;CHECK(Paging(&B)==STATUS_INVALID_PARAMETER);
    B.MapApertureSegment.pMdl=&Map.Mdl;CHECK(Paging(&B)==STATUS_SUCCESS);
    CHECK(Adapter.Aperture[2]==0x50010 && Adapter.Aperture[3]==0x50011 && !Adapter.Aperture[1] && !Adapter.Aperture[4]);
    B.MapApertureSegment.NumberOfPages=0;B.MapApertureSegment.OffsetInPages=99;CHECK(Paging(&B)==STATUS_SUCCESS);
    /* FILL: a 32-bit pattern from the first destination byte across two aperture pages. */
    RtlZeroMemory(&B,sizeof(B));B.Operation=DXGK_OPERATION_FILL;B.Fill.Destination.SegmentId=1;
    B.Fill.Destination.SegmentAddress.QuadPart=2*4096+4;B.Fill.FillSize=4096;B.Fill.FillPattern=0x11223344;
    uint8_t Saved[4];RtlCopyMemory(Saved,FakePages[0],4);
    CHECK(Paging(&B)==STATUS_SUCCESS && PageMaps==2 && PageUnmaps==2 && PageCleans==2 && PageInvalidates==2 && !PageLive);
    CHECK(!memcmp(FakePages[0],Saved,4) && FakePages[0][4]==0x44 && FakePages[0][5]==0x33 && FakePages[0][7]==0x11);
    CHECK(FakePages[0][4095]==0x11 && FakePages[1][0]==0x44 && FakePages[1][3]==0x11 && FakePages[1][4]==0x10+4);
    /* Unmapped aperture page or no aperture segment: refused before any write. */
    B.Fill.Destination.SegmentAddress.QuadPart=3*4096;B.Fill.FillSize=8192;unsigned M=PageMaps;
    CHECK(Paging(&B)==STATUS_INVALID_PARAMETER && PageMaps==M);
    B.Fill.Destination.SegmentId=0;B.Fill.FillSize=4;CHECK(Paging(&B)==STATUS_INVALID_PARAMETER && PageMaps==M);
    B.Fill.Destination.SegmentId=1;B.Fill.Destination.SegmentAddress.QuadPart=-4096;CHECK(Paging(&B)==STATUS_INVALID_PARAMETER);
    /* TRANSFER aperture -> MDL, two whole pages: source invalidated, destination cleaned. */
    RtlZeroMemory(&B,sizeof(B));B.Operation=DXGK_OPERATION_TRANSFER;B.Transfer.TransferSize=8192;
    B.Transfer.Source.SegmentId=1;B.Transfer.Source.SegmentAddress.QuadPart=2*4096;B.Transfer.Destination.pMdl=&TestMdl.Mdl;
    PageMaps=PageCleans=PageInvalidates=0;
    CHECK(Paging(&B)==STATUS_SUCCESS && PageMaps==4 && PageCleans==2 && PageInvalidates==2 && !PageLive);
    CHECK(!memcmp(FakePages[2],FakePages[0],4096) && !memcmp(FakePages[3],FakePages[1],4096));
    /* MDL -> aperture with MdlOffset and TransferOffset on the segment side. */
    for(unsigned J=0;J<4096;J++)FakePages[3][J]=(uint8_t)(0xa0+(J&7));
    RtlZeroMemory(&B,sizeof(B));B.Operation=DXGK_OPERATION_TRANSFER;B.Transfer.TransferSize=16;B.Transfer.MdlOffset=1;
    B.Transfer.Source.pMdl=&TestMdl.Mdl;B.Transfer.Destination.SegmentId=1;
    B.Transfer.Destination.SegmentAddress.QuadPart=2*4096;B.Transfer.TransferOffset=32;
    CHECK(Paging(&B)==STATUS_SUCCESS && !memcmp(FakePages[0]+32,FakePages[3],16) && FakePages[0][48]!=0xa0);
    B.Transfer.MdlOffset=2;M=PageMaps;CHECK(Paging(&B)==STATUS_INVALID_PARAMETER && PageMaps==M);
    TestMdl.Mdl.ByteOffset=8;B.Transfer.MdlOffset=0;CHECK(Paging(&B)==STATUS_INVALID_PARAMETER);TestMdl.Mdl.ByteOffset=0;
    /* A mapping failure stops at the first page, every mapped window released. */
    B.Transfer.TransferSize=8192;B.Transfer.MdlOffset=0;B.Transfer.TransferOffset=0;PageMaps=0;PageMapFail=2;
    CHECK(Paging(&B)==STATUS_INSUFFICIENT_RESOURCES && !PageLive);PageMapFail=0;
    /* UNMAP points the range at the dummy page; MAP2 takes an ADL. */
    RtlZeroMemory(&B,sizeof(B));B.Operation=DXGK_OPERATION_UNMAP_APERTURE_SEGMENT;B.UnmapApertureSegment.SegmentId=1;
    B.UnmapApertureSegment.OffsetInPages=2;B.UnmapApertureSegment.NumberOfPages=2;B.UnmapApertureSegment.DummyPage.QuadPart=0x5001f000;
    CHECK(Paging(&B)==STATUS_SUCCESS && Adapter.Aperture[2]==0x5001f && Adapter.Aperture[3]==0x5001f);
    B.UnmapApertureSegment.OffsetInPages=15;CHECK(Paging(&B)==STATUS_INVALID_PARAMETER);
    B.UnmapApertureSegment.SegmentId=2;B.UnmapApertureSegment.OffsetInPages=2;CHECK(Paging(&B)==STATUS_INVALID_PARAMETER);
    RtlZeroMemory(&B,sizeof(B));B.Operation=DXGK_OPERATION_MAP_APERTURE_SEGMENT2;B.MapApertureSegment2.SegmentId=1;
    B.MapApertureSegment2.OffsetInPages=5;B.MapApertureSegment2.NumberOfPages=2;B.MapApertureSegment2.AdlOffset=1;
    B.MapApertureSegment2.Adl.PageCount=3;B.MapApertureSegment2.Adl.Flags.Contiguous=1;B.MapApertureSegment2.Adl.BasePageNumber=0x50010;
    CHECK(Paging(&B)==STATUS_SUCCESS && Adapter.Aperture[5]==0x50011 && Adapter.Aperture[6]==0x50012);
    DXGK_PAGE_NUMBER List[2]={0x50013,0x50010};B.MapApertureSegment2.Adl.Flags.Contiguous=0;B.MapApertureSegment2.Adl.Pages=List;
    B.MapApertureSegment2.Adl.PageCount=2;B.MapApertureSegment2.AdlOffset=0;
    CHECK(Paging(&B)==STATUS_SUCCESS && Adapter.Aperture[5]==0x50013 && Adapter.Aperture[6]==0x50010);
    B.MapApertureSegment2.AdlOffset=1;CHECK(Paging(&B)==STATUS_INVALID_PARAMETER);
    /* The paging fence needs the paging process's tables (Vm): none here. */
    RtlZeroMemory(&B,sizeof(B));B.Operation=DXGK_OPERATION_SIGNAL_MONITORED_FENCE;B.hSystemContext=C;
    B.SignalMonitoredFence.MonitoredFenceGpuVa=0x80000000;CHECK(Paging(&B)==STATUS_INVALID_PARAMETER && !PageLive);
    End();CHECK(!ApertureLive && !Adapter.Aperture);
}
/* Paging buffers complete in node order without a GPU stage. */
static void PagingSubmissions(void) {
    Begin();DXGKARG_SUBMITCOMMANDVIRTUAL A={0};A.hContext=C;A.Flags.Paging=1;
    unsigned N=Prepared,W=G.Writes;A.SubmissionFenceId=5;
    CHECK(MtkMaliDdiSubmitCommandVirtual(&Adapter,&A)==STATUS_SUCCESS && Prepared==N && WakeCount==1);
    CHECK(MtkMaliDdiPump(&Adapter,1)==STATUS_SUCCESS && Notified==1 && G.Writes==W && !D.BoundSpaces);
    CHECK(LastNotify.InterruptType==DXGK_INTERRUPT_DMA_COMPLETED && LastNotify.DmaCompleted.SubmissionFenceId==5);
    /* Behind a hardware packet: completed only after it, in one pump. */
    CHECK(Submit(6)==STATUS_SUCCESS);A.SubmissionFenceId=7;A.Flags.Resubmission=1;
    CHECK(MtkMaliDdiSubmitCommandVirtual(&Adapter,&A)==STATUS_SUCCESS);A.Flags.Resubmission=0;
    CHECK(MtkMaliDdiPump(&Adapter,2)==STATUS_SUCCESS && D.Jobs[0].Active && Notified==1);
    Completion(&G,0,1,0);CHECK(MtkMaliDdiPump(&Adapter,3)==STATUS_SUCCESS && Notified==3 && Released==1);
    CHECK(LastNotify.DmaCompleted.SubmissionFenceId==7);
    /* Three queued: two complete per pump, then the worker is woken again. */
    for(unsigned F=8;F<11;F++){A.SubmissionFenceId=F;CHECK(MtkMaliDdiSubmitCommandVirtual(&Adapter,&A)==STATUS_SUCCESS);}
    unsigned K=WakeCount;CHECK(MtkMaliDdiPump(&Adapter,4)==STATUS_SUCCESS && Notified==5 && WakeCount==K+1);
    CHECK(MtkMaliDdiPump(&Adapter,5)==STATUS_SUCCESS && Notified==6 && WakeCount==K+1 && !Adapter.Queue.Count);
    /* A faulted node refuses new paging work cleanly. */
    Adapter.Queue.Faulted=1;A.SubmissionFenceId=11;
    CHECK(MtkMaliDdiSubmitCommandVirtual(&Adapter,&A)==STATUS_GRAPHICS_GPU_EXCEPTION_ON_DEVICE);Adapter.Queue.Faulted=0;
    A.hContext=(HANDLE)((char*)C+1);CHECK(MtkMaliDdiSubmitCommandVirtual(&Adapter,&A)==STATUS_INVALID_PARAMETER);
    End();
}
/* Adapter-wide TDR recovery never fails the DDI; a failed reset keeps the node not-ready. */
static void TimeoutResetRestart(void) {
    Begin();CHECK(Submit(60)==STATUS_SUCCESS && Submit(61)==STATUS_SUCCESS && MtkMaliDdiPump(&Adapter,1)==STATUS_SUCCESS);
    CHECK(MtkMaliDdiResetFromTimeout(&Adapter)==STATUS_SUCCESS && Adapter.LastResetStatus==STATUS_SUCCESS);
    CHECK(!CanSchedule(&Adapter) && !Adapter.Queue.ActiveValid && !Adapter.Queue.Count && Released==2 && Reasons[MaliDdiReset]==2);
    CHECK(Submit(62)==STATUS_DEVICE_NOT_READY);
    CHECK(MtkMaliDdiRestartFromTimeout(&Adapter)==STATUS_SUCCESS && Adapter.LastResetStatus==STATUS_SUCCESS && CanSchedule(&Adapter));
    CHECK(Submit(62)==STATUS_SUCCESS && MtkMaliDdiPump(&Adapter,2)==STATUS_SUCCESS);
    G.ResetStuck=1;
    CHECK(MtkMaliDdiResetFromTimeout(&Adapter)==STATUS_SUCCESS && Adapter.LastResetStatus==STATUS_IO_TIMEOUT);
    CHECK(MtkMaliDdiRestartFromTimeout(&Adapter)==STATUS_SUCCESS && Adapter.LastResetStatus==STATUS_DEVICE_NOT_READY);
    CHECK(!CanSchedule(&Adapter) && Submit(63)==STATUS_DEVICE_NOT_READY);
    G.ResetStuck=0;CHECK(MtkMaliDdiResetFromTimeout(&Adapter)==STATUS_SUCCESS && Adapter.LastResetStatus==STATUS_SUCCESS);
    CHECK(MtkMaliDdiRestartFromTimeout(&Adapter)==STATUS_SUCCESS && CanSchedule(&Adapter) && Released==3);
    Irql=DISPATCH_LEVEL;CHECK(MtkMaliDdiResetFromTimeout(&Adapter)==STATUS_INVALID_PARAMETER);Irql=PASSIVE_LEVEL;
    End();
}
/* An ISR at a DIRQL the shared lock cannot use masks every asserted source
   lock-free and switches to polled completion instead of leaving a level
   interrupt storming. Rearm then keeps the sources masked. */
static void InterruptWrongIrqlMask(void) {
    BeginManaged();CHECK(MtkMaliDdiConnectInterrupts(&Adapter)==STATUS_SUCCESS);
    CHECK(G.Reg[0x28/4] && G.Reg[0x1008/4] && G.Reg[0x2008/4]);
    unsigned Q=DpcsQueued,A=TestIrqAcquires,LR=LockFreeReads,LW=LockFreeWrites;
    G.Reg[0x1000/4]=1;Irql=8;
    CHECK(MtkMaliDdiInterruptRoutine(&Adapter,0) && Irql==8 && !TestIrqLockHeld && TestIrqAcquires==A);
    CHECK(!G.Reg[0x28/4] && !G.Reg[0x1008/4] && !G.Reg[0x2008/4] && G.Reg[0x1000/4]==1);
    CHECK(Adapter.InterruptIrqlFault && Adapter.InterruptPending==2 && DpcsQueued==Q+1);
    CHECK(LockFreeReads==LR+3 && LockFreeWrites==LW+3);
    CHECK(!MtkMaliDdiInterruptRoutine(&Adapter,0) && DpcsQueued==Q+1);
    G.Reg[0x1000/4]=0;Irql=PASSIVE_LEVEL;
    CHECK(MtkMaliDdiPump(&Adapter,1)==STATUS_SUCCESS);
    CHECK(!G.Reg[0x28/4] && !G.Reg[0x1008/4] && !G.Reg[0x2008/4] && IrqConnected(&Adapter) && !Adapter.InterruptPending);
    CHECK(MtkMaliDdiDisconnectInterrupts(&Adapter)==STATUS_SUCCESS);End();
}
int TestMain(void) {
    InterruptDomainValidation();InterruptDistinctLevels();InterruptWrongIrqlMask();InterruptPriorityBoundaries();if(FirstFailure)return (int)FirstFailure;
    LifecycleAndCompletion();PreemptionAndReset();RejectedAndRoot();PagingAndArguments();ResetThenRestartFailure();WorkerLifecycle();WorkerFailures();PreemptArrivesDuringCompletion();InterruptLifecycle();InterruptFailures();InterruptFaultAndReset();InterruptArrivalDuringRearm();PagingOperations();PagingSubmissions();TimeoutResetRestart();return (int)FirstFailure;
}
