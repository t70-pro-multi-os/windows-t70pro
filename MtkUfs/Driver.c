/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <ntddk.h>
#define T70_TRACE_DRIVER "MtkUfs"
#define T70_TRACE_FAILURES_ONLY
#include "../Tools/T70DriverTrace.h"
#include <ntddscsi.h>
#include <storport.h>
#include <Library/MtkUfsTransport.h>
#include <Library/MtkUfsCore.h>
#include <Library/MtkUfsPower.h>
#include "GptView.h"
/* Initial-D0, legacy UFSHCI transport. No PCI/SMC guesses, clock/power/reset,
 * RPMB, boot LUs or firmware updates. LU2 is presented as the sole Windows
 * disk (BTL 0:0:0). No installation is authorized.
 *
 * Crash dump and hibernation file writes (dumpstorport, ArgumentString
 * "dump=1;", DUMP_MODE_CRASH or DUMP_MODE_HIBER; memory marking and resume
 * are refused, see UfsDumpFind): the dump copy of this driver takes the host
 * over from the live one with MMIO and stalls only.
 *  - Its registers are the live mapping (dumpstorport replays the live
 *    adapter's StorPortGetDeviceBase list) and its DMA area is the
 *    DumpRegion storport allocates for the live RequestedDumpBufferSize; it
 *    allocates nothing and writes no registry.
 *  - It touches the controller only if the live extension (MiniportDumpData)
 *    shows the host enabled and clocked: Ready, or detached by an idle
 *    ScsiStopAdapter, in power state Active, DevicePreparing,
 *    DevicePrepared or a live HostRestarting. MtkUfsPower has PRM gate the
 *    reference clock and the leaf clocks only after StopHost (VEMC stays
 *    on), and PRM, ACPI and the Infra resets are out of reach in dump mode;
 *    after StopHost, a fault or a SHUTDOWN request (HCE off) the dump copy
 *    refuses without an MMIO access.
 *  - It masks interrupts and drains or clears every live slot,
 *    stops both lists and clears their bases, leaves Hibernate8 if the
 *    link is in it (DME_SET VS_UNIPROPOWERDOWNCONTROL 0, then
 *    DME_HIBERNATE_EXIT, as Linux ufs-mediatek), attaches the transport to
 *    the DumpRegion and sends NOP, device-WLUN ACTIVE and READ CAPACITY(16)
 *    with the LU2 capacity gate.
 *  - Every wait is a counted stall loop (the interrupt clock stands still);
 *    every request is complete when HwStartIo returns, with its status, a
 *    command error or SRB_STATUS_TIMEOUT.
 * A crash dump starts from the running host. Hibernation and Fast Startup
 * write after the S4 D3, which MtkUfsPower ends after the miniport
 * PrepareDevice (device powered down; no PRM PrepareStop, StopHost or
 * Release); storport's ScsiStopAdapter then detaches the idle lists and the
 * dump copy takes the host over from there. On the D0 that follows,
 * ScsiRestartAdapter leaves the DevicePrepared host to MtkUfsPower, which
 * brings it up cold (PRM Hibernate8 entry, StopHost on the detached host,
 * PRM Restore, RestartHost): after a resume, firmware and the boot manager
 * have run the controller since; after an abandoned hibernation it is as
 * this driver or the dump copy left it. */
#define UFS_MMIO 0x11270000ULL
#define UFS_MMIO_BYTES 0x2300U
#define UFS_HANDOFF 0x43f7f0b0ULL
#define UFS_TICK_US 10000U
#define UFS_INIT_TIMEOUT_100NS 10000000ULL
#define UFS_MAX_TIMEOUT_100NS 300000000ULL
#define UFS_FLUSH_RETRIES 2U
#define UFS_HIBERN8_TIMEOUT_100NS 150000ULL
#define UFS_HIBERN8_POLL_US 1000U
#define UFS_STOP_RETRY_US 1000U
#define UFS_STOP_RETRY_MAX 100U
#define UFS_DPC_WORK_START 0x00000001U
#define UFS_DPC_WORK_INTERRUPT 0x00000002U
#define UFS_DPC_WORK_TIMER 0x00000004U
#define UFS_DPC_WORK_STOP 0x00000008U
#define UFS_DPC_WORK_RESTART 0x00000010U
#define UFS_DPC_WORK_INITIALIZE 0x00000020U
#define UFS_DPC_WORK_POWER 0x00000040U
/* A DPC queues itself again for work that arrived while it ran, or for an
 * interrupt status it found pending when it unmasked IE. Past this many such
 * rounds in a row it stops: IE stays masked and the work waits for the
 * UFS_STOP_RETRY_US timer, so a source that re-asserts as soon as it is
 * acknowledged cannot hold a processor at DISPATCH_LEVEL until the DPC
 * watchdog (0x133) fires. A DPC queued from outside (ISR, timer, StartIo, a
 * power request) starts a new count. */
#define UFS_DPC_CHAIN_MAX 8U
/* DME_GET of the link attributes at Ready, from the DPC: 10 us polls, at
 * most 100 us an attribute. */
#define UFS_LINK_POLL_US 10U
#define UFS_LINK_POLLS 10U
#define UFS_POWER_TIMEOUT_100NS 50000000ULL
/* Dump mode waits: counted polls UFS_DUMP_POLL_US apart. */
#define UFS_DUMP_POLL_US 10U
#ifndef UFS_DUMP_POLLS_PER_SECOND
#define UFS_DUMP_POLLS_PER_SECOND (1000000U/UFS_DUMP_POLL_US)
#endif
#define UFS_DUMP_SIGNATURE 0x44534655U   /* "UFSD": a live extension MiniportDumpData may name */
#define UFS_DUMP_REGION_BYTES (MTK_UFS_DMA_BYTES+1023U)
#define UFS_DUMP_RECOVERIES 2U
#define UFS_DUMP_MAX_SECONDS 30U
#define UFS_DUMP_DEFAULT_SECONDS 10U
/* The hibernation dump stack (DUMP_MODE_HIBER: hibernation and Fast Startup)
 * loads only when this is nonzero. It needs the S4 D3 of MtkUfsPower 0.2.6.0
 * or later, which keeps the host powered for it. */
#ifndef UFS_DUMP_HIBERNATION
#define UFS_DUMP_HIBERNATION 1
#endif
#define UFS_IS_TRANSFER_COMPLETE 1U
#define UFS_IS_UPMS  (1U<<4)
#define UFS_IS_UHXS  (1U<<5)
#define UFS_IS_UHES  (1U<<6)
#define UFS_IS_UCCS  (1U<<10)
#define UFS_HCS_UCRDY (1U<<3)
#define UFS_UIC_DME_SET 0x02U
#define UFS_UIC_HIBERNATE_EXIT 0x18U
#define UFS_DME_POWERDOWN 0xD0A8U        /* VS_UNIPROPOWERDOWNCONTROL */
#define UFS_LINK_UP 2U                   /* T70 link probe (0x22C8) states, Linux VS_LINK_* */
#define UFS_LINK_HIBERNATE8 3U
typedef struct {
  SRB_IO_CONTROL Header;
  UCHAR Request[MTK_UFS_POWER_REQUEST_BYTES];
} UFS_POWER_WIRE_BUFFER;
C_ASSERT(sizeof(SRB_IO_CONTROL)==28);
C_ASSERT(sizeof(UFS_POWER_WIRE_BUFFER)==92);
C_ASSERT(FIELD_OFFSET(UFS_POWER_WIRE_BUFFER,Request)==28);
C_ASSERT(sizeof(MTK_UFS_POWER_SRB_SIGNATURE)==RTL_FIELD_SIZE(SRB_IO_CONTROL,Signature)+1);

typedef enum {
  UfsPowerOpNone,
  UfsPowerOpPrepareDevice,
  UfsPowerOpStopHost,
  UfsPowerOpRestartHost
} UFS_POWER_OP;
typedef enum {
  UfsPowerPhaseIdle,
  UfsPowerPhaseWaitDrain,
  UfsPowerPhaseReadBkops,
  UfsPowerPhaseDisableBkops,
  UfsPowerPhaseVerifyBkops,
  UfsPowerPhaseFlush,
  UfsPowerPhasePowerDown,
  UfsPowerPhaseStopHost,
  UfsPowerPhaseStopPoll,
  UfsPowerPhaseStopDetached,
  UfsPowerPhaseRestartNop,
  UfsPowerPhaseRestartActive,
  UfsPowerPhaseRestartLiveActive,
  UfsPowerPhaseRestartCapacity
} UFS_POWER_PHASE;

typedef enum { UfsStopped, UfsStarting, UfsNop, UfsCapacity, UfsReady, UfsGptHeader, UfsGptEntries, UfsUnitDescriptor } UFS_STAGE;
typedef enum { UfsShutdownNone, UfsShutdownCache, UfsShutdownPowerDown, UfsShutdownHibernate8 } UFS_SHUTDOWN_PHASE;
typedef enum { UfsStopNone, UfsStopDisableHce, UfsStopDetachLists } UFS_STOP_MODE;
/* Initialization and stop events, kept like MtkFindAdapter under
 * Services\MtkUfs\Parameters\Device as REG_BINARY MtkInit, so a started
 * adapter without a disk can be explained from WinPE with reg query. Line is
 * the Driver.c source line of the event; Regs is the host controller at the
 * newest event; Busy and NoDevice count requests refused before Ready. */
#define UFS_NOTE_SLOTS 16U
#define UFS_RECORD_WRITES 64U
typedef struct {
  USHORT Line; UCHAR Stage, Status;
  ULONG Value, Ms;
} UFS_NOTE;
typedef struct {
  ULONG Version, Count, Writes, Busy, NoDevice, Reserved;
  ULONG Regs[20];
  UFS_NOTE Notes[UFS_NOTE_SLOTS];
} UFS_INIT_RECORD;
C_ASSERT(sizeof(UFS_NOTE)==12);
C_ASSERT(sizeof(UFS_INIT_RECORD)==24+80+12*UFS_NOTE_SLOTS);
/* Link state and I/O since start, kept beside MtkInit as REG_BINARY MtkIo
 * on link setup and at most once every two seconds for failed or very
 * slow requests. Normal completions only update the in-memory totals.
 *  - Link: the local UniPro attributes after Ready (UfsLinkAttributes
 *    order); LinkRead bit n is set when Link[n] was read.
 *  - Direct/Copy: block reads and writes the controller moved straight to
 *    the caller's pages, or through the private data area (GPT blocks, and
 *    requests whose pages the PRDT cannot describe); Other: every other
 *    command. BusyUs sums the elapsed time of individual requests from
 *    StartIo to completion. Concurrent requests contribute overlapping time.
 *  - ByInterrupt/ByTimer: completions the interrupt found, or only the
 *    UFS_TICK_US backup timer. */
#define UFS_IO_ALERT_SECONDS 2U
#define UFS_IO_SLOW_US 1000000U
#define UFS_LINK_ATTRIBUTES 9U
typedef struct {
  ULONG Version, LinkRead;
  ULONG Link[UFS_LINK_ATTRIBUTES];
  ULONG DirectReads, DirectWrites, CopyReads, CopyWrites, Other, Errors;
  ULONG ByInterrupt, ByTimer, MaxUs, MaxOpcode, Ms, Writes, Reserved;
  ULONGLONG ReadBytes, WriteBytes, BusyUs;
} UFS_IO_RECORD;
C_ASSERT(sizeof(UFS_IO_RECORD)==8+4*UFS_LINK_ATTRIBUTES+52+24);
C_ASSERT(FIELD_OFFSET(UFS_IO_RECORD,ReadBytes)==96);
/* PA_PWRMODE, PA_RXGEAR, PA_TXGEAR, PA_HSSERIES, PA_ACTIVERXDATALANES,
 * PA_ACTIVETXDATALANES, PA_CONNECTEDRXDATALANES, PA_CONNECTEDTXDATALANES,
 * PA_MAXRXHSGEAR (UniPro 1.6). The stock LK leaves FAST HS-G3 on one lane. */
static const USHORT UfsLinkAttributes[UFS_LINK_ATTRIBUTES]={
  0x1571,0x1583,0x1568,0x156a,0x1580,0x1560,0x1581,0x1561,0x1587};
typedef struct {
  PSCSI_REQUEST_BLOCK Request;
  ULONGLONG Lba, QueuedAt, Timeout;
  ULONG Blocks;
  BOOLEAN Write;
} UFS_BLOCK_IO;
typedef struct _UFS_DEVICE {
  STOR_DPC Dpc;
  PUCHAR Registers;
  PVOID Allocation;
  ULONGLONG Physical;
  volatile UCHAR *Dma;
  MTK_UFS_TRANSPORT Transport;
  /* Pending is the exclusive SRB. A cache flush can keep later simple
   * block I/O queued, but can start only after its predecessors drain. */
  UFS_BLOCK_IO Waiting[MTK_UFS_MAX_TRANSFER_SLOTS], Running[MTK_UFS_MAX_TRANSFER_SLOTS];
  ULONG DmaSlots, DataQueueDepth, BlockCount, WaitingHead, WaitingCount;
  ULONG BlocksBeforePending; /* in hardware or waiting, before the exclusive SRB */
  PSCSI_REQUEST_BLOCK Pending;
  BOOLEAN PendingIsFlush;
  ULONGLONG Started, Timeout, PerformanceFrequency;
  UFS_STAGE Stage;
  BOOLEAN TimerArmed, DmaQuarantined, InitializationAttempted, Restartable;
  UCHAR CapacityAttempts, FlushRetries;
  BOOLEAN PendingWrite, PendingShutdown, PendingModeSense6;
  UFS_SHUTDOWN_PHASE ShutdownPhase;
  BOOLEAN DpcInitialized, DpcScheduled, DpcRunning, TimerExpired;
  /* DpcChain: DPC rounds in a row the DPC queued for itself; DpcDeferred:
   * the last one left its work to the timer (UFS_DPC_CHAIN_MAX). */
  UCHAR DpcChain;
  BOOLEAN DpcDeferred;
  ULONG DpcDeferrals;
  BOOLEAN StopRequested, StopRetryPending, StopPermanent, StopLinkDownSent;
  BOOLEAN IrqMaskUnverified;
  BOOLEAN StopRestartable, StopCompletePending;
  BOOLEAN RestartPending;
  UFS_STOP_MODE StopMode;
  UCHAR StopStatus;
  ULONG WorkFlags, LatchedInterrupts, StopAttempts;
  ULONG LastIs, LastIe, LastHce, LastRun, LastDoor;
  ULONG LastUtrlBaseLow, LastUtrlBaseHigh, LastUtmrlBaseLow, LastUtmrlBaseHigh;
  BOOLEAN PendingCommand;
  UCHAR PendingCdb[16];
  ULONG PendingCdbLength, PendingBytes;
  /* The pending block READ/WRITE goes straight to the caller's pages. */
  BOOLEAN PendingDirect;
  ULONG PendingSegmentCount;
  MTK_UFS_SEGMENT PendingSegments[MTK_UFS_PRD_ENTRIES];
  ULONGLONG IoStart, IoAlert;
  UCHAR ServiceWork;
  BOOLEAN IoDirty, IoAlertSeen;
  UFS_IO_RECORD Io;
  ULONGLONG MiniPowerGeneration;
  ULONGLONG MiniPowerOperationGeneration;
  ULONG MiniPowerState, MiniPowerResult;
  ULONG MiniPowerCapabilities, MiniPowerFlags;
  UFS_POWER_OP MiniPowerOperation, MiniPowerLastOperation;
  UFS_POWER_PHASE MiniPowerPhase;
  BOOLEAN MiniPowerActive, MiniPowerAdmissionClosed;
  ULONGLONG MiniPowerStarted;
  ULONG MiniPowerPolls;
  UFS_INIT_RECORD Record;
  ULONG FindHandoff[4], FindRegs[5];
  ULONGLONG RecordStart;
  PVOID RecordWorker;
  volatile LONG RecordQueued;
  BOOLEAN RecordDirty;
  BOOLEAN RegsFrozen;
  /* Android partitions shown hidden (GptView.h); writes into the GPT areas
   * are unmasked in GptWrite, never in the caller's buffer. */
  MTK_GPT_VIEW Gpt;
  BOOLEAN GptShownNoted, GptRestoredNoted, GptFixedNoted, GptRefusedNoted;
  /* Live: names this extension to the dump copy (MiniportDumpData).
   * Dump: the live extension, and the dump copy's own state. */
  ULONG DumpSignature, DumpBytes;
  const struct _UFS_DEVICE *DumpSelf, *DumpLive;
  UCHAR DumpMode;            /* 0 live, else DUMP_MODE_CRASH or DUMP_MODE_HIBER */
  BOOLEAN DumpReady, DumpRefused, DumpPoweredDown;
  UCHAR DumpRecoveries, DumpSenseLength;
  UCHAR DumpSense[18];
  /* Last: the dump copy's extension ends before it (UFS_DUMP_EXTENSION_BYTES). */
  UCHAR GptWrite[MTK_UFS_DATA_BYTES];
} UFS_DEVICE;
/* dumpstorport carves the dump copy's extension, its own context and the LU
 * and SRB extensions out of one 64 KiB block; dump mode never writes GPT
 * blocks, so its extension stops before GptWrite. */
#define UFS_DUMP_EXTENSION_BYTES ((ULONG)FIELD_OFFSET(UFS_DEVICE,GptWrite))
C_ASSERT(FIELD_OFFSET(UFS_DEVICE,GptWrite)<=0x8000);
/* HwStartIo to UfsStartLocked: the request and its scatter/gather list. */
typedef struct {
  PSCSI_REQUEST_BLOCK Request;
  PSTOR_SCATTER_GATHER_LIST List;
} UFS_START;
static BOOLEAN UfsIoPending(const UFS_DEVICE *D) {
  return (BOOLEAN)(D->Pending || D->BlockCount);
}
static void UfsGptRead(UFS_DEVICE *D,PSCSI_REQUEST_BLOCK S,ULONG Transferred);
static ULONG UfsDumpFind(UFS_DEVICE *D,PPORT_CONFIGURATION_INFORMATION Config);
static BOOLEAN UfsDumpRecover(UFS_DEVICE *D);
static BOOLEAN UfsDumpStartIo(UFS_DEVICE *D,PSCSI_REQUEST_BLOCK S);
HW_FIND_ADAPTER UfsFind;
HW_INITIALIZE UfsInitialize;
HW_BUILDIO UfsBuildIo;
HW_STARTIO UfsStartIo;
HW_INTERRUPT UfsInterrupt;
HW_TIMER UfsTimer;
HW_RESET_BUS UfsReset;
HW_ADAPTER_CONTROL UfsControl;
DRIVER_INITIALIZE DriverEntry;
HW_PASSIVE_INITIALIZE_ROUTINE UfsPassiveInitialize;
HW_DPC_ROUTINE UfsDpc;

static uint32_t UfsRead(void *Context,uint32_t Offset) {
  UFS_DEVICE *D=Context;
  return StorPortReadRegisterUlong(D,(PULONG)(D->Registers+Offset));
}
static void UfsWrite(void *Context,uint32_t Offset,uint32_t Value) {
  UFS_DEVICE *D=Context;
  StorPortWriteRegisterUlong(D,(PULONG)(D->Registers+Offset),Value);
}
static void UfsFence(void *Context) { UNREFERENCED_PARAMETER(Context); KeMemoryBarrier(); }
static void UfsStall(void *Context,uint32_t Us) { UNREFERENCED_PARAMETER(Context); StorPortStallExecution(Us); }
static ULONGLONG UfsNow(UFS_DEVICE *D) {
  LARGE_INTEGER Counter;
  if(!D || !D->PerformanceFrequency ||
     StorPortQueryPerformanceCounter(D,NULL,&Counter)!=STOR_STATUS_SUCCESS || Counter.QuadPart<0)
    return MAXULONGLONG;
  return (ULONGLONG)Counter.QuadPart;
}
/* Milliseconds since boot from the performance counter; MAXULONG if unknown. */
static ULONG UfsBootMs(UFS_DEVICE *D) {
  LARGE_INTEGER Frequency,Counter;
  if(StorPortQueryPerformanceCounter(D,&Frequency,&Counter)!=STOR_STATUS_SUCCESS ||
     Frequency.QuadPart<=0 || Counter.QuadPart<0) return MAXULONG;
  return (ULONG)(((ULONGLONG)Counter.QuadPart/(ULONGLONG)Frequency.QuadPart)*1000ULL+
                 ((ULONGLONG)Counter.QuadPart%(ULONGLONG)Frequency.QuadPart)*1000ULL/
                 (ULONGLONG)Frequency.QuadPart);
}
/* The host registers answer unless PRM gated the host clocks, which it does
 * only after StopHost (MtkUfsPower D3: StopHost, then PRM Release), and the
 * miniport stays HostStopped until RestartHost. StopHost leaves IE 0 and IS
 * acknowledged, so the host cannot drive its line meanwhile. */
static BOOLEAN UfsHostReachable(const UFS_DEVICE *D) {
  return (BOOLEAN)(D->Registers && D->MiniPowerState!=MtkUfsMiniPowerHostStopped);
}
/* PrepareDevice handed the host to PRM (PrepareStop: Hibernate8 entry and
 * UniPro power-down) or to the hibernation dump copy, and no operation of this
 * driver runs: IE stays 0 and IS is theirs (UfsParkHost). */
static BOOLEAN UfsHostParked(const UFS_DEVICE *D) {
  return (BOOLEAN)(D->MiniPowerState==MtkUfsMiniPowerDevicePrepared && !D->MiniPowerActive);
}
static const USHORT UfsNoteRegs[20]={0x00,0x08,0x18,0x20,0x24,0x30,0x34,0x38,0x3c,0x40,
  0x44,0x48,0x50,0x54,0x58,0x60,0x70,0x74,0x78,0x80};
/* Any IRQL. Reads the controller only while its clocks are on: the same
 * registers the stop path already reads. The UIC error code slots hold the
 * transport's last read of those read-to-clear registers. */
static void UfsNoteAt(UFS_DEVICE *D,ULONG Line,ULONG Status,ULONG Value) {
  UFS_NOTE *N; ULONGLONG Now,Elapsed; ULONG I;
  if(!D || D->DumpMode) return;
  N=&D->Record.Notes[D->Record.Count%UFS_NOTE_SLOTS];
  N->Line=(USHORT)Line; N->Stage=(UCHAR)D->Stage; N->Status=(UCHAR)Status; N->Value=Value;
  /* Milliseconds since boot, comparable with the MtkSd MtkSlot record. */
  Now=UfsNow(D);
  if(Now==MAXULONGLONG || !D->PerformanceFrequency) N->Ms=MAXULONG;
  else {
    Elapsed=Now;
    N->Ms=(ULONG)((Elapsed/D->PerformanceFrequency)*1000ULL+
                  (Elapsed%D->PerformanceFrequency)*1000ULL/D->PerformanceFrequency);
  }
  /* After a transport fault the snapshot keeps the registers of that moment
   * (the UIC error codes clear when read); the stop path must not replace it. */
  if(!D->RegsFrozen && UfsHostReachable(D))
    for(I=0;I<RTL_NUMBER_OF(UfsNoteRegs);I++)
      D->Record.Regs[I]=(UfsNoteRegs[I]>=0x38 && UfsNoteRegs[I]<=0x48)?
        D->Transport.Uec[(UfsNoteRegs[I]-0x38)/4]:UfsRead(D,UfsNoteRegs[I]);
  D->Record.Count++; D->RecordDirty=TRUE;
}
#define UfsNote(D,Status,Value) UfsNoteAt((D),__LINE__,(ULONG)(Status),(ULONG)(Value))
static BOOLEAN UfsTimedOut(UFS_DEVICE *D,ULONGLONG Started,ULONGLONG Timeout100ns) {
  ULONGLONG Now,Seconds,Remainder,Limit,Frequency;
  if(Started==MAXULONGLONG || !D || !(Frequency=D->PerformanceFrequency)) return TRUE;
  Now=UfsNow(D);
  if(Now==MAXULONGLONG || Now<Started) return TRUE;
  Seconds=Timeout100ns/10000000ULL; Remainder=Timeout100ns%10000000ULL;
  if((Seconds && Frequency>MAXULONGLONG/Seconds) ||
     (Remainder && Frequency>MAXULONGLONG/Remainder)) return TRUE;
  Limit=Seconds*Frequency;
  Remainder=(Remainder*Frequency)/10000000ULL;
  if(Remainder>MAXULONGLONG-Limit) return TRUE;
  Limit+=Remainder;
  return (BOOLEAN)(Now-Started>=Limit);
}
static void UfsLockInterrupt(UFS_DEVICE *D,PSTOR_LOCK_HANDLE H) {
  StorPortAcquireSpinLock(D,InterruptLock,NULL,H);
}
static void UfsUnlockInterrupt(UFS_DEVICE *D,PSTOR_LOCK_HANDLE H) {
  StorPortReleaseSpinLock(D,H);
}
/* Interrupt lock held. While the DPC runs, work is only recorded: UfsFinishDpc
 * queues it again, a bounded number of times (UFS_DPC_CHAIN_MAX). Otherwise
 * the work comes from outside the DPC and starts a new chain. */
static void UfsQueueDpcLocked(UFS_DEVICE *D,ULONG Work) {
  D->WorkFlags|=Work;
  if(D->DpcInitialized && !D->DpcScheduled && !D->DpcRunning) {
    D->DpcScheduled=TRUE; D->DpcChain=0;
    /* FALSE means this DPC object is already queued, not a queue failure. */
    (void)StorPortIssueDpc(D,&D->Dpc,NULL,NULL);
  }
}
static void UfsCancelTimerLocked(UFS_DEVICE *D) {
  if(D->TimerArmed) {
    D->TimerArmed=FALSE;
    StorPortNotification(RequestTimerCall,D,UfsTimer,0);
  }
}
static void UfsUpdateTimerLocked(UFS_DEVICE *D) {
  BOOLEAN Needed=(BOOLEAN)((D->Stage!=UfsStopped && D->Transport.Active) ||
    D->StopRetryPending || D->MiniPowerActive || D->DpcDeferred ||
    (D->PendingShutdown && D->ShutdownPhase==UfsShutdownHibernate8));
  if(!Needed) {
    /* An interrupt completed the last command. A timer queued during this
     * DPC must not make an idle adapter look busy to ScsiStopAdapter. */
    UfsCancelTimerLocked(D);
    D->TimerExpired=FALSE;
    D->WorkFlags&=~UFS_DPC_WORK_TIMER;
    return;
  }
  if(!D->TimerArmed) {
    D->TimerArmed=TRUE;
    StorPortNotification(RequestTimerCall,D,UfsTimer,
      (D->StopRetryPending || (D->PendingShutdown && D->ShutdownPhase==UfsShutdownHibernate8) ||
       D->Transport.StopInProgress || D->DpcDeferred)?
      UFS_STOP_RETRY_US:UFS_TICK_US);
  }
}
static void UfsComplete(UFS_DEVICE *D,PSCSI_REQUEST_BLOCK S,UCHAR Status,ULONG Bytes) {
  S->SrbStatus=Status;
  // Storport resubmits a busy SRB with the original transfer parameters.
  if(Status!=SRB_STATUS_BUSY) S->DataTransferLength=Bytes;
  StorPortNotification(RequestComplete,D,S);
}
static void UfsSense(UFS_DEVICE *D,PSCSI_REQUEST_BLOCK S,UCHAR Key,UCHAR Asc) {
  UCHAR Sense[18]={0x70,0,0,0,0,0,0,10}; ULONG N;
  Sense[2]=Key; Sense[12]=Asc; S->ScsiStatus=2;
  N=S->SenseInfoBufferLength<sizeof(Sense)?S->SenseInfoBufferLength:(ULONG)sizeof(Sense);
  if(N && S->SenseInfoBuffer) {
    RtlCopyMemory(S->SenseInfoBuffer,Sense,N);
    S->SenseInfoBufferLength=(UCHAR)N;
    UfsComplete(D,S,SRB_STATUS_ERROR|SRB_STATUS_AUTOSENSE_VALID,0);
  } else UfsComplete(D,S,SRB_STATUS_ERROR,0);
}
static void UfsRequestStopLockedAt(UFS_DEVICE *D,UCHAR Status,UFS_STOP_MODE Mode,ULONG Line);
#define UfsRequestStopLocked(D,S,M) UfsRequestStopLockedAt((D),(S),(M),__LINE__)
static void UfsPowerService(UFS_DEVICE *D);
static BOOLEAN UfsQueueInitialWorkLocked(PVOID Extension,PVOID Context) {
  UFS_DEVICE *D=Extension;
  UNREFERENCED_PARAMETER(Context);
  if(!D || !D->DpcInitialized || D->DmaQuarantined || D->Stage!=UfsStarting ||
     D->StopRequested || D->DpcRunning || D->DpcScheduled) return FALSE;
  D->Restartable=FALSE;
  UfsQueueDpcLocked(D,UFS_DPC_WORK_INITIALIZE);
  return TRUE;
}
static BOOLEAN UfsMarkInitFailedLocked(PVOID Extension,PVOID Context) {
  UFS_DEVICE *D=Extension;
  UNREFERENCED_PARAMETER(Context);
  if(D && D->Stage==UfsStarting && !D->Transport.Attached) D->Stage=UfsStopped;
  return TRUE;
}
/* Linux ufshcd_check_errors on the bits the ISR latched: fatal interrupts and
 * a DL PA_INIT error need a host reset; other UIC errors (lane errors,
 * LINERESET, NL/TL/DME) are logged and the bit is consumed. */
static BOOLEAN UfsLatchedErrorsFatal(UFS_DEVICE *D) {
  ULONG Latched=D->LatchedInterrupts&MTK_UFS_ERROR_INTERRUPTS;
  if(!Latched) return FALSE;
  if(MtkUfsTransportErrorsFatal(&D->Transport,Latched)) return TRUE;
  D->LatchedInterrupts&=~MTK_UFS_UIC_ERROR_INTERRUPT;
  return FALSE;
}
/* Interrupt lock held: one finished request in the MtkIo record. */
static void UfsRecordIoLocked(UFS_DEVICE *D,UCHAR Opcode,BOOLEAN Block,BOOLEAN Write,BOOLEAN Direct,
                              ULONGLONG QueuedAt,UCHAR Status,ULONG Bytes) {
  UFS_IO_RECORD *R=&D->Io;
  ULONGLONG Now=UfsNow(D),Us=0;
  if(Now!=MAXULONGLONG && QueuedAt!=MAXULONGLONG && Now>=QueuedAt && D->PerformanceFrequency)
    Us=(Now-QueuedAt)*1000000ULL/D->PerformanceFrequency;
  if(!Block) R->Other++;
  else if(Write) { if(Direct) R->DirectWrites++; else R->CopyWrites++; }
  else { if(Direct) R->DirectReads++; else R->CopyReads++; }
  const BOOLEAN Failed=SRB_STATUS(Status)!=SRB_STATUS_SUCCESS && SRB_STATUS(Status)!=SRB_STATUS_DATA_OVERRUN;
  if(Failed) R->Errors++;
  if(Write) R->WriteBytes+=Bytes; else R->ReadBytes+=Bytes;
  if(D->ServiceWork&UFS_DPC_WORK_INTERRUPT) R->ByInterrupt++;
  else if(D->ServiceWork&UFS_DPC_WORK_TIMER) R->ByTimer++;
  R->BusyUs+=Us;
  if(Us>R->MaxUs) { R->MaxUs=(ULONG)(Us>MAXULONG?MAXULONG:Us); R->MaxOpcode=Opcode; }
  if(!Failed && Us<UFS_IO_SLOW_US) return;
  // A missing clock still permits one failure record, never a retry loop.
  if(D->IoAlertSeen) {
    if(Now==MAXULONGLONG && D->IoAlert==MAXULONGLONG) return;
    if(Now!=MAXULONGLONG && Now>=D->IoAlert &&
       Now-D->IoAlert<D->PerformanceFrequency*UFS_IO_ALERT_SECONDS) return;
  }
  D->IoAlertSeen=TRUE;
  D->IoAlert=Now;
  D->IoDirty=TRUE;
}
static void UfsIoDoneLocked(UFS_DEVICE *D,UCHAR Status,ULONG Bytes) {
  UCHAR Opcode=D->PendingCdb[0];
  BOOLEAN Block=(BOOLEAN)(D->PendingCdbLength && (Opcode==0x08 || Opcode==0x28 || Opcode==0xa8 ||
    Opcode==0x88 || Opcode==0x0a || Opcode==0x2a || Opcode==0xaa || Opcode==0x8a));
  UfsRecordIoLocked(D,Opcode,Block,D->PendingWrite,D->PendingDirect,D->IoStart,Status,Bytes);
}
static BOOLEAN UfsCompletePending(UFS_DEVICE *D,PSCSI_REQUEST_BLOCK S,UCHAR Status,ULONG Bytes) {
  STOR_LOCK_HANDLE Lock;
  UfsLockInterrupt(D,&Lock);
  if(UfsLatchedErrorsFatal(D) || D->IrqMaskUnverified) {
    UfsRequestStopLocked(D,SRB_STATUS_ERROR,UfsStopDisableHce);
    UfsUnlockInterrupt(D,&Lock);
    return FALSE;
  }
  if(D->Pending!=S || D->StopRequested) {
    UfsUnlockInterrupt(D,&Lock);
    return FALSE;
  }
  UfsIoDoneLocked(D,Status,Bytes);
  D->Pending=NULL; D->PendingCommand=FALSE; D->PendingWrite=FALSE; D->PendingDirect=FALSE;
  D->PendingIsFlush=FALSE; D->BlocksBeforePending=0;
  D->PendingShutdown=FALSE; D->ShutdownPhase=UfsShutdownNone;
  UfsUnlockInterrupt(D,&Lock);
  UfsComplete(D,S,Status,Bytes);
  return TRUE;
}
static void UfsRequestStopLockedAt(UFS_DEVICE *D,UCHAR Status,UFS_STOP_MODE Mode,ULONG Line) {
  if(!D->StopRequested) {
    UfsNoteAt(D,Line,Status,(ULONG)Mode);
    D->StopRequested=TRUE; D->StopMode=Mode; D->StopStatus=Status;
    D->StopAttempts=0; D->StopPermanent=FALSE; D->StopRetryPending=TRUE;
    D->Stage=UfsStopped; D->Restartable=FALSE; D->DmaQuarantined=TRUE;
    D->PendingCommand=FALSE; D->PendingShutdown=FALSE; D->ShutdownPhase=UfsShutdownNone;
    D->StopCompletePending=(BOOLEAN)(D->Pending!=NULL);
    UfsCancelTimerLocked(D);
    /* Quiet the line now; the stop DPC turns the rest off. */
    if(D->Transport.Attached && UfsHostReachable(D)) { UfsWrite(D,0x24,0); UfsFence(D); }
  } else if(Status!=SRB_STATUS_SUCCESS) {
    D->StopStatus=Status;
  }
  if(!D->DpcRunning) UfsQueueDpcLocked(D,UFS_DPC_WORK_STOP);
}
static void UfsStopAt(UFS_DEVICE *D,UCHAR Status,ULONG Line) {
  STOR_LOCK_HANDLE Lock;
  UfsLockInterrupt(D,&Lock);
  UfsRequestStopLockedAt(D,Status,UfsStopDisableHce,Line);
  UfsUnlockInterrupt(D,&Lock);
}
#define UfsStop(D,S) UfsStopAt((D),(S),__LINE__)
static void UfsShutdownStopAndComplete(UFS_DEVICE *D,PSCSI_REQUEST_BLOCK S,UCHAR Status) {
  if(D->Pending!=S) return;
  UfsStop(D,Status);
}
static BOOLEAN UfsDumpRequested(PCHAR Arguments) {
  static const CHAR Pattern[]="dump=1";
  PCHAR P;
  if(!Arguments) return FALSE;
  for(P=Arguments;*P;P++) {
    const CHAR *A=P,*B=Pattern;
    while(*A && *B && *A==*B) { A++; B++; }
    if(!*B) return TRUE;
  }
  return FALSE;
}
/* What HwFindAdapter saw, kept under Services\MtkUfs\Parameters\Device as
 * REG_BINARY MtkFindAdapter: no screen output, readable from WinPE with
 * reg query. Reason 0 is FOUND; the other values name the refusing check. */
#ifndef REG_BINARY
#define REG_BINARY 3
#endif
enum { UfsFindOk, UfsFindConfig, UfsFindRanges, UfsFindNotMemory, UfsFindUnknownRange,
  UfsFindNoRegisters, UfsFindNoHandoff, UfsFindDump, UfsFindHandoffRecord, UfsFindMapHandoff,
  UfsFindMapRegisters, UfsFindDma };
/* Version 2 adds the handoff record words and the host controller as
 * HwFindAdapter first saw them (HCE, HCS, IS, AHIT, UTRLBA), and the time
 * since boot in milliseconds, so a controller found disabled can be told
 * apart from one disabled later. */
typedef struct {
  ULONG Version,Reason,Length,Ranges,Mode,Level,Vector,Interface;
  struct { ULONGLONG Start; ULONG Length,InMemory; } Range[2];
  ULONG Handoff[4];
  ULONG Hce,Hcs,Is,Ahit,UtrlBase,BootMs;
} UFS_FIND_RECORD;
/* The fields read below lie inside every PORT_CONFIGURATION_INFORMATION. */
#define UFS_CONFIG_HEAD_BYTES RTL_SIZEOF_THROUGH_FIELD(PORT_CONFIGURATION_INFORMATION,AccessRanges)
/* The fields this miniport sets; a shorter structure is refused. */
#define UFS_CONFIG_USED_BYTES RTL_SIZEOF_THROUGH_FIELD(PORT_CONFIGURATION_INFORMATION,InitialLunQueueDepth)
static ULONG UfsFindRecord(PVOID Extension,PPORT_CONFIGURATION_INFORMATION Config,ULONG Reason,ULONG Return) {
  UFS_FIND_RECORD R; ULONG I,Bytes=sizeof(R); PUCHAR Buffer;
  RtlZeroMemory(&R,sizeof(R)); R.Version=2; R.Reason=Reason;
  if(Extension) {
    UFS_DEVICE *D=Extension;
    RtlCopyMemory(R.Handoff,D->FindHandoff,sizeof(R.Handoff));
    R.Hce=D->FindRegs[0]; R.Hcs=D->FindRegs[1]; R.Is=D->FindRegs[2];
    R.Ahit=D->FindRegs[3]; R.UtrlBase=D->FindRegs[4];
    R.BootMs=UfsBootMs(D);
  }
  if(Config && Config->Length>=UFS_CONFIG_HEAD_BYTES) {
    R.Length=Config->Length; R.Ranges=Config->NumberOfAccessRanges; R.Mode=(ULONG)Config->InterruptMode;
    R.Level=Config->BusInterruptLevel; R.Vector=Config->BusInterruptVector;
    R.Interface=(ULONG)Config->AdapterInterfaceType;
    if(Config->AccessRanges) for(I=0;I<Config->NumberOfAccessRanges && I<2;I++) {
      R.Range[I].Start=(ULONGLONG)(*Config->AccessRanges)[I].RangeStart.QuadPart;
      R.Range[I].Length=(*Config->AccessRanges)[I].RangeLength;
      R.Range[I].InMemory=(*Config->AccessRanges)[I].RangeInMemory;
    }
  }
  Buffer=StorPortAllocateRegistryBuffer(Extension,&Bytes);
  if(Buffer) {
    if(Bytes>=sizeof(R)) {
      RtlCopyMemory(Buffer,&R,sizeof(R));
      (VOID)StorPortRegistryWrite(Extension,(PUCHAR)"MtkFindAdapter",1,REG_BINARY,Buffer,sizeof(R));
    }
    StorPortFreeRegistryBuffer(Extension,Buffer);
  }
  return Return;
}
static BOOLEAN UfsRecordCopyLocked(PVOID Extension,PVOID Context) {
  UFS_DEVICE *D=Extension;
  D->Record.Writes++;
  RtlCopyMemory(Context,&D->Record,sizeof(D->Record));
  D->RecordDirty=FALSE;
  return TRUE;
}
/* PASSIVE_LEVEL system worker: StorPortRegistryWrite refuses any higher IRQL.
 * The queued item holds the adapter device object, so the driver cannot
 * unload under it. */
HW_WORKITEM UfsRecordWork;
static BOOLEAN UfsIoCopyLocked(PVOID Extension,PVOID Context) {
  UFS_DEVICE *D=Extension;
  ULONG Ms=UfsBootMs(D);
  D->Io.Version=1; D->Io.Writes++; D->Io.Ms=Ms;
  RtlCopyMemory(Context,&D->Io,sizeof(D->Io));
  D->IoDirty=FALSE;
  return TRUE;
}
VOID UfsRecordWork(PVOID Extension,PVOID Context,PVOID Worker) {
  UFS_DEVICE *D=Extension;
  UFS_INIT_RECORD R;
  UFS_IO_RECORD Io;
  PUCHAR Buffer;
  ULONG Bytes,Round;
  UNREFERENCED_PARAMETER(Context); UNREFERENCED_PARAMETER(Worker);
  for(Round=0;Round<4 && D->RecordDirty && D->Record.Writes<UFS_RECORD_WRITES;Round++) {
    if(!StorPortSynchronizeAccess(D,UfsRecordCopyLocked,&R)) break;
    Bytes=sizeof(R); Buffer=StorPortAllocateRegistryBuffer(D,&Bytes);
    if(!Buffer) break;
    if(Bytes>=sizeof(R)) {
      RtlCopyMemory(Buffer,&R,sizeof(R));
      (VOID)StorPortRegistryWrite(D,(PUCHAR)"MtkInit",1,REG_BINARY,Buffer,sizeof(R));
    }
    StorPortFreeRegistryBuffer(D,Buffer);
  }
  if(D->IoDirty && StorPortSynchronizeAccess(D,UfsIoCopyLocked,&Io)) {
    Bytes=sizeof(Io); Buffer=StorPortAllocateRegistryBuffer(D,&Bytes);
    if(Buffer) {
      if(Bytes>=sizeof(Io)) {
        RtlCopyMemory(Buffer,&Io,sizeof(Io));
        (VOID)StorPortRegistryWrite(D,(PUCHAR)"MtkIo",1,REG_BINARY,Buffer,sizeof(Io));
      }
      StorPortFreeRegistryBuffer(D,Buffer);
    }
  }
  InterlockedExchange(&D->RecordQueued,0);
}
/* DISPATCH_LEVEL or lower, never with the interrupt lock held. Keep
 * IoDirty set until the worker takes the snapshot, including on queue failure. */
static void UfsRecordFlush(UFS_DEVICE *D) {
  BOOLEAN Init=(BOOLEAN)(D->RecordDirty && D->Record.Writes<UFS_RECORD_WRITES);
  if((!Init && !D->IoDirty) || !D->RecordWorker) return;
  if(InterlockedCompareExchange(&D->RecordQueued,1,0)!=0) return;
  if(StorPortQueueWorkItem(D,UfsRecordWork,D->RecordWorker,NULL)!=STOR_STATUS_SUCCESS)
    InterlockedExchange(&D->RecordQueued,0);
}
/* The adapter as both the live driver and its dump copy report it. */
static void UfsConfigure(PPORT_CONFIGURATION_INFORMATION Config,ULONG Slots) {
  Config->NumberOfBuses=1; Config->MaximumNumberOfTargets=1; Config->MaximumNumberOfLogicalUnits=1;
  Config->InitiatorBusId[0]=0xff;
  Config->MaximumTransferLength=MTK_UFS_DATA_BYTES; Config->NumberOfPhysicalBreaks=33;
  /* UFSHCI PRDT entries take dword-aligned bases and dword-multiple lengths
   * (MtkUfsTransportScsiDirect); FILE_LONG_ALIGNMENT, as stornvme. */
  Config->AlignmentMask=3;
  Config->ScatterGather=TRUE; Config->Master=TRUE;
  Config->MapBuffers=STOR_MAP_ALL_BUFFERS_INCLUDING_READ_WRITE;
  /* Storport fails START with STATUS_DEVICE_CONFIGURATION_ERROR (0xC0000182)
   * after HwFindAdapter returns FOUND unless NeedPhysicalAddresses,
   * TaggedQueuing, ScatterGather and Master are all TRUE (WinPE 26100
   * storport.sys). Storport can deliver this many SRBs; bLUQueueDepth
   * further limits how many of them the live driver submits at once. */
  Config->NeedPhysicalAddresses=TRUE; Config->TaggedQueuing=TRUE;
  Config->AutoRequestSense=TRUE;
  Config->SynchronizationModel=StorSynchronizeFullDuplex; Config->VirtualDevice=FALSE;
  Config->Dma64BitAddresses=SCSI_DMA64_MINIPORT_FULL64BIT_SUPPORTED; Config->DmaAddressWidth=36;
  Config->MaxNumberOfIO=Slots; Config->MaxIOsPerLun=Slots; Config->InitialLunQueueDepth=Slots;
  Config->SrbType=SRB_TYPE_SCSI_REQUEST_BLOCK; Config->AddressType=STORAGE_ADDRESS_TYPE_BTL8;
}
ULONG UfsFind(PVOID Extension,PVOID Context,PVOID BusInfo,PCHAR Arguments,
  PPORT_CONFIGURATION_INFORMATION Config,PBOOLEAN Again) {
  UFS_DEVICE *D=Extension;
  PACCESS_RANGE Ranges;
  volatile ULONG *Handoff=NULL;
  STOR_PHYSICAL_ADDRESS Address,Physical,AlignedPhysical;
  ULONG I,RegIndex=MAXULONG,HandIndex=MAXULONG,Contiguous,Offset,DmaBytes;
  UNREFERENCED_PARAMETER(Context); UNREFERENCED_PARAMETER(BusInfo);
  if(!D || !Again) return SP_RETURN_BAD_CONFIG;
  *Again=FALSE;
  if(UfsDumpRequested(Arguments)) return UfsDumpFind(D,Config);
  /* Storport connects the _CRS interrupt itself; the legacy InterruptMode and
   * BusInterruptLevel/Vector fields are not this miniport's to check (on the
   * MT6789 they failed START with 0xC0000182 although _CRS was exact). */
  if(!Config || Config->Length<UFS_CONFIG_USED_BYTES)
    return UfsFindRecord(D,Config,UfsFindConfig,SP_RETURN_BAD_CONFIG);
  if(!Config->AccessRanges || !Config->NumberOfAccessRanges)
    return UfsFindRecord(D,Config,UfsFindRanges,SP_RETURN_BAD_CONFIG);
  Ranges=*Config->AccessRanges;
  /* HW_INITIALIZATION_DATA asks for two ranges; an empty slot is unused. */
  for(I=0;I<Config->NumberOfAccessRanges && I<2;I++) {
    ULONGLONG Start=(ULONGLONG)Ranges[I].RangeStart.QuadPart;
    if(!Ranges[I].RangeLength) continue;
    if(!Ranges[I].RangeInMemory) return UfsFindRecord(D,Config,UfsFindNotMemory,SP_RETURN_BAD_CONFIG);
    if(Start==UFS_MMIO && RegIndex==MAXULONG && Ranges[I].RangeLength>=UFS_MMIO_BYTES) RegIndex=I;
    else if(Start==UFS_HANDOFF && HandIndex==MAXULONG && Ranges[I].RangeLength>=16) HandIndex=I;
    else return UfsFindRecord(D,Config,UfsFindUnknownRange,SP_RETURN_BAD_CONFIG);
  }
  if(RegIndex==MAXULONG) return UfsFindRecord(D,Config,UfsFindNoRegisters,SP_RETURN_BAD_CONFIG);
  if(HandIndex==MAXULONG) return UfsFindRecord(D,Config,UfsFindNoHandoff,SP_RETURN_BAD_CONFIG);
  RtlZeroMemory(D,sizeof(*D));
  MtkGptViewInit(&D->Gpt,MTK_UFS_BLOCK_BYTES);
  Address.QuadPart=UFS_HANDOFF;
  Handoff=StorPortGetDeviceBase(D,Config->AdapterInterfaceType,Config->SystemIoBusNumber,Address,16,FALSE);
  if(!Handoff) return UfsFindRecord(D,Config,UfsFindMapHandoff,SP_RETURN_ERROR);
  { ULONG I;
    for(I=0;I<4;I++) D->FindHandoff[I]=StorPortReadRegisterUlong(D,(PULONG)(Handoff+I)); }
  if(StorPortReadRegisterUlong(D,(PULONG)Handoff)!=1 ||
     StorPortReadRegisterUlong(D,(PULONG)(Handoff+1))!=(ULONG)UFS_MMIO ||
     StorPortReadRegisterUlong(D,(PULONG)(Handoff+2))!=MTK_UFS_USER_LUN ||
     StorPortReadRegisterUlong(D,(PULONG)(Handoff+3))!=1 ||
     StorPortReadRegisterUlong(D,(PULONG)Handoff)!=1) {
    StorPortFreeDeviceBase(D,(PVOID)Handoff);
    return UfsFindRecord(D,Config,UfsFindHandoffRecord,SP_RETURN_NOT_FOUND);
  }
  StorPortFreeDeviceBase(D,(PVOID)Handoff);
  Address.QuadPart=UFS_MMIO;
  D->Registers=StorPortGetDeviceBase(D,Config->AdapterInterfaceType,Config->SystemIoBusNumber,Address,UFS_MMIO_BYTES,FALSE);
  if(!D->Registers) return UfsFindRecord(D,Config,UfsFindMapRegisters,SP_RETURN_ERROR);
  D->FindRegs[0]=UfsRead(D,0x34); D->FindRegs[1]=UfsRead(D,0x30); D->FindRegs[2]=UfsRead(D,0x20);
  D->FindRegs[3]=UfsRead(D,0x18); D->FindRegs[4]=UfsRead(D,0x50);
  D->DmaSlots=MtkUfsTransportSlotCount(UfsRead(D,0));
  DmaBytes=D->DmaSlots*MTK_UFS_DMA_BYTES;
  UfsConfigure(Config,D->DmaSlots);
  D->Allocation=StorPortGetUncachedExtension(D,Config,DmaBytes+1023);
  if(!D->Allocation && D->DmaSlots>1) {
    /* Contiguous DMA can be scarce at boot. Keep the original one-slot
     * allocation available when the larger common buffer cannot be made. */
    D->DmaSlots=1;
    DmaBytes=MTK_UFS_DMA_BYTES;
    UfsConfigure(Config,1);
    D->Allocation=StorPortGetUncachedExtension(D,Config,DmaBytes+1023);
  }
  if(!D->Allocation) goto Fail;
  Contiguous=DmaBytes+1023;
  Physical=StorPortGetPhysicalAddress(D,NULL,D->Allocation,&Contiguous);
  Offset=(ULONG)((0-(ULONGLONG)Physical.QuadPart)&1023U);
  if(Contiguous<DmaBytes+Offset || (ULONGLONG)Physical.QuadPart>MAXULONGLONG-Offset) goto Fail;
  D->Dma=(volatile UCHAR *)D->Allocation+Offset;
  Contiguous=DmaBytes;
  AlignedPhysical=StorPortGetPhysicalAddress(D,NULL,(PVOID)D->Dma,&Contiguous);
  if(Contiguous<DmaBytes || AlignedPhysical.QuadPart!=Physical.QuadPart+Offset ||
     ((ULONGLONG)AlignedPhysical.QuadPart&1023U) || ((ULONG_PTR)D->Dma&7U) ||
     (ULONGLONG)AlignedPhysical.QuadPart>=0x1000000000ULL ||
     DmaBytes>0x1000000000ULL-(ULONGLONG)AlignedPhysical.QuadPart) goto Fail;
  D->Physical=(ULONGLONG)AlignedPhysical.QuadPart;
  /* For the dump copy (UfsDumpFind): this extension, whose state says
   * whether the host is still powered, and a DMA area of the same size. */
  D->DumpSignature=UFS_DUMP_SIGNATURE; D->DumpBytes=sizeof(*D); D->DumpSelf=D;
  Config->MiniportDumpData=D; Config->RequestedDumpBufferSize=UFS_DUMP_REGION_BYTES;
  return UfsFindRecord(D,Config,UfsFindOk,SP_RETURN_FOUND);
Fail:
  if(D->Transport.Attached) UfsStop(D,SRB_STATUS_ERROR);
  if(!D->DmaQuarantined) { StorPortFreeDeviceBase(D,D->Registers); D->Registers=NULL; }
  return UfsFindRecord(D,Config,UfsFindDma,SP_RETURN_ERROR);
}
BOOLEAN UfsInitialize(PVOID Extension) {
  UFS_DEVICE *D=Extension;
  LARGE_INTEGER Frequency,Counter;
  BOOLEAN Enabled;
  /* Dump copy: take the host over now (dumpstorport ControlStart). */
  if(D && D->DumpMode) return UfsDumpRecover(D);
  if(!D || !D->Registers || !D->Dma || D->DmaQuarantined || D->InitializationAttempted) return FALSE;
  /* A start on the existing extension is valid only after a clean idle
   * detach. The power filter owns the prepared host across hibernation. */
  if(D->DpcInitialized && (!D->Restartable || D->Stage!=UfsStopped ||
     D->MiniPowerAdmissionClosed || D->StopRequested || D->DpcRunning || D->DpcScheduled)) return FALSE;
  if(StorPortQueryPerformanceCounter(D,&Frequency,&Counter)!=STOR_STATUS_SUCCESS ||
     Frequency.QuadPart<=0 || Counter.QuadPart<0) return FALSE;
  D->PerformanceFrequency=(ULONGLONG)Frequency.QuadPart;
  D->InitializationAttempted=TRUE; D->TimerArmed=FALSE; D->Stage=UfsStarting;
  D->Record.Version=1; D->RecordStart=UfsNow(D);
  Enabled=StorPortEnablePassiveInitialization(D,UfsPassiveInitialize);
  if(!Enabled) D->Stage=UfsStopped;
  UfsNote(D,Enabled,0);
  return Enabled;
}
static BOOLEAN UfsStartTransport(UFS_DEVICE *D,BOOLEAN RestartStopped) {
  MTK_UFS_TRANSPORT_IO Io={D,UfsRead,UfsWrite,UfsFence,UfsStall};
  MTK_UFS_TRANSPORT Fresh={0},*Transport=&D->Transport;
  STOR_LOCK_HANDLE Lock;
  BOOLEAN Enabled;
  MTK_UFS_IO_STATUS Status;
  if(RestartStopped) {
    /* Only the generation-checked private resume may replace a completely
     * stopped transport. Keep the fault latch for generic/error restarts. */
    if(!D->MiniPowerActive || D->MiniPowerOperation!=UfsPowerOpRestartHost ||
       D->MiniPowerPhase!=UfsPowerPhaseRestartNop ||
       D->MiniPowerState!=MtkUfsMiniPowerHostRestarting ||
       D->MiniPowerLastOperation!=UfsPowerOpStopHost ||
       D->MiniPowerFlags!=MTK_UFS_POWER_DEVICE_DOWN_ACKED ||
       !D->MiniPowerAdmissionClosed || D->Stage!=UfsStopped || D->DmaQuarantined ||
       D->Transport.Attached || D->Transport.Active || D->Transport.StopInProgress ||
       D->Transport.UicPending || D->Transport.Hibernate8CommandDone) return FALSE;
    Transport=&Fresh;
  }
  /* Attach validates PRM's fresh live-HCE/idle-list contract before writes.
   * If a write partially acquires ownership, publish it even on failure so
   * the existing stop/quarantine path retains the DMA allocation. */
  Status=MtkUfsTransportAttachSlots(Transport,&Io,D->Dma,D->DmaSlots*MTK_UFS_DMA_BYTES,
                                    D->Physical,D->DmaSlots);
  UfsNote(D,Status,RestartStopped);
  if(RestartStopped && Fresh.Attached) D->Transport=Fresh;
  if(Status!=MtkUfsIoSuccess) {
    D->Stage=UfsStopped;
    if(D->Transport.Attached) UfsStop(D,SRB_STATUS_ERROR);
    return FALSE;
  }
  if(!RestartStopped || !D->DataQueueDepth) D->DataQueueDepth=1;
  if(D->DataQueueDepth>D->Transport.SlotCount) D->DataQueueDepth=D->Transport.SlotCount;
  Status=MtkUfsTransportNop(&D->Transport);
  if(Status!=MtkUfsIoSuccess) { UfsNote(D,Status,0); UfsStop(D,SRB_STATUS_ERROR); return FALSE; }
  D->Stage=UfsNop; D->CapacityAttempts=1; D->Started=UfsNow(D); D->Timeout=UFS_INIT_TIMEOUT_100NS;
  UfsLockInterrupt(D,&Lock);
  UfsWrite(D,0x24,MTK_UFS_INTERRUPTS); UfsFence(D);
  Enabled=(BOOLEAN)(UfsRead(D,0x24)==MTK_UFS_INTERRUPTS);
  UfsUnlockInterrupt(D,&Lock);
  if(!Enabled) { UfsStop(D,SRB_STATUS_ERROR); return FALSE; }
  UfsNote(D,0,0);
  return TRUE;
}
static ULONG UfsMiniResult(ULONG Result) {
  return Result<=MtkUfsPowerBusy?Result:MtkUfsPowerIoError;
}
static BOOLEAN UfsPowerInputZero(const MTK_UFS_POWER_REQUEST *R) {
  ULONG I;
  if(R->Flags || R->State || R->Result || R->Capabilities) return FALSE;
  for(I=0;I<RTL_NUMBER_OF(R->Reserved);I++) if(R->Reserved[I]) return FALSE;
  return TRUE;
}
static void UfsMiniportControlRequest(UFS_DEVICE *D,PSCSI_REQUEST_BLOCK S) {
  PSRB_IO_CONTROL C;
  MTK_UFS_POWER_REQUEST *R;
  MTK_UFS_POWER_REQUEST LocalRequest;
  ULONG Result=MtkUfsPowerInvalid;
  ULONG Bytes=sizeof(SRB_IO_CONTROL)+sizeof(MTK_UFS_POWER_REQUEST);
  ULONG I;
  ULONGLONG InputGeneration;
  USHORT InputOperation;
  UFS_POWER_OP Op;
  BOOLEAN LiveResume=FALSE,DetachedStop=FALSE;
  if(!S->DataBuffer || S->DataTransferLength!=Bytes) {
    S->SrbStatus=SRB_STATUS_INVALID_REQUEST; S->DataTransferLength=0;
    StorPortNotification(RequestComplete,D,S); return;
  }
  C=(PSRB_IO_CONTROL)S->DataBuffer; R=&LocalRequest;
  RtlCopyMemory(R,(PUCHAR)S->DataBuffer+sizeof(*C),sizeof(*R));
  if(C->HeaderLength!=sizeof(*C) || C->ControlCode!=MTK_UFS_POWER_SRB_CONTROL_CODE ||
     C->ReturnCode || C->Length!=sizeof(*R) || R->Size!=sizeof(*R) || R->Version!=MTK_UFS_POWER_VERSION ||
     !UfsPowerInputZero(R)) {
    C->ReturnCode=MtkUfsPowerInvalid; S->SrbStatus=SRB_STATUS_INVALID_REQUEST;
    S->DataTransferLength=Bytes; StorPortNotification(RequestComplete,D,S); return;
  }
  for(I=0;I<sizeof(C->Signature);I++) {
    /* Eight signature bytes plus the literal's NUL; only the first eight are compared. */
    static const UCHAR Signature[sizeof(MTK_UFS_POWER_SRB_SIGNATURE)]=MTK_UFS_POWER_SRB_SIGNATURE;
    if(C->Signature[I]!=Signature[I]) break;
  }
  if(I!=sizeof(C->Signature)) {
    C->ReturnCode=MtkUfsPowerInvalid; S->SrbStatus=SRB_STATUS_INVALID_REQUEST;
    S->DataTransferLength=Bytes; StorPortNotification(RequestComplete,D,S); return;
  }
  InputGeneration=R->Generation; InputOperation=R->Operation;
  Op=InputOperation==MtkUfsMiniPowerPrepareDevice?UfsPowerOpPrepareDevice:
     InputOperation==MtkUfsMiniPowerStopHost?UfsPowerOpStopHost:
     InputOperation==MtkUfsMiniPowerRestartHost?UfsPowerOpRestartHost:UfsPowerOpNone;
  LiveResume=(BOOLEAN)(Op==UfsPowerOpRestartHost &&
    D->MiniPowerState==MtkUfsMiniPowerDevicePrepared &&
    D->MiniPowerFlags==MTK_UFS_POWER_DEVICE_DOWN_ACKED && D->Stage==UfsReady &&
    D->Transport.Attached && !D->Transport.Active && !D->Transport.UicPending &&
    !D->Transport.Hibernate8CommandDone && !D->Transport.StopInProgress);
  /* After a hibernation D3, storport's ScsiStopAdapter has detached the idle
   * lists of the DevicePrepared host. Firmware, the boot manager or the dump
   * copy may have run the controller since, so StopHost turns it off from
   * whatever it holds. */
  DetachedStop=(BOOLEAN)(Op==UfsPowerOpStopHost &&
    D->MiniPowerState==MtkUfsMiniPowerDevicePrepared &&
    D->MiniPowerFlags==MTK_UFS_POWER_DEVICE_DOWN_ACKED && D->Stage==UfsStopped && D->Restartable &&
    !D->Transport.Attached && !D->Transport.Active && !D->Transport.StopInProgress &&
    !D->StopRequested && !D->StopPermanent && !D->DmaQuarantined);
  if(InputOperation==MtkUfsMiniPowerQuery) {
    Result=InputGeneration!=0?MtkUfsPowerInvalid:
      (D->MiniPowerState==0?MtkUfsPowerBusy:MtkUfsPowerSuccess);
  } else if(Op==UfsPowerOpNone) {
    Result=MtkUfsPowerUnsupported;
  } else if(D->MiniPowerActive) {
    Result=(Op==D->MiniPowerOperation && InputGeneration==D->MiniPowerOperationGeneration)?
      MtkUfsPowerInProgress:
      (InputGeneration!=D->MiniPowerGeneration?MtkUfsPowerStaleGeneration:MtkUfsPowerBusy);
  } else if(Op==D->MiniPowerLastOperation && InputGeneration==D->MiniPowerOperationGeneration) {
    Result=D->MiniPowerResult;
  } else if(InputGeneration!=D->MiniPowerGeneration) {
    Result=MtkUfsPowerStaleGeneration;
  } else if(D->MiniPowerGeneration==MAXULONGLONG) {
    Result=MtkUfsPowerBusy;
  } else if((Op==UfsPowerOpPrepareDevice && D->MiniPowerState!=MtkUfsMiniPowerActive) ||
            (Op==UfsPowerOpStopHost && D->MiniPowerState!=MtkUfsMiniPowerDevicePrepared) ||
            (Op==UfsPowerOpRestartHost && D->MiniPowerState!=MtkUfsMiniPowerHostStopped && !LiveResume)) {
    Result=MtkUfsPowerWrongState;
  } else if((Op==UfsPowerOpPrepareDevice && (D->Stage!=UfsReady || !D->Transport.Attached)) ||
            (Op==UfsPowerOpStopHost && !DetachedStop && (D->Stage!=UfsReady || !D->Transport.Attached ||
              D->Transport.Active || !(D->MiniPowerFlags&MTK_UFS_POWER_DEVICE_DOWN_ACKED)))) {
    Result=MtkUfsPowerWrongState;
  } else if(Op==UfsPowerOpRestartHost &&
            ((!LiveResume && (D->Stage!=UfsStopped || D->Transport.Attached)) ||
             (LiveResume && (D->Stage!=UfsReady || !D->Transport.Attached || D->Transport.Active ||
              D->Transport.UicPending || D->Transport.Hibernate8CommandDone ||
              D->Transport.StopInProgress || D->DmaQuarantined)))) {
    Result=MtkUfsPowerWrongState;
  } else if(!D->Registers || !D->Dma || D->DmaQuarantined) {
    Result=MtkUfsPowerIoError;
  } else {
    D->MiniPowerGeneration++;
    D->MiniPowerOperationGeneration=D->MiniPowerGeneration;
    D->MiniPowerOperation=Op; D->MiniPowerActive=TRUE;
    D->MiniPowerStarted=UfsNow(D); D->MiniPowerResult=MtkUfsPowerInProgress;
    D->MiniPowerPhase=(Op==UfsPowerOpPrepareDevice)?UfsPowerPhaseWaitDrain:
      (Op==UfsPowerOpStopHost)?(DetachedStop?UfsPowerPhaseStopDetached:UfsPowerPhaseStopHost):
      (LiveResume?UfsPowerPhaseRestartLiveActive:UfsPowerPhaseRestartNop);
    if(DetachedStop) { D->Restartable=FALSE; D->MiniPowerPolls=0; }
    D->MiniPowerState=(Op==UfsPowerOpPrepareDevice)?MtkUfsMiniPowerDevicePreparing:
      (Op==UfsPowerOpStopHost)?MtkUfsMiniPowerHostStopping:MtkUfsMiniPowerHostRestarting;
    D->MiniPowerAdmissionClosed=TRUE;
    if(Op!=UfsPowerOpPrepareDevice && !LiveResume) D->Stage=UfsStopped;
    if(Op==UfsPowerOpPrepareDevice) D->MiniPowerFlags=0;
    Result=MtkUfsPowerInProgress;
    UfsQueueDpcLocked(D,UFS_DPC_WORK_POWER);
  }
  R->Flags=D->MiniPowerFlags; R->State=D->MiniPowerState;
  R->Generation=D->MiniPowerGeneration; R->Result=UfsMiniResult(Result);
  R->Capabilities=D->MiniPowerCapabilities;
  RtlCopyMemory((PUCHAR)S->DataBuffer+sizeof(*C),R,sizeof(*R));
  C->ReturnCode=R->Result; S->SrbStatus=SRB_STATUS_SUCCESS; S->DataTransferLength=Bytes;
  StorPortNotification(RequestComplete,D,S);
}
BOOLEAN UfsPassiveInitialize(PVOID Extension) {
    T70_TRACE_ENTRY();
  UFS_DEVICE *D=Extension;
  if(!D || !D->Registers || !D->Dma || D->DmaQuarantined || D->Stage!=UfsStarting) {
    T70_TRACE_STAGE(0,STATUS_DEVICE_NOT_READY,0);
    return FALSE;
  }
  if(!D->DpcInitialized) {
    StorPortInitializeDpc(D,&D->Dpc,UfsDpc);
    D->DpcInitialized=TRUE;
  } else if(!D->Restartable) {
    T70_TRACE_STAGE(D->Stage,STATUS_INVALID_DEVICE_STATE,0);
    return FALSE;
  }
  if(!D->RecordWorker && StorPortInitializeWorker(D,&D->RecordWorker)!=STOR_STATUS_SUCCESS) D->RecordWorker=NULL;
  UfsNote(D,D->RecordWorker!=NULL,0);
  if(!StorPortSynchronizeAccess(D,UfsQueueInitialWorkLocked,NULL)) {
    (void)StorPortSynchronizeAccess(D,UfsMarkInitFailedLocked,NULL);
    UfsNote(D,0,0);
    UfsRecordFlush(D);
    T70_TRACE_STAGE(D->Stage,STATUS_UNSUCCESSFUL,0);
    return FALSE;
  }
  UfsRecordFlush(D);
  return TRUE;
}
/* Sense key, ASC and ASCQ of a fixed-format sense, for the event record. */
static ULONG UfsSenseCode(const MTK_UFS_IO_RESULT *Result) {
  if(Result->SenseLength<14) return 0;
  return ((ULONG)(Result->Sense[2]&15U)<<16)|((ULONG)Result->Sense[12]<<8)|Result->Sense[13];
}
static BOOLEAN UfsCapacityRetryable(const MTK_UFS_IO_RESULT *Result) {
  if(Result->ScsiStatus!=2 || Result->SenseLength<14 ||
     (Result->Sense[0]&0x7eU)!=0x70) return FALSE;
  return (BOOLEAN)((Result->Sense[2]&15U)==6U ||
    ((Result->Sense[2]&15U)==2U && Result->Sense[12]==4U));
}

/* A transport fault: why MtkUfsTransport refused the completion or the
 * submission (MTK_UFS_FAULT_*), the command, the interrupt status and the
 * response UPIU as the device wrote it. The first note's register snapshot
 * (including the read-to-clear UIC error codes) is kept. */
static void UfsNoteFault(UFS_DEVICE *D,ULONG Status) {
  const MTK_UFS_TRANSPORT *T=&D->Transport;
  ULONG I;
  UfsNote(D,Status,((ULONG)T->FaultReason<<24)|((ULONG)D->PendingCdb[0]<<16)|
                   ((ULONG)T->FaultOcs<<8)|(D->Pending?1U:0U));
  D->RegsFrozen=TRUE;
  UfsNote(D,T->FaultReason,T->FaultIs);
  UfsNote(D,T->FaultReason,T->FaultDoor);
  for(I=0;I<4;I++)
    UfsNote(D,I,(ULONG)T->FaultResponse[4*I]|((ULONG)T->FaultResponse[4*I+1]<<8)|
                ((ULONG)T->FaultResponse[4*I+2]<<16)|((ULONG)T->FaultResponse[4*I+3]<<24));
  UfsNote(D,D->PendingCdbLength,D->PendingBytes);
}
/* The MODE SENSE(6) data the caller takes, as UfsAllocation. */
static ULONG UfsModeSense6Bytes(const SCSI_REQUEST_BLOCK *S) {
  return S->DataTransferLength<S->Cdb[4]?S->DataTransferLength:S->Cdb[4];
}
/* MODE SENSE(10) data as MODE SENSE(6) data: the 8-byte header becomes the
 * 4-byte one, the block descriptors and pages follow unchanged. MAXULONG when
 * the reply cannot be expressed in the 6-byte form. */
static ULONG UfsModeSense10To6(UFS_DEVICE *D,PSCSI_REQUEST_BLOCK S,ULONG Got) {
  const volatile UCHAR *M=D->Dma+MTK_UFS_DATA_OFFSET;
  PUCHAR Out=S->DataBuffer;
  UCHAR Header[4];
  ULONG Length,Blocks,N,I,Bytes=UfsModeSense6Bytes(S);
  if(Got<8 || (S->DataTransferLength && !Out)) return MAXULONG;
  Length=((ULONG)M[0]<<8)|M[1]; Blocks=((ULONG)M[6]<<8)|M[7];
  if(Blocks>255) return MAXULONG;
  Length=Length>=3?Length-3:0;
  Header[0]=(UCHAR)(Length>255?255:Length); Header[1]=M[2]; Header[2]=M[3]; Header[3]=(UCHAR)Blocks;
  if(!D->Gpt.Writable) Header[2]|=0x80; // MODE SENSE(6) WP
  N=4+(Got-8);
  if(N>Bytes) N=Bytes;
  for(I=0;I<N;I++) Out[I]=I<4?Header[I]:M[8+I-4];
  return N;
}
/* A temporary failure must not let later I/O pass the cache flush.
 * Retry the idempotent command within its original deadline. After the
 * retry budget, report failure without a busy status that Storport retries
 * outside this queue. */
static void UfsRetryFlush(UFS_DEVICE *D,PSCSI_REQUEST_BLOCK S) {
  if(D->StopRequested) return;
  S->ScsiStatus=0;
  if(UfsTimedOut(D,D->Started,D->Timeout)) {
    UfsStop(D,SRB_STATUS_TIMEOUT);
    return;
  }
  if(D->FlushRetries<UFS_FLUSH_RETRIES) {
    D->FlushRetries++;
    MTK_UFS_IO_STATUS Status=MtkUfsTransportWriteScsi(&D->Transport,D->PendingCdb,D->PendingCdbLength,0,NULL);
    if(Status!=MtkUfsIoSuccess) { UfsNoteFault(D,Status); UfsStop(D,SRB_STATUS_ERROR); }
    return;
  }
  UfsCompletePending(D,S,SRB_STATUS_ERROR,0);
}

/* The slot completed but the controller or the device failed the command
 * (OCS, unexpected response UPIU). Linux completes such a command with
 * DID_ERROR, or DID_REQUEUE for an aborted/invalid OCS, and keeps the host;
 * so does this driver. Initialization commands are retried. */
static void UfsCommandFailed(UFS_DEVICE *D,const MTK_UFS_IO_RESULT *Result) {
  PSCSI_REQUEST_BLOCK S;
  MTK_UFS_IO_STATUS Status;
  UCHAR Cdb[16]={0x9e,0x10,0,0,0,0,0,0,0,0,0,0,0,32};
  UfsNote(D,MtkUfsIoCommandError,((ULONG)Result->Reason<<24)|((ULONG)D->PendingCdb[0]<<16)|
                                 ((ULONG)Result->Ocs<<8)|Result->Requeue);
  UfsNote(D,Result->Reason,(ULONG)Result->Sense[0]|((ULONG)Result->Sense[1]<<8)|
                           ((ULONG)Result->Sense[2]<<16)|((ULONG)Result->Sense[3]<<24));
  UfsNote(D,Result->Reason,(ULONG)Result->Sense[12]|((ULONG)Result->Sense[13]<<8)|
                           ((ULONG)Result->Sense[14]<<16)|((ULONG)Result->Sense[15]<<24));
  if(D->Stage==UfsNop || D->Stage==UfsCapacity) {
    if(D->CapacityAttempts<3 && !UfsTimedOut(D,D->Started,D->Timeout)) {
      D->CapacityAttempts++;
      Status=D->Stage==UfsNop?MtkUfsTransportNop(&D->Transport):
                              MtkUfsTransportScsi(&D->Transport,Cdb,16,32);
      if(Status!=MtkUfsIoSuccess) { UfsNoteFault(D,Status); UfsStop(D,SRB_STATUS_ERROR); }
      return;
    }
    UfsStop(D,SRB_STATUS_ERROR); return;
  }
  S=D->Pending;
  if(!S) { UfsStop(D,SRB_STATUS_ERROR); return; }
  if(D->PendingShutdown) { UfsShutdownStopAndComplete(D,S,SRB_STATUS_ERROR); return; }
  if(D->PendingIsFlush && Result->Requeue) { UfsRetryFlush(D,S); return; }
  S->ScsiStatus=0;
  UfsCompletePending(D,S,Result->Requeue?SRB_STATUS_BUSY:SRB_STATUS_ERROR,0);
}
/* DPC, Ready just reached, no command or UIC command in flight: DME_GET of
 * the link attributes for the MtkIo record. The polls run at DISPATCH_LEVEL
 * without InterruptLock (the DPC owns the transport; the ISR acknowledges
 * transfer and error status only, never UCCS), at most UFS_LINK_POLLS of
 * UFS_LINK_POLL_US an attribute; only the result is published under the
 * lock. A failed read leaves its LinkRead bit clear. */
static void UfsReadLink(UFS_DEVICE *D) {
  STOR_LOCK_HANDLE Lock;
  ULONG Link[UFS_LINK_ATTRIBUTES],Read=0,I;
  uint32_t Value;
  RtlFillMemory(Link,sizeof(Link),0xff);
  for(I=0;I<UFS_LINK_ATTRIBUTES;I++) {
    MTK_UFS_IO_STATUS Status=MtkUfsTransportDmeGet(&D->Transport,UfsLinkAttributes[I],
                                                   UFS_LINK_POLL_US,UFS_LINK_POLLS,&Value);
    /* A late UIC completion belongs to this attribute: start no other
     * command. UfsParkHost acknowledges it before PRM takes the host. */
    if(Status==MtkUfsIoPending) break;
    if(Status==MtkUfsIoSuccess) { Link[I]=Value; Read|=1U<<I; }
  }
  UfsLockInterrupt(D,&Lock);
  RtlCopyMemory(D->Io.Link,Link,sizeof(D->Io.Link)); D->Io.LinkRead=Read;
  D->IoDirty=TRUE;
  UfsUnlockInterrupt(D,&Lock);
}
/* Out of the data area, which is device memory on Windows ARM64 (an
 * uncached common buffer): aligned eight-byte loads only, as each load is a
 * bus transaction of its own and a misaligned one faults. */
#ifndef UFS_COPY_OUT_PROBE
/* Tests stop here halfway through a copy to land an interrupt or a stop. */
#define UFS_COPY_OUT_PROBE(Destination,Done,Total) ((void)0)
#endif
static void UfsCopyOut(PVOID Destination,const volatile UCHAR *Source,ULONG Bytes) {
  PUCHAR Out=Destination; ULONG Done=0;
  while(Bytes && ((ULONG_PTR)Source&7U)) { *Out++=*Source++; Bytes--; Done++; }
  while(Bytes>=8) {
    ULONGLONG V=*(const volatile ULONGLONG *)Source; ULONG I;
    for(I=0;I<8;I++) Out[I]=(UCHAR)(V>>(8*I));
    Out+=8; Source+=8; Bytes-=8; Done+=8;
    if(Done==(Done+Bytes)/2) UFS_COPY_OUT_PROBE(Destination,Done,Done+Bytes);
  }
  while(Bytes--) *Out++=*Source++;
}
static void UfsPublishDisk(UFS_DEVICE *D) {
  STOR_LOCK_HANDLE Lock;
  UfsLockInterrupt(D,&Lock);
  D->Stage=UfsReady;
  if(D->MiniPowerGeneration==0) D->MiniPowerGeneration=1;
  D->MiniPowerState=MtkUfsMiniPowerActive;
  D->MiniPowerCapabilities=MTK_UFS_POWER_CAP_PROGRESS;
  D->MiniPowerFlags=0; D->MiniPowerAdmissionClosed=FALSE;
  UfsUnlockInterrupt(D,&Lock);
  UfsReadLink(D);
  /* HwInitialize returned before the LU was ready. Repeat any earlier scan. */
  UfsNote(D,0,(ULONG)(MTK_UFS_USER_BYTES/MTK_UFS_BLOCK_BYTES-1));
  StorPortNotification(BusChangeDetected,D,0);
}

/* Read the primary GPT before opening LU2 to classpnp. Initialization
 * uses exclusive slot-zero commands without an SRB or caller buffer. */
static void UfsReadLayout(UFS_DEVICE *D,UFS_STAGE Stage,ULONG Lba,ULONG Blocks) {
  UCHAR Read[10]={0x28,0,(UCHAR)(Lba>>24),(UCHAR)(Lba>>16),(UCHAR)(Lba>>8),(UCHAR)Lba,
                  0,(UCHAR)(Blocks>>8),(UCHAR)Blocks,0};
  MTK_UFS_IO_STATUS Status=MtkUfsTransportScsi(&D->Transport,Read,sizeof(Read),Blocks*MTK_UFS_BLOCK_BYTES);
  if(Status!=MtkUfsIoSuccess) {
    UfsNoteFault(D,Status);
    UfsStop(D,SRB_STATUS_ERROR);
    return;
  }
  D->Stage=Stage;
  D->Started=UfsNow(D);
}

static void UfsLayoutComplete(UFS_DEVICE *D,MTK_UFS_IO_STATUS Status,const MTK_UFS_IO_RESULT *Result) {
  MTK_GPT_ARRAY *Primary=&D->Gpt.Array[0];
  ULONG Blocks=D->Stage==UfsGptHeader?1:Primary->Blocks;
  ULONG Bytes=Blocks*MTK_UFS_BLOCK_BYTES;
  if(Status==MtkUfsIoSuccess && !Result->ScsiStatus && Result->Transferred==Bytes) {
    UfsCopyOut(D->GptWrite,D->Dma+MTK_UFS_DATA_OFFSET,Bytes);
    if(D->Stage==UfsGptHeader) {
      MtkGptViewRead(&D->Gpt,1,1,D->GptWrite);
      if(Primary->Known && D->Gpt.Alternate==MTK_UFS_USER_BYTES/MTK_UFS_BLOCK_BYTES-1 &&
         Primary->Blocks<=MTK_UFS_DATA_BYTES/MTK_UFS_BLOCK_BYTES) {
        UfsReadLayout(D,UfsGptEntries,(ULONG)Primary->Lba,Primary->Blocks);
        return;
      }
    } else {
      MtkGptViewCheckLayout(&D->Gpt,D->GptWrite,Bytes);
    }
  }
  /* A failed read or invalid table leaves the disk available for reads. */
  UfsNote(D,Status,D->Gpt.Writable);
  UfsPublishDisk(D);
}
static void UfsReadPrimaryGpt(UFS_DEVICE *D) {
  MtkGptViewInit(&D->Gpt,MTK_UFS_BLOCK_BYTES);
  UfsReadLayout(D,UfsGptHeader,1,1);
}
static void UfsApplyUnitQueueDepth(UFS_DEVICE *D,MTK_UFS_IO_STATUS Status,const MTK_UFS_IO_RESULT *Result) {
  /* Android ufshcd_lu_init: zero uses the host's limit; a nonzero per-LU
   * limit clamps it. A rejected or malformed reply keeps depth one. */
  if(Status==MtkUfsIoSuccess) {
    D->DataQueueDepth=D->Transport.SlotCount;
    if(Result->UnitQueueDepth && Result->UnitQueueDepth<D->DataQueueDepth)
      D->DataQueueDepth=Result->UnitQueueDepth;
  }
  UfsNote(D,Status,D->DataQueueDepth);
  UfsReadPrimaryGpt(D);
}
static void UfsService(UFS_DEVICE *D) {
  MTK_UFS_IO_RESULT Result;
  MTK_UFS_IO_STATUS Status;
  uint64_t Last;
  uint32_t Block;
  PSCSI_REQUEST_BLOCK S;
  UCHAR Cdb[16]={0x9e,0x10,0,0,0,0,0,0,0,0,0,0,0,32};
  if(D->MiniPowerActive && !D->Pending) return;
  if(D->Stage==UfsStopped) return;
  if(D->PendingShutdown && D->ShutdownPhase==UfsShutdownHibernate8) {
    S=D->Pending;
    if(UfsTimedOut(D,D->Started,D->Timeout)) {
      UfsShutdownStopAndComplete(D,S,SRB_STATUS_TIMEOUT);
      return;
    }
    Status=MtkUfsTransportPollHibernate8(&D->Transport);
    if(Status==MtkUfsIoPending) return;
    UfsShutdownStopAndComplete(D,S,Status==MtkUfsIoSuccess?SRB_STATUS_SUCCESS:SRB_STATUS_ERROR);
    return;
  }
  if(!D->Transport.Active) return;
  Status=MtkUfsTransportPoll(&D->Transport,&Result);
  if(Status==MtkUfsIoPending) {
    if(UfsTimedOut(D,D->Started,D->Timeout)) UfsStop(D,SRB_STATUS_TIMEOUT);
    return;
  }
  if(D->Stage==UfsUnitDescriptor && (Status==MtkUfsIoSuccess || Status==MtkUfsIoCommandError)) {
    UfsApplyUnitQueueDepth(D,Status,&Result);
    return;
  }
  if((D->Stage==UfsGptHeader || D->Stage==UfsGptEntries) &&
     (Status==MtkUfsIoSuccess || Status==MtkUfsIoCommandError)) {
    UfsLayoutComplete(D,Status,&Result);
    return;
  }
  if(Status==MtkUfsIoCommandError) { UfsCommandFailed(D,&Result); return; }
  if(Status!=MtkUfsIoSuccess) { UfsNoteFault(D,Status); UfsStop(D,SRB_STATUS_ERROR); return; }
  if(D->Stage==UfsNop) {
    Status=MtkUfsTransportScsi(&D->Transport,Cdb,16,32);
    if(Status!=MtkUfsIoSuccess) { UfsNoteFault(D,Status); UfsStop(D,SRB_STATUS_ERROR); return; }
    D->Stage=UfsCapacity; D->CapacityAttempts=1; D->Started=UfsNow(D); UfsNote(D,0,0); return;
  }
  if(D->Stage==UfsCapacity) {
    UCHAR Capacity[32]; ULONG I;
    Last=0; Block=0;
    UfsNote(D,Result.ScsiStatus,UfsSenseCode(&Result));
    if(UfsCapacityRetryable(&Result) && D->CapacityAttempts<3 &&
       !UfsTimedOut(D,D->Started,D->Timeout)) {
      D->CapacityAttempts++;
      Status=MtkUfsTransportScsi(&D->Transport,Cdb,16,32);
      if(Status!=MtkUfsIoSuccess) { UfsNoteFault(D,Status); UfsStop(D,SRB_STATUS_ERROR); }
      return;
    }
    for(I=0;I<sizeof(Capacity);I++) Capacity[I]=D->Dma[MTK_UFS_DATA_OFFSET+I];
    if(Result.ScsiStatus || Result.Transferred!=32 ||
       MtkUfsDecodeReadCapacity16(Capacity,sizeof(Capacity),&Last,&Block)!=MtkUfsCoreSuccess ||
       Block!=MTK_UFS_BLOCK_BYTES || !MtkUfsCapacityMatches(Last,Block,MTK_UFS_USER_BYTES)) {
      UfsNote(D,Result.Transferred,Block); UfsNote(D,(ULONG)(Last>>32),(ULONG)Last);
      UfsStop(D,SRB_STATUS_ERROR); return;
    }
    if(D->Transport.SlotCount>1) {
      Status=MtkUfsTransportReadUnitQueueDepth(&D->Transport);
      if(Status!=MtkUfsIoSuccess) { UfsNoteFault(D,Status); UfsStop(D,SRB_STATUS_ERROR); return; }
      D->Stage=UfsUnitDescriptor;
      D->Started=UfsNow(D);
      return;
    }
    UfsReadPrimaryGpt(D);
    return;
  }
  S=D->Pending;
  if(!S) { UfsStop(D,SRB_STATUS_ERROR); return; }
  S->ScsiStatus=Result.ScsiStatus;
  if(Result.ScsiStatus) {
    ULONG N=Result.SenseLength;
    UfsNote(D,Result.ScsiStatus,((ULONG)D->PendingCdb[0]<<24)|(UfsSenseCode(&Result)&0xffffffU));
    if(D->PendingIsFlush && (Result.ScsiStatus==SCSISTAT_BUSY || Result.ScsiStatus==SCSISTAT_QUEUE_FULL)) {
      UfsRetryFlush(D,S);
      return;
    }
    UCHAR SrbStatus=SRB_STATUS_ERROR;
    if(N>S->SenseInfoBufferLength) N=S->SenseInfoBufferLength;
    if(N && S->SenseInfoBuffer) {
      RtlCopyMemory(S->SenseInfoBuffer,Result.Sense,N); S->SenseInfoBufferLength=(UCHAR)N;
      SrbStatus|=SRB_STATUS_AUTOSENSE_VALID;
    }
    if(D->PendingShutdown) {
      UfsShutdownStopAndComplete(D,S,SrbStatus);
      return;
    }
    UfsCompletePending(D,S,SrbStatus,0); return;
  }
  if(D->PendingModeSense6) {
    ULONG N=UfsModeSense10To6(D,S,Result.Transferred);
    if(N==MAXULONG) { UfsCompletePending(D,S,SRB_STATUS_ERROR,0); return; }
    UfsCompletePending(D,S,N==UfsModeSense6Bytes(S)?SRB_STATUS_SUCCESS:SRB_STATUS_DATA_OVERRUN,N);
    return;
  }
  if(Result.Transferred>S->DataTransferLength || (Result.Transferred && !S->DataBuffer)) {
    UfsStop(D,SRB_STATUS_ERROR); return;
  }
  if(D->PendingShutdown && D->ShutdownPhase==UfsShutdownCache) {
    if(Result.Transferred || MtkUfsTransportPowerDown(&D->Transport)!=MtkUfsIoSuccess) {
      UfsShutdownStopAndComplete(D,S,SRB_STATUS_ERROR);
      return;
    }
    D->ShutdownPhase=UfsShutdownPowerDown; D->Started=UfsNow(D);
    return;
  }
  if(D->PendingShutdown && D->ShutdownPhase==UfsShutdownPowerDown) {
    if(Result.Transferred || MtkUfsTransportBeginHibernate8(&D->Transport)!=MtkUfsIoSuccess) {
      UfsShutdownStopAndComplete(D,S,SRB_STATUS_ERROR);
      return;
    }
    D->ShutdownPhase=UfsShutdownHibernate8; D->Started=UfsNow(D);
    D->Timeout=UFS_HIBERN8_TIMEOUT_100NS;
    return;
  }
  /* A direct read is already in the caller's pages; the OS ends the DMA
   * mapping (and invalidates the cache) when the request completes. */
  if(Result.Transferred && !D->PendingWrite && !D->PendingDirect) {
    UfsCopyOut(S->DataBuffer,D->Dma+MTK_UFS_DATA_OFFSET,Result.Transferred);
    if(!D->Gpt.Writable && D->PendingCdb[0]==0x5a && Result.Transferred>=4)
      ((PUCHAR)S->DataBuffer)[3]|=0x80; // MODE SENSE(10) WP
    UfsGptRead(D,S,Result.Transferred);
  }
  if(D->PendingShutdown) {
    UfsShutdownStopAndComplete(D,S,SRB_STATUS_SUCCESS);
    return;
  }
  UfsCompletePending(D,S,Result.Transferred==D->PendingBytes?SRB_STATUS_SUCCESS:SRB_STATUS_DATA_OVERRUN,Result.Transferred);
}
/* The data length of a command with an allocation length: the SRB buffer may
 * be larger (classpnp rounds it up to the shared-data alignment on ARM64:
 * class.c ClasspGetInquiryVpdSupportInfo, utils.c ClassReadCapacity16) and
 * the device never returns more than the smaller of the two. UFS sends that
 * one length in the CDB and the UPIU. It is also what the SRB status is judged
 * by: classpnp takes a full READ CAPACITY(16) reply only as a success. */
static ULONG UfsAllocation(PUCHAR C,ULONG N,ULONG Bytes) {
  ULONG First,Count,I,Length=0;
  switch(C[0]) {
  case 0x03: case 0x1a: if(N!=6) return Bytes; First=4; Count=1; break;
  case 0x12: if(N!=6) return Bytes; First=3; Count=2; break;
  case 0x5a: if(N!=10) return Bytes; First=7; Count=2; break;
  case 0x9e: if(N!=16) return Bytes; First=10; Count=4; break;
  case 0xa0: if(N!=12) return Bytes; First=6; Count=4; break;
  default: return Bytes;
  }
  for(I=0;I<Count;I++) Length=(Length<<8)|C[First+I];
  if(Length<=Bytes) return Length;
  for(I=0;I<Count;I++) C[First+I]=(UCHAR)(Bytes>>(8*(Count-1-I)));
  return Bytes;
}
/* Blocks of a READ or WRITE (6/10/12/16) the transport accepted. */
static BOOLEAN UfsBlockRange(const UCHAR *C,ULONG N,ULONGLONG *Lba,ULONG *Blocks) {
  switch(C[0]) {
  case 0x08: case 0x0a:
    if(N!=6) return FALSE;
    *Lba=((ULONG)(C[1]&0x1fU)<<16)|((ULONG)C[2]<<8)|C[3]; *Blocks=C[4]?C[4]:256U; return TRUE;
  case 0x28: case 0x2a:
    if(N!=10) return FALSE;
    *Lba=((ULONG)C[2]<<24)|((ULONG)C[3]<<16)|((ULONG)C[4]<<8)|C[5];
    *Blocks=((ULONG)C[7]<<8)|C[8]; return TRUE;
  case 0xa8: case 0xaa:
    if(N!=12) return FALSE;
    *Lba=((ULONG)C[2]<<24)|((ULONG)C[3]<<16)|((ULONG)C[4]<<8)|C[5];
    *Blocks=((ULONG)C[6]<<24)|((ULONG)C[7]<<16)|((ULONG)C[8]<<8)|C[9]; return TRUE;
  case 0x88: case 0x8a: {
    ULONG I; ULONGLONG L=0;
    if(N!=16) return FALSE;
    for(I=2;I<10;I++) L=(L<<8)|C[I];
    *Lba=L; *Blocks=((ULONG)C[10]<<24)|((ULONG)C[11]<<16)|((ULONG)C[12]<<8)|C[13]; return TRUE;
  }
  default: return FALSE;
  }
}
static void UfsGptRead(UFS_DEVICE *D,PSCSI_REQUEST_BLOCK S,ULONG Transferred) {
  ULONGLONG Lba; ULONG Blocks,N;
  if(!UfsBlockRange(D->PendingCdb,D->PendingCdbLength,&Lba,&Blocks)) return;
  if(Blocks>Transferred/MTK_UFS_BLOCK_BYTES) Blocks=Transferred/MTK_UFS_BLOCK_BYTES;
  N=MtkGptViewRead(&D->Gpt,Lba,Blocks,S->DataBuffer);
  if(N && !D->GptShownNoted) {
    D->GptShownNoted=TRUE;
    UfsNote(D,D->Gpt.Array[1].Known,(N<<16)|D->Gpt.Array[0].Count);
  }
}
/* The first protected range of an UNMAP parameter list (SBC: block descriptor
 * data length at byte 2, 16-byte descriptors from byte 8), if any. */
static BOOLEAN UfsUnmapAllowed(UFS_DEVICE *D,const UCHAR *P,ULONG Bytes,ULONGLONG *Lba,ULONG *Blocks) {
  ULONG End=8U+(((ULONG)P[2]<<8)|P[3]),I;
  if(End>Bytes) End=Bytes;
  for(P+=8;End>=24;End-=16,P+=16) {
    for(*Lba=0,I=0;I<8;I++) *Lba=(*Lba<<8)|P[I];
    *Blocks=((ULONG)P[8]<<24)|((ULONG)P[9]<<16)|((ULONG)P[10]<<8)|P[11];
    if(!MtkGptViewUnmapAllowed(&D->Gpt,*Lba,*Blocks)) return FALSE;
  }
  return TRUE;
}
static BOOLEAN UfsGptWriteAllowed(UFS_DEVICE *D,PSCSI_REQUEST_BLOCK S,const UCHAR *Cdb,ULONG CdbLength,ULONG Bytes) {
  ULONGLONG Lba=0; ULONG Blocks=0;
  if(!Bytes) return TRUE; // SYNCHRONIZE CACHE and zero-length writes
  if(!D->Gpt.Writable) {
    D->Gpt.Refused++;
  } else if(Cdb[0]==0x42) {
    if(UfsUnmapAllowed(D,S->DataBuffer,Bytes,&Lba,&Blocks)) return TRUE;
  } else if(UfsBlockRange(Cdb,CdbLength,&Lba,&Blocks) && (ULONGLONG)Blocks*MTK_UFS_BLOCK_BYTES==Bytes) {
    if(MtkGptViewWriteAllowed(&D->Gpt,Lba,Blocks,S->DataBuffer)) return TRUE;
    if(!D->GptRefusedNoted)
      UfsNote(D,D->Gpt.WriteReject,D->Gpt.WriteRejectDetail);
  }
  if(!D->GptRefusedNoted) {
    D->GptRefusedNoted=TRUE;
    UfsNote(D,Blocks,(ULONG)Lba);
  }
  return FALSE;
}
/* The data a write sends: the caller's, or GptWrite with the masks off. */
static const VOID *UfsGptWriteData(UFS_DEVICE *D,PSCSI_REQUEST_BLOCK S) {
  ULONGLONG Lba; ULONG Blocks,N,Fixed;
  if(!D->PendingBytes || !UfsBlockRange(D->PendingCdb,D->PendingCdbLength,&Lba,&Blocks) ||
     (ULONGLONG)Blocks*MTK_UFS_BLOCK_BYTES!=D->PendingBytes ||
     D->PendingBytes>sizeof(D->GptWrite) || !MtkGptViewWriteTouches(&D->Gpt,Lba,Blocks))
    return S->DataBuffer;
  RtlCopyMemory(D->GptWrite,S->DataBuffer,D->PendingBytes);
  Fixed=D->Gpt.HeadersFixed;
  N=MtkGptViewWrite(&D->Gpt,Lba,Blocks,D->GptWrite);
  if(N && !D->GptRestoredNoted) {
    D->GptRestoredNoted=TRUE;
    UfsNote(D,Blocks,(N<<16)|(ULONG)Lba);
  }
  if(D->Gpt.HeadersFixed!=Fixed && !D->GptFixedNoted) {
    D->GptFixedNoted=TRUE;
    UfsNote(D,Blocks,D->Gpt.HeadersFixed);
  }
  return D->GptWrite;
}
/* Keep GPT operations and ordered SCSI requests on the exclusive path.
 * The usable LBA bounds exclude both GPTs even before Windows reads them. */
static BOOLEAN UfsQueueBlockLocked(UFS_DEVICE *D,PSCSI_REQUEST_BLOCK S,const UCHAR *Cdb,ULONG Length,
                                  ULONG Bytes,BOOLEAN Write,ULONGLONG Timeout) {
  ULONGLONG Lba;
  ULONG Blocks,Index;
  UFS_BLOCK_IO *Io;
  if(D->DmaSlots<=1 || !Bytes || !D->Gpt.PrimaryKnown ||
     ((S->SrbFlags&SRB_FLAGS_QUEUE_ACTION_ENABLE) && S->QueueAction!=SRB_SIMPLE_TAG_REQUEST) ||
     !UfsBlockRange(Cdb,Length,&Lba,&Blocks) || Lba<D->Gpt.FirstUsable || Lba>D->Gpt.LastUsable ||
     !Blocks || Blocks-1>D->Gpt.LastUsable-Lba) return FALSE;
  if(D->BlockCount>=D->DmaSlots) {
    UfsComplete(D,S,SRB_STATUS_BUSY,0);
    return TRUE;
  }
  Index=(D->WaitingHead+D->WaitingCount)%MTK_UFS_MAX_TRANSFER_SLOTS;
  Io=&D->Waiting[Index];
  Io->Request=S; Io->Lba=Lba; Io->Blocks=Blocks; Io->Write=Write;
  Io->QueuedAt=UfsNow(D); Io->Timeout=Timeout;
  D->WaitingCount++;
  D->BlockCount++;
  S->SrbStatus=SRB_STATUS_PENDING;
  UfsQueueDpcLocked(D,UFS_DPC_WORK_START);
  return TRUE;
}
/* Keep arrival order for overlapping accesses when either writes. */
static BOOLEAN UfsBlocksConflict(const UFS_BLOCK_IO *A,const UFS_BLOCK_IO *B) {
  return (BOOLEAN)((A->Write || B->Write) &&
    A->Lba<B->Lba+B->Blocks && B->Lba<A->Lba+A->Blocks);
}

static UFS_BLOCK_IO *UfsWaitingBlock(UFS_DEVICE *D,ULONG Offset) {
  return &D->Waiting[(D->WaitingHead+Offset)%MTK_UFS_MAX_TRANSFER_SLOTS];
}

/* Pick the oldest eligible request. A blocked write must still precede
 * overlapping queued reads, but it need not stall independent I/O. Only
 * simple block requests reach this queue. Flush and ordered SRBs drain it. */
static UFS_BLOCK_IO *UfsTakeBlockLocked(UFS_DEVICE *D,ULONG *Slot) {
  ULONG Free=0,Offset,I,Eligible=D->WaitingCount;
  if(!Eligible || D->StopRequested) return NULL;
  if(D->Pending) {
    ULONG Running=D->BlockCount-D->WaitingCount;
    if(D->BlocksBeforePending<=Running) return NULL;
    Eligible=D->BlocksBeforePending-Running;
  }
  while(Free<D->DataQueueDepth && D->Running[Free].Request) Free++;
  if(Free==D->DataQueueDepth) return NULL;
  for(Offset=0;Offset<Eligible;Offset++) {
    UFS_BLOCK_IO *Candidate=UfsWaitingBlock(D,Offset);
    for(I=0;I<D->DataQueueDepth;I++)
      if(D->Running[I].Request && UfsBlocksConflict(Candidate,&D->Running[I])) break;
    if(I<D->DataQueueDepth) continue;
    for(I=0;I<Offset;I++)
      if(UfsBlocksConflict(Candidate,UfsWaitingBlock(D,I))) break;
    if(I<Offset) continue;

    D->Running[Free]=*Candidate;
    /* Close the gap from the head so unrelated requests retain arrival order. */
    for(I=Offset;I>0;I--) *UfsWaitingBlock(D,I)=*UfsWaitingBlock(D,I-1);
    UfsWaitingBlock(D,0)->Request=NULL;
    D->WaitingHead=(D->WaitingHead+1)%MTK_UFS_MAX_TRANSFER_SLOTS;
    D->WaitingCount--;
    *Slot=Free;
    return &D->Running[Free];
  }
  return NULL;
}
static void UfsSubmitBlocks(UFS_DEVICE *D) {
  STOR_LOCK_HANDLE Lock;
  ULONG I,Slot;
  for(I=0;I<D->DataQueueDepth;I++) {
    MTK_UFS_IO_STATUS Status;
    UFS_BLOCK_IO *Io;
    PSCSI_REQUEST_BLOCK S;
    UfsLockInterrupt(D,&Lock);
    Io=UfsTakeBlockLocked(D,&Slot);
    UfsUnlockInterrupt(D,&Lock);
    if(!Io) return;
    if(UfsTimedOut(D,Io->QueuedAt,Io->Timeout)) {
      UfsStop(D,SRB_STATUS_TIMEOUT);
      return;
    }
    /* The DPC owns hardware submissions and the slot's DMA buffer.
     * Leave InterruptLock before copying caller data into common memory. */
    S=Io->Request;
    Status=MtkUfsTransportBlockScsi(&D->Transport,Slot,S->Cdb,S->CdbLength,
                                    S->DataTransferLength,Io->Write?S->DataBuffer:NULL);
    if(Status!=MtkUfsIoSuccess) {
      UfsNoteFault(D,Status);
      UfsStop(D,SRB_STATUS_ERROR);
      return;
    }
  }
}
static BOOLEAN UfsCompleteBlock(UFS_DEVICE *D,ULONG Slot,const MTK_UFS_IO_RESULT *Result) {
  UFS_BLOCK_IO *Io=&D->Running[Slot];
  PSCSI_REQUEST_BLOCK S=Io->Request;
  ULONG Bytes=Result->Transferred;
  STOR_LOCK_HANDLE Lock;
  UCHAR Status;
  if(!S || Bytes>S->DataTransferLength) {
    UfsStop(D,SRB_STATUS_ERROR);
    return FALSE;
  }
  S->ScsiStatus=Result->ScsiStatus;
  if(Result->Reason) {
    UfsNote(D,MtkUfsIoCommandError,((ULONG)Result->Reason<<24)|((ULONG)S->Cdb[0]<<16)|
                                 ((ULONG)Result->Ocs<<8)|Result->Requeue);
    Status=Result->Requeue?SRB_STATUS_BUSY:SRB_STATUS_ERROR;
    Bytes=0;
  } else if(Result->ScsiStatus) {
    ULONG SenseBytes=Result->SenseLength;
    Status=SRB_STATUS_ERROR;
    Bytes=0;
    if(SenseBytes>S->SenseInfoBufferLength) SenseBytes=S->SenseInfoBufferLength;
    if(SenseBytes && S->SenseInfoBuffer) {
      RtlCopyMemory(S->SenseInfoBuffer,Result->Sense,SenseBytes);
      S->SenseInfoBufferLength=(UCHAR)SenseBytes;
      Status|=SRB_STATUS_AUTOSENSE_VALID;
    }
  } else {
    Status=Bytes==S->DataTransferLength?SRB_STATUS_SUCCESS:SRB_STATUS_DATA_OVERRUN;
    if(!Io->Write) {
      if(Status==SRB_STATUS_SUCCESS)
        UfsCopyOut(S->DataBuffer,D->Dma+Slot*MTK_UFS_DMA_BYTES+MTK_UFS_DATA_OFFSET,Bytes);
      else
        Bytes=0; /* no part of a short block read uses the reused DMA buffer */
    }
  }
  UfsLockInterrupt(D,&Lock);
  if(UfsLatchedErrorsFatal(D) || D->IrqMaskUnverified)
    UfsRequestStopLocked(D,SRB_STATUS_ERROR,UfsStopDisableHce);
  if(D->StopRequested) {
    UfsUnlockInterrupt(D,&Lock);
    return FALSE;
  }
  UfsRecordIoLocked(D,S->Cdb[0],TRUE,Io->Write,FALSE,Io->QueuedAt,Status,Bytes);
  Io->Request=NULL;
  D->BlockCount--;
  if(D->Pending) D->BlocksBeforePending--;
  UfsUnlockInterrupt(D,&Lock);
  UfsComplete(D,S,Status,Bytes);
  return TRUE;
}
static void UfsServiceBlocks(UFS_DEVICE *D) {
  MTK_UFS_IO_RESULT Results[MTK_UFS_MAX_TRANSFER_SLOTS];
  MTK_UFS_IO_STATUS Status;
  uint32_t Done;
  ULONG Slot;
  if(!D->Transport.Active) return;
  Status=MtkUfsTransportPollBlocks(&D->Transport,Results,&Done);
  if(Status==MtkUfsIoSuccess) {
    for(Slot=0;Slot<D->DataQueueDepth;Slot++)
      if((Done&(1U<<Slot)) && !UfsCompleteBlock(D,Slot,&Results[Slot])) return;
  } else if(Status!=MtkUfsIoPending) {
    UfsNoteFault(D,Status);
    UfsStop(D,SRB_STATUS_ERROR);
    return;
  }
  for(Slot=0;Slot<D->DataQueueDepth;Slot++) {
    const UFS_BLOCK_IO *Io=&D->Running[Slot];
    if(Io->Request && UfsTimedOut(D,Io->QueuedAt,Io->Timeout)) {
      UfsStop(D,SRB_STATUS_TIMEOUT);
      return;
    }
  }
}
static void UfsRecordStopEvidence(UFS_DEVICE *D) {
  if(!UfsHostReachable(D)) {
    D->LastIs=D->LastIe=D->LastHce=D->LastRun=D->LastDoor=UINT32_MAX;
    D->LastUtrlBaseLow=D->LastUtrlBaseHigh=D->LastUtmrlBaseLow=D->LastUtmrlBaseHigh=UINT32_MAX;
    return;
  }
  D->LastIs=UfsRead(D,0x20); D->LastIe=UfsRead(D,0x24); D->LastHce=UfsRead(D,0x34);
  D->LastRun=UfsRead(D,0x60)|UfsRead(D,0x80); D->LastDoor=UfsRead(D,0x58)|UfsRead(D,0x78);
  D->LastUtrlBaseLow=UfsRead(D,0x50); D->LastUtrlBaseHigh=UfsRead(D,0x54);
  D->LastUtmrlBaseLow=UfsRead(D,0x70); D->LastUtmrlBaseHigh=UfsRead(D,0x74);
}
static void UfsNotifyLinkDownOnce(UFS_DEVICE *D) {
  if(!D->StopLinkDownSent) {
    D->StopLinkDownSent=TRUE;
    UfsNote(D,D->StopRequested,0);
    StorPortNotification(LinkDown,D);
  }
}
static void UfsStopStep(UFS_DEVICE *D) {
  MTK_UFS_IO_STATUS Status;
  PSCSI_REQUEST_BLOCK Aborted[MTK_UFS_MAX_TRANSFER_SLOTS], S=NULL;
  ULONG I,Count=0;
  UCHAR Completion;
  STOR_LOCK_HANDLE Lock;
  if(!D->StopRequested || D->StopPermanent) return;
  UfsNotifyLinkDownOnce(D);
  if(!D->Transport.Attached) Status=MtkUfsIoSuccess;
  else if(D->Transport.StopInProgress) Status=MtkUfsTransportPollStop(&D->Transport);
  else Status=MtkUfsTransportBeginStop(&D->Transport);
  D->StopAttempts++;
  UfsRecordStopEvidence(D);
  if(Status==MtkUfsIoPending) {
    if(D->StopAttempts<UFS_STOP_RETRY_MAX) D->StopRetryPending=TRUE;
    else Status=MtkUfsIoUnsafeDma;
  }
  if(Status==MtkUfsIoSuccess || Status==MtkUfsIoUnsafeDma ||
     Status==MtkUfsIoError || Status==MtkUfsIoNotReady) {
    UfsLockInterrupt(D,&Lock);
    D->StopRetryPending=FALSE;
    Completion=D->StopStatus;
    if(Status==MtkUfsIoSuccess) {
      D->DmaQuarantined=FALSE; D->StopRequested=FALSE;
      D->StopPermanent=FALSE; D->StopMode=UfsStopNone; D->StopAttempts=0;
      D->LatchedInterrupts=0; D->IrqMaskUnverified=FALSE;
    } else {
      D->StopPermanent=TRUE; D->DmaQuarantined=TRUE;
      Completion=(UCHAR)((Completion&SRB_STATUS_AUTOSENSE_VALID)|SRB_STATUS_ERROR);
    }
    UfsCancelTimerLocked(D);
    for(I=0;I<MTK_UFS_MAX_TRANSFER_SLOTS;I++) {
      if(D->Running[I].Request) Aborted[Count++]=D->Running[I].Request;
      if(D->Waiting[I].Request) Aborted[Count++]=D->Waiting[I].Request;
      D->Running[I].Request=D->Waiting[I].Request=NULL;
    }
    D->BlockCount=D->WaitingCount=D->WaitingHead=D->BlocksBeforePending=0;
    D->PendingIsFlush=FALSE;
    if(D->StopCompletePending) {
      S=D->Pending; D->Pending=NULL; D->StopCompletePending=FALSE;
    }
    UfsUnlockInterrupt(D,&Lock);
    for(I=0;I<Count;I++) UfsComplete(D,Aborted[I],Completion,0);
    if(S) UfsComplete(D,S,Completion,0);
    return;
  }
  UfsLockInterrupt(D,&Lock);
  UfsUpdateTimerLocked(D);
  UfsUnlockInterrupt(D,&Lock);
}
static void UfsSubmitPending(UFS_DEVICE *D) {
  PSCSI_REQUEST_BLOCK S=D->Pending;
  MTK_UFS_IO_STATUS Status;
  if(!D->PendingCommand || D->BlocksBeforePending || D->StopRequested) return;
  if(!S) { UfsStop(D,SRB_STATUS_ERROR); return; }
  if(D->PendingDirect)
    Status=MtkUfsTransportScsiDirect(&D->Transport,D->PendingCdb,D->PendingCdbLength,D->PendingBytes,
                                     D->PendingWrite,D->PendingSegments,D->PendingSegmentCount);
  else if(D->PendingWrite)
    Status=MtkUfsTransportWriteScsi(&D->Transport,D->PendingCdb,D->PendingCdbLength,
                                    D->PendingBytes,UfsGptWriteData(D,S));
  else Status=MtkUfsTransportScsi(&D->Transport,D->PendingCdb,D->PendingCdbLength,D->PendingBytes);
  if(Status!=MtkUfsIoSuccess) { UfsNoteFault(D,Status); UfsStop(D,SRB_STATUS_ERROR); return; }
  D->PendingCommand=FALSE; D->Started=UfsNow(D);
}
/* StopHost on a detached host: what MtkUfsTransportPollStop does to an
 * attached one. Interrupts, both lists and HCE off with no doorbell left,
 * then both list bases cleared; every step is read back on the next poll. */
static MTK_UFS_IO_STATUS UfsStopDetachedHost(UFS_DEVICE *D) {
  static const USHORT Roots[]={0x24,0x60,0x80,0x58,0x78,0x34},Bases[]={0x50,0x54,0x70,0x74};
  BOOLEAN Live=FALSE,Based=FALSE;
  ULONG I,V;
  for(I=0;I<RTL_NUMBER_OF(Roots);I++) {
    V=UfsRead(D,Roots[I]);
    if(V==MAXULONG) return MtkUfsIoUnsafeDma;
    if(V) Live=TRUE;
  }
  if(Live) {
    /* IE off and IS acknowledged while HCE still runs: PRM Release gates the
     * clocks after this, and nothing may be left asserting the line. */
    UfsWrite(D,0x24,0); UfsFence(D);
    V=UfsRead(D,0x20);
    if(V==MAXULONG) return MtkUfsIoUnsafeDma;
    if(V) UfsWrite(D,0x20,V);
    UfsWrite(D,0x60,0); UfsWrite(D,0x80,0); UfsWrite(D,0x34,0); UfsFence(D);
    return MtkUfsIoPending;
  }
  for(I=0;I<RTL_NUMBER_OF(Bases);I++) {
    V=UfsRead(D,Bases[I]);
    if(V==MAXULONG) return MtkUfsIoUnsafeDma;
    if(V) Based=TRUE;
  }
  if(!Based) return MtkUfsIoSuccess;
  for(I=0;I<RTL_NUMBER_OF(Bases);I++) UfsWrite(D,Bases[I],0);
  UfsFence(D);
  return MtkUfsIoPending;
}
/* StopHost on the attached host, before the transport turns HCE off: IE off,
 * then every IS bit acknowledged (Linux ufshcd_intr acknowledges all of
 * them). PRM's PrepareStop is over, so its UIC status is stale now; PRM
 * Release gates the clocks after StopHost. */
static void UfsQuiesceForStop(UFS_DEVICE *D) {
  STOR_LOCK_HANDLE Lock;
  ULONG Is;
  UfsLockInterrupt(D,&Lock);
  UfsWrite(D,0x24,0); UfsFence(D);
  Is=UfsRead(D,0x20);
  if(Is && Is!=MAXULONG) {
    if(Is&MTK_UFS_ERROR_INTERRUPTS) UfsNote(D,0,Is);
    UfsWrite(D,0x20,Is); UfsFence(D);
  }
  UfsUnlockInterrupt(D,&Lock);
}
/* PrepareDevice, the device just powered down: the host goes to PRM
 * (PrepareStop: Hibernate8 entry and UniPro power-down) or to the
 * hibernation dump copy. Before DevicePrepared is published, while no PRM
 * call can run: IE off, so their link operations cannot raise this line or
 * race this driver for IS, and what is pending acknowledged. That is the
 * owned status (an error is judged here; a fatal one fails PrepareDevice)
 * and the UIC completion a late link DME_GET left (UfsReadLink), which PRM
 * would otherwise wait on as predating its own command. No UIC command may
 * still run (HCS.UCRDY). From then on IS is theirs until StopHost or a
 * RestartHost (UfsHostParked). */
static BOOLEAN UfsParkHost(UFS_DEVICE *D) {
  STOR_LOCK_HANDLE Lock;
  ULONG Is,Ie,Hcs,Ack;
  BOOLEAN Parked;
  UfsLockInterrupt(D,&Lock);
  UfsWrite(D,0x24,0); UfsFence(D);
  Ie=UfsRead(D,0x24); Is=UfsRead(D,0x20); Hcs=UfsRead(D,0x30);
  D->LastIe=Ie; D->LastIs=Is;
  Parked=(BOOLEAN)(!Ie && Is!=MAXULONG && Hcs!=MAXULONG && (Hcs&UFS_HCS_UCRDY) &&
                   !D->IrqMaskUnverified && !D->Transport.UicPending);
  if(Parked) {
    Ack=Is&(MTK_UFS_INTERRUPTS|UFS_IS_UCCS);
    if(Ack) { UfsWrite(D,0x20,Ack); UfsFence(D); }
    D->LatchedInterrupts|=Is&MTK_UFS_ERROR_INTERRUPTS;
    if(UfsLatchedErrorsFatal(D)) Parked=FALSE;
  }
  if(!Parked) UfsNote(D,Ie,Is);
  UfsUnlockInterrupt(D,&Lock);
  return Parked;
}
static void UfsPowerFinish(UFS_DEVICE *D,ULONG Result,ULONG State) {
  STOR_LOCK_HANDLE Lock;
  UfsLockInterrupt(D,&Lock);
  D->MiniPowerLastOperation=D->MiniPowerOperation;
  D->MiniPowerOperation=UfsPowerOpNone; D->MiniPowerActive=FALSE;
  D->MiniPowerPhase=UfsPowerPhaseIdle; D->MiniPowerResult=Result;
  D->MiniPowerState=State; D->MiniPowerOperationGeneration=D->MiniPowerGeneration;
  D->MiniPowerAdmissionClosed=(BOOLEAN)(State!=MtkUfsMiniPowerActive);
  if(State==MtkUfsMiniPowerDevicePrepared) D->MiniPowerFlags=MTK_UFS_POWER_DEVICE_DOWN_ACKED;
  else if(State==MtkUfsMiniPowerActive) D->MiniPowerFlags=0;
  if(State==MtkUfsMiniPowerFault) {
    D->Stage=UfsStopped; D->Restartable=FALSE; D->DmaQuarantined=TRUE;
  } else if(State==MtkUfsMiniPowerHostStopped) {
    /* IE, HCE and the lists read back off: nothing the ISR saw is pending. */
    D->Stage=UfsStopped; D->Restartable=FALSE; D->DmaQuarantined=FALSE;
    D->LatchedInterrupts=0; D->IrqMaskUnverified=FALSE;
  } else if(State==MtkUfsMiniPowerActive) {
    D->Stage=UfsReady; D->Restartable=FALSE; D->DmaQuarantined=FALSE;
  }
  UfsUnlockInterrupt(D,&Lock);
}
static void UfsPowerFail(UFS_DEVICE *D,ULONG Result) {
  BOOLEAN Stop=(BOOLEAN)D->Transport.Attached;
  UfsPowerFinish(D,Result,MtkUfsMiniPowerFault);
  if(Stop) UfsStop(D,Result==MtkUfsPowerTimeout?SRB_STATUS_TIMEOUT:SRB_STATUS_ERROR);
}
static BOOLEAN UfsPowerExpired(UFS_DEVICE *D) {
  if(!UfsTimedOut(D,D->MiniPowerStarted,UFS_POWER_TIMEOUT_100NS)) return FALSE;
  UfsPowerFail(D,MtkUfsPowerTimeout);
  return TRUE;
}
static BOOLEAN UfsPowerBeginScsi(UFS_DEVICE *D,MTK_UFS_IO_STATUS Status,UFS_POWER_PHASE Phase) {
  if(Status!=MtkUfsIoSuccess) { UfsPowerFail(D,MtkUfsPowerIoError); return FALSE; }
  if(D->MiniPowerPhase!=Phase) D->MiniPowerStarted=UfsNow(D);
  D->MiniPowerPhase=Phase; return TRUE;
}
static void UfsPowerService(UFS_DEVICE *D) {
  MTK_UFS_IO_RESULT Result;
  MTK_UFS_IO_STATUS Status;
  UCHAR Capacity[32];
  UCHAR ReadCapacityCdb[16]={0x9e,0x10,0,0,0,0,0,0,0,0,0,0,0,32};
  ULONGLONG Last;
  uint32_t Block;
  ULONG I;
  if(!D->MiniPowerActive) return;
  if(D->MiniPowerOperation==UfsPowerOpPrepareDevice) {
    if(D->MiniPowerPhase==UfsPowerPhaseWaitDrain) {
      if(UfsPowerExpired(D)) return;
      if(UfsIoPending(D)) return;
      if(!D->Transport.Attached || D->Transport.Active || D->Transport.UicPending ||
         D->Transport.Hibernate8CommandDone || D->DmaQuarantined) {
        UfsPowerFail(D,MtkUfsPowerWrongState); return;
      }
      if(UfsPowerBeginScsi(D,MtkUfsTransportReadAutoBkops(&D->Transport),UfsPowerPhaseReadBkops))
        return;
      return;
    }
    if(UfsPowerExpired(D)) return;
    Status=MtkUfsTransportPoll(&D->Transport,&Result);
    if(Status==MtkUfsIoPending) return;
    if(Status!=MtkUfsIoSuccess || Result.ScsiStatus!=0) {
      UfsPowerFail(D,MtkUfsPowerIoError); return;
    }
    if(D->MiniPowerPhase==UfsPowerPhaseReadBkops) {
      if(!Result.QueryFlagValid || Result.QueryFlagValue>1) {
        UfsPowerFail(D,MtkUfsPowerIoError); return;
      }
      if(Result.QueryFlagValue) {
        (void)UfsPowerBeginScsi(D,MtkUfsTransportDisableAutoBkops(&D->Transport),UfsPowerPhaseDisableBkops);
      } else {
        static const UCHAR FlushCdb[10]={0x35};
        (void)UfsPowerBeginScsi(D,MtkUfsTransportWriteScsi(&D->Transport,FlushCdb,sizeof(FlushCdb),0,NULL),UfsPowerPhaseFlush);
      }
      return;
    }
    if(D->MiniPowerPhase==UfsPowerPhaseDisableBkops) {
      if(Result.Transferred) { UfsPowerFail(D,MtkUfsPowerIoError); return; }
      (void)UfsPowerBeginScsi(D,MtkUfsTransportReadAutoBkops(&D->Transport),UfsPowerPhaseVerifyBkops);
      return;
    }
    if(D->MiniPowerPhase==UfsPowerPhaseVerifyBkops) {
      if(!Result.QueryFlagValid || Result.QueryFlagValue!=0) {
        UfsPowerFail(D,MtkUfsPowerIoError); return;
      }
      {
        static const UCHAR FlushCdb[10]={0x35};
        (void)UfsPowerBeginScsi(D,MtkUfsTransportWriteScsi(&D->Transport,FlushCdb,sizeof(FlushCdb),0,NULL),UfsPowerPhaseFlush);
      }
      return;
    }
    if(D->MiniPowerPhase==UfsPowerPhaseFlush) {
      if(Result.Transferred) { UfsPowerFail(D,MtkUfsPowerIoError); return; }
      (void)UfsPowerBeginScsi(D,MtkUfsTransportPowerDown(&D->Transport),UfsPowerPhasePowerDown);
      return;
    }
    if(D->MiniPowerPhase==UfsPowerPhasePowerDown) {
      if(Result.Transferred || !UfsParkHost(D)) { UfsPowerFail(D,MtkUfsPowerIoError); return; }
      UfsPowerFinish(D,MtkUfsPowerSuccess,MtkUfsMiniPowerDevicePrepared);
      return;
    }
    UfsPowerFail(D,MtkUfsPowerIoError); return;
  }
  if(D->MiniPowerOperation==UfsPowerOpStopHost) {
    if(D->MiniPowerPhase==UfsPowerPhaseStopDetached) {
      if(UfsPowerExpired(D)) return;
      Status=UfsStopDetachedHost(D);
      if(Status==MtkUfsIoSuccess) {
        UfsPowerFinish(D,MtkUfsPowerSuccess,MtkUfsMiniPowerHostStopped); return;
      }
      if(Status==MtkUfsIoPending && ++D->MiniPowerPolls<UFS_STOP_RETRY_MAX) return;
      D->DmaQuarantined=TRUE;
      UfsPowerFail(D,Status==MtkUfsIoPending?MtkUfsPowerTimeout:MtkUfsPowerIoError); return;
    }
    if(D->MiniPowerPhase==UfsPowerPhaseStopHost) {
      UfsQuiesceForStop(D);
      Status=MtkUfsTransportBeginStop(&D->Transport);
      if(Status==MtkUfsIoSuccess) {
        UfsPowerFinish(D,MtkUfsPowerSuccess,MtkUfsMiniPowerHostStopped); return;
      }
      if(Status==MtkUfsIoPending) { D->MiniPowerPhase=UfsPowerPhaseStopPoll; D->MiniPowerPolls=0; return; }
      UfsPowerFail(D,MtkUfsPowerIoError); return;
    }
    if(D->MiniPowerPhase==UfsPowerPhaseStopPoll) {
      Status=MtkUfsTransportPollStop(&D->Transport);
      if(Status==MtkUfsIoPending) {
        if(++D->MiniPowerPolls<UFS_STOP_RETRY_MAX) return;
        D->DmaQuarantined=TRUE; UfsPowerFail(D,MtkUfsPowerTimeout); return;
      }
      if(Status!=MtkUfsIoSuccess) {
        D->DmaQuarantined=TRUE; UfsPowerFail(D,MtkUfsPowerIoError); return;
      }
      UfsPowerFinish(D,MtkUfsPowerSuccess,MtkUfsMiniPowerHostStopped); return;
    }
    UfsPowerFail(D,MtkUfsPowerIoError); return;
  }
  if(D->MiniPowerOperation==UfsPowerOpRestartHost) {
    if(D->MiniPowerPhase==UfsPowerPhaseRestartNop && !D->Transport.Attached) {
      if(!UfsStartTransport(D,TRUE)) { UfsPowerFail(D,MtkUfsPowerIoError); return; }
      D->MiniPowerStarted=UfsNow(D); return;
    }
    if(UfsPowerExpired(D)) return;
    if(D->MiniPowerPhase==UfsPowerPhaseRestartLiveActive) {
      (void)UfsPowerBeginScsi(D,MtkUfsTransportPowerActive(&D->Transport),UfsPowerPhaseRestartActive);
      return;
    }
    Status=MtkUfsTransportPoll(&D->Transport,&Result);
    if(Status==MtkUfsIoPending) return;
    if(Status==MtkUfsIoSuccess && D->MiniPowerPhase==UfsPowerPhaseRestartCapacity &&
       D->CapacityAttempts<3 && UfsCapacityRetryable(&Result)) {
      D->CapacityAttempts++;
      (void)UfsPowerBeginScsi(D,MtkUfsTransportScsi(&D->Transport,ReadCapacityCdb,sizeof(ReadCapacityCdb),32),
                              UfsPowerPhaseRestartCapacity);
      return;
    }
    if(Status!=MtkUfsIoSuccess || Result.ScsiStatus!=0) {
      /* UNIT ATTENTION (06/29/00) right after the PRM reset: the command was
       * not executed and the UA clears on the next command, so drive the
       * restart sequence forward instead of failing into the DMA quarantine
       * and isolating the boot disk (audit 22). */
      if((D->MiniPowerPhase==UfsPowerPhaseRestartNop ||
          D->MiniPowerPhase==UfsPowerPhaseRestartLiveActive ||
          D->MiniPowerPhase==UfsPowerPhaseRestartActive) &&
         UfsCapacityRetryable(&Result)) {
        /* Advance exactly like the success path: the UA consumes this
         * command and the next one clears it. */
        (void)UfsPowerBeginScsi(D,MtkUfsTransportPowerActive(&D->Transport),
                                D->MiniPowerPhase==UfsPowerPhaseRestartActive
                                  ?UfsPowerPhaseRestartActive:UfsPowerPhaseRestartCapacity);
        return;
      }
      UfsPowerFail(D,MtkUfsPowerIoError); return;
    }
    if(D->MiniPowerPhase==UfsPowerPhaseRestartNop) {
      if(Result.Transferred) { UfsPowerFail(D,MtkUfsPowerIoError); return; }
      (void)UfsPowerBeginScsi(D,MtkUfsTransportPowerActive(&D->Transport),UfsPowerPhaseRestartActive);
      return;
    }
    if(D->MiniPowerPhase==UfsPowerPhaseRestartActive) {
      if(Result.Transferred) { UfsPowerFail(D,MtkUfsPowerIoError); return; }
      D->CapacityAttempts=1;
      (void)UfsPowerBeginScsi(D,MtkUfsTransportScsi(&D->Transport,ReadCapacityCdb,sizeof(ReadCapacityCdb),32),
                              UfsPowerPhaseRestartCapacity);
      return;
    }
    if(D->MiniPowerPhase==UfsPowerPhaseRestartCapacity) {
      for(I=0;I<sizeof(Capacity);I++) Capacity[I]=D->Dma[MTK_UFS_DATA_OFFSET+I];
      if(Result.Transferred!=sizeof(Capacity) ||
         MtkUfsDecodeReadCapacity16(Capacity,sizeof(Capacity),&Last,&Block)!=MtkUfsCoreSuccess ||
         Block!=MTK_UFS_BLOCK_BYTES || !MtkUfsCapacityMatches(Last,Block,MTK_UFS_USER_BYTES)) {
        UfsPowerFail(D,MtkUfsPowerIoError); return;
      }
      D->StopLinkDownSent=FALSE;
      UfsPowerFinish(D,MtkUfsPowerSuccess,MtkUfsMiniPowerActive); return;
    }
    UfsPowerFail(D,MtkUfsPowerIoError); return;
  }
  UfsPowerFail(D,MtkUfsPowerIoError);
}
static void UfsEnableInterruptsAndCheck(UFS_DEVICE *D) {
  STOR_LOCK_HANDLE Lock;
  ULONG Is,Ie;
  UfsLockInterrupt(D,&Lock);
  /* A parked host keeps IE off and leaves IS to PRM (UfsParkHost). */
  if(!D->StopRequested && !D->StopPermanent && D->Stage!=UfsStopped && D->Transport.Attached &&
     !UfsHostParked(D)) {
    if(UfsLatchedErrorsFatal(D) || D->IrqMaskUnverified) {
      UfsRequestStopLocked(D,SRB_STATUS_ERROR,UfsStopDisableHce);
    } else {
      UfsWrite(D,0x24,MTK_UFS_INTERRUPTS); UfsFence(D);
      Ie=UfsRead(D,0x24); Is=UfsRead(D,0x20);
      D->LastIe=Ie; D->LastIs=Is;
      if(Ie!=MTK_UFS_INTERRUPTS || Is==UINT32_MAX) {
        UfsRequestStopLocked(D,SRB_STATUS_ERROR,UfsStopDisableHce);
      } else if(Is&MTK_UFS_INTERRUPTS) {
        UfsWrite(D,0x24,0); UfsWrite(D,0x20,Is&MTK_UFS_INTERRUPTS); UfsFence(D);
        D->LatchedInterrupts|=Is&MTK_UFS_INTERRUPTS;
        ULONG After=UfsRead(D,0x20);
        D->IrqMaskUnverified=(BOOLEAN)(UfsRead(D,0x24)!=0 || After==MAXULONG ||
           (After&Is&MTK_UFS_ERROR_INTERRUPTS)!=0);
        UfsQueueDpcLocked(D,UFS_DPC_WORK_INTERRUPT);
      } else D->IrqMaskUnverified=FALSE;
    }
  }
  UfsUnlockInterrupt(D,&Lock);
}
static void UfsFinishDpc(UFS_DEVICE *D) {
  STOR_LOCK_HANDLE Lock;
  BOOLEAN Again;
  UfsEnableInterruptsAndCheck(D);
  /* StopAdapter can detach as soon as DpcRunning clears. Queue any
   * registry work before giving up the adapter, outside InterruptLock. */
  UfsRecordFlush(D);
  UfsLockInterrupt(D,&Lock);
  if(D->StopRequested && !D->StopPermanent && !D->Transport.StopInProgress)
    D->WorkFlags|=UFS_DPC_WORK_STOP;
  UfsUpdateTimerLocked(D);
  Again=(BOOLEAN)(D->WorkFlags && D->DpcInitialized && !D->DpcScheduled);
  if(Again && ++D->DpcChain>UFS_DPC_CHAIN_MAX) {
    /* The work stays in WorkFlags (and IE masked if it was an interrupt
     * status) for the timer, re-armed at its short interval. */
    Again=FALSE; D->DpcDeferred=TRUE;
    if(!D->DpcDeferrals++) UfsNote(D,D->WorkFlags,D->LastIs);
    UfsCancelTimerLocked(D); UfsUpdateTimerLocked(D);
  }
  D->DpcRunning=FALSE;
  if(Again) {
    D->DpcScheduled=TRUE;
    /* FALSE means this DPC object is already queued, not a queue failure. */
    (void)StorPortIssueDpc(D,&D->Dpc,NULL,NULL);
  }
  UfsUnlockInterrupt(D,&Lock);
}
VOID UfsDpc(PSTOR_DPC Dpc,PVOID Extension,PVOID SystemArgument1,PVOID SystemArgument2) {
  UFS_DEVICE *D=Extension;
  STOR_LOCK_HANDLE Lock;
  ULONG Work,Owned;
  BOOLEAN IrqFault;
  UNREFERENCED_PARAMETER(Dpc); UNREFERENCED_PARAMETER(SystemArgument1); UNREFERENCED_PARAMETER(SystemArgument2);
  if(!D || !D->Registers) return;
  UfsLockInterrupt(D,&Lock);
  D->DpcScheduled=FALSE; D->DpcRunning=TRUE; D->DpcDeferred=FALSE;
  Work=D->WorkFlags; D->WorkFlags=0;
  Owned=D->LatchedInterrupts; D->LatchedInterrupts=0;
  IrqFault=D->IrqMaskUnverified;
  D->TimerExpired=FALSE;
  UfsUnlockInterrupt(D,&Lock);
  if(D->StopRequested) {
    if(D->MiniPowerActive) UfsPowerFinish(D,MtkUfsPowerIoError,MtkUfsMiniPowerFault);
    UfsStopStep(D); UfsFinishDpc(D); return;
  }
  /* Linux ufshcd_check_errors on what the ISR acknowledged. The UIC error
   * code registers are read through the attached transport only. */
  if(IrqFault || (Owned&MTK_UFS_FATAL_INTERRUPTS) ||
     ((Owned&MTK_UFS_UIC_ERROR_INTERRUPT) && D->Transport.Attached &&
      MtkUfsTransportErrorsFatal(&D->Transport,Owned&MTK_UFS_ERROR_INTERRUPTS))) {
    UfsNote(D,IrqFault,Owned);
    if(D->MiniPowerActive) UfsPowerFinish(D,MtkUfsPowerIoError,MtkUfsMiniPowerFault);
    UfsStop(D,SRB_STATUS_ERROR); UfsStopStep(D); UfsFinishDpc(D); return;
  }
  if(Owned&MTK_UFS_UIC_ERROR_INTERRUPT)
    UfsNote(D,D->Transport.UicErrors,D->Transport.Uec[0]^D->Transport.Uec[1]);
  /* Status IE had enabled beyond this driver's set (UTP task management, a
   * UIC completion...): the ISR masked and acknowledged it; IE goes back to
   * MTK_UFS_INTERRUPTS when this DPC ends. */
  if(Owned&~MTK_UFS_INTERRUPTS) UfsNote(D,0,Owned);
  if(Work&UFS_DPC_WORK_RESTART) {
    D->RestartPending=FALSE;
    if(!UfsStartTransport(D,FALSE)) {
      if(D->StopRequested) UfsStopStep(D);
      else UfsNotifyLinkDownOnce(D);
      UfsFinishDpc(D); return;
    }
    D->StopLinkDownSent=FALSE;
    Work|=UFS_DPC_WORK_INTERRUPT;
  }
  if(Work&UFS_DPC_WORK_INITIALIZE) {
    if(!UfsStartTransport(D,FALSE)) {
      if(D->StopRequested) UfsStopStep(D);
      else UfsNotifyLinkDownOnce(D);
      UfsFinishDpc(D); return;
    }
    D->StopLinkDownSent=FALSE;
    Work|=UFS_DPC_WORK_INTERRUPT;
  }
  if(Work&UFS_DPC_WORK_START) UfsSubmitPending(D);
  if(D->StopRequested) {
    UfsStopStep(D); UfsFinishDpc(D); return;
  }
  if((Work&(UFS_DPC_WORK_INTERRUPT|UFS_DPC_WORK_TIMER|UFS_DPC_WORK_POWER)) &&
     (D->Transport.Active || D->Transport.StopInProgress || D->MiniPowerActive ||
      (D->PendingShutdown && D->ShutdownPhase==UfsShutdownHibernate8))) {
    /* Whether the interrupt or only the backup timer found the completion. */
    D->ServiceWork=(UCHAR)(Work&(UFS_DPC_WORK_INTERRUPT|UFS_DPC_WORK_TIMER));
    /* BlockCount may include requests waiting behind an active flush. */
    if(D->Transport.Active && !D->Transport.Exclusive) UfsServiceBlocks(D);
    else UfsService(D);
    D->ServiceWork=0;
    if(D->MiniPowerActive && !UfsIoPending(D) && !D->StopRequested) UfsPowerService(D);
  }
  if(D->BlockCount && !D->StopRequested) UfsSubmitBlocks(D);
  if(D->PendingCommand) UfsSubmitPending(D);
  if(D->StopRequested) UfsStopStep(D);
  UfsFinishDpc(D);
}
/* GSIV 169 is an exclusive level-triggered line (DSDT _CRS), driven while
 * IS & IE is nonzero. A FALSE return with the source still asserted is
 * delivered again at once, forever: a 0x133 with a random victim, a black
 * screen or a hang. Nothing else shares the line, so whenever the host can
 * be read, anything pending is silenced and the interrupt claimed, in every
 * state, ready or not:
 *  - transport attached and not parked: everything IE enables plus this
 *    driver's set (Linux ufshcd_intr) is acknowledged, IE masked and the DPC
 *    judges the status, unexpected bits included (UfsDpc); IE comes back
 *    with exactly MTK_UFS_INTERRUPTS;
 *  - before the attach, detached, or parked for PRM: IE masked only, which
 *    takes the line down. IS stays for its owner: the attach gate refuses a
 *    handoff with a fatal status, PRM judges its own UIC status. Only an IE
 *    that will not clear has the asserting status acknowledged as well.
 * FALSE only when IS & IE is clear (and, attached, no owned status), the
 * host reads as all ones, or PRM gated its clocks after StopHost. */
BOOLEAN UfsInterrupt(PVOID Extension) {
  UFS_DEVICE *D=Extension; ULONG Is,Ie,Pending;
  BOOLEAN Ours;
  /* The dump copy completes each request inside HwStartIo; IE stays 0. */
  if(!D || !D->Registers || D->DumpMode || !UfsHostReachable(D)) return FALSE;
  Is=UfsRead(D,0x20);
  if(Is==UINT32_MAX) return FALSE;
  Ie=UfsRead(D,0x24);
  if(Ie==UINT32_MAX) Ie=0;
  Ours=(BOOLEAN)(D->Transport.Attached && !UfsHostParked(D));
  Pending=Is&(Ie|(Ours?MTK_UFS_INTERRUPTS:0U));
  if(!Pending) return FALSE;
  D->LastIs=Is; D->LastIe=Ie;
  UfsWrite(D,0x24,0); UfsFence(D);
  if(!Ours) {
    if(UfsRead(D,0x24)) { UfsWrite(D,0x20,Pending); UfsFence(D); }
    return TRUE;
  }
  UfsWrite(D,0x20,Pending); UfsFence(D);
  Ie=UfsRead(D,0x24); Is=UfsRead(D,0x20);
  D->LastIe=Ie; D->LastIs=Is;
  /* With IE masked a second slot can legitimately assert UTRCS again
   * between the acknowledgement and this read. Poll the doorbell in DPC. */
  D->IrqMaskUnverified=(BOOLEAN)(Ie!=0 || Is==UINT32_MAX ||
                                (Is&Pending&~UFS_IS_TRANSFER_COMPLETE)!=0);
  D->LatchedInterrupts|=Pending;
  if(D->Stage!=UfsStopped && !D->StopRequested)
    UfsQueueDpcLocked(D,UFS_DPC_WORK_INTERRUPT);
  else if(D->StopRetryPending && !D->StopPermanent)
    UfsQueueDpcLocked(D,UFS_DPC_WORK_STOP);
  return TRUE;
}
static BOOLEAN UfsTimerLocked(PVOID Extension,PVOID Context) {
  UNREFERENCED_PARAMETER(Context);
  UFS_DEVICE *D=Extension;
  if(!D->TimerArmed) return TRUE;
  D->TimerArmed=FALSE; D->TimerExpired=TRUE;
  UfsQueueDpcLocked(D,UFS_DPC_WORK_TIMER);
  return TRUE;
}
VOID UfsTimer(PVOID Extension) {
  StorPortSynchronizeAccess(Extension,UfsTimerLocked,NULL);
}
/* Whether a block READ/WRITE can go straight to the caller's pages: not a
 * block the GPT view reads or rewrites (those use the data area, where the
 * driver may look at the data before completion), and pages the PRDT can
 * describe (MtkUfsTransportScsiDirect). The segments are copied for a
 * restart that resubmits the command. */
static BOOLEAN UfsDirect(UFS_DEVICE *D,const UCHAR *Cdb,ULONG CdbLength,ULONG Bytes,BOOLEAN Write,
                         PSTOR_SCATTER_GATHER_LIST List) {
  ULONGLONG Lba,Sum=0; ULONG Blocks,I;
  if(!List || !Bytes || !UfsBlockRange(Cdb,CdbLength,&Lba,&Blocks) ||
     (ULONGLONG)Blocks*MTK_UFS_BLOCK_BYTES!=Bytes ||
     !List->NumberOfElements || List->NumberOfElements>MTK_UFS_PRD_ENTRIES) return FALSE;
  if(Write?MtkGptViewWriteTouches(&D->Gpt,Lba,Blocks):MtkGptViewReadTouches(&D->Gpt,Lba,Blocks))
    return FALSE;
  for(I=0;I<List->NumberOfElements;I++) {
    ULONGLONG A=(ULONGLONG)List->List[I].PhysicalAddress.QuadPart; ULONG L=List->List[I].Length;
    if(!L || (A&3U) || (L&3U) || L>MTK_UFS_PRD_MAX_BYTES || A>=D->Transport.DmaLimit ||
       L>D->Transport.DmaLimit-A) return FALSE;
    Sum+=L;
  }
  if(Sum!=Bytes) return FALSE;
  for(I=0;I<List->NumberOfElements;I++) {
    D->PendingSegments[I].Address=(ULONGLONG)List->List[I].PhysicalAddress.QuadPart;
    D->PendingSegments[I].Bytes=List->List[I].Length;
  }
  D->PendingSegmentCount=List->NumberOfElements;
  return TRUE;
}
static BOOLEAN UfsStartLocked(PVOID Extension,PVOID Context) {
  UFS_START *Start=Context;
  PSCSI_REQUEST_BLOCK S=Start?Start->Request:NULL;
  UFS_DEVICE *D=Extension; ULONG N; ULONGLONG Timeout;
  BOOLEAN Write,Flush;
  ULONGLONG Lba;
  ULONG Blocks;
  UCHAR FlushCdb[10]={0x35};
  UCHAR ModeCdb[10]={0x5a},Command[16];
  const UCHAR *Cdb;
  ULONG CdbLength,Bytes;
  BOOLEAN ModeSense6=FALSE;
  if(!D || !S) return FALSE;
  Flush=(BOOLEAN)(S->Function==SRB_FUNCTION_FLUSH || S->Function==SRB_FUNCTION_SHUTDOWN);
  /* A function the miniport does not support is an INVALID_REQUEST in every
   * state (MSDN SCSI_REQUEST_BLOCK). Unit and target resets are such; once
   * they fail, Storport resets the bus (MSDN Multi-Tier Reset in Storport). */
  if(S->Function!=SRB_FUNCTION_EXECUTE_SCSI && S->Function!=SRB_FUNCTION_IO_CONTROL && !Flush) {
    UfsComplete(D,S,SRB_STATUS_INVALID_REQUEST,0); return TRUE;
  }
  if(S->Length<sizeof(*S) || S->PathId || S->TargetId || S->Lun) {
    UfsComplete(D,S,SRB_STATUS_NO_DEVICE,0); return TRUE;
  }
  if(S->Function==SRB_FUNCTION_IO_CONTROL) {
    UfsMiniportControlRequest(D,S); return TRUE;
  }
  if(D->Pending && (!D->PendingIsFlush || Flush)) {
    UfsComplete(D,S,SRB_STATUS_BUSY,0); return TRUE;
  }
  /* Storport can send a final FLUSH before ScsiStopAdapter. PrepareDevice
   * already completed SYNCHRONIZE CACHE and WLUN power-down with writes
   * closed. Only that completed sequence can satisfy this extra flush. */
  if(S->Function==SRB_FUNCTION_FLUSH && !S->DataTransferLength &&
     !(S->SrbFlags&(SRB_FLAGS_DATA_IN|SRB_FLAGS_DATA_OUT)) &&
     D->MiniPowerAdmissionClosed && !D->MiniPowerActive && !D->Transport.Active &&
     !D->StopRequested && !D->DmaQuarantined && D->MiniPowerResult==MtkUfsPowerSuccess &&
     D->MiniPowerFlags==MTK_UFS_POWER_DEVICE_DOWN_ACKED &&
     ((D->MiniPowerState==MtkUfsMiniPowerDevicePrepared && D->Stage==UfsReady &&
       D->MiniPowerLastOperation==UfsPowerOpPrepareDevice) ||
      (D->MiniPowerState==MtkUfsMiniPowerHostStopped && D->Stage==UfsStopped &&
       D->MiniPowerLastOperation==UfsPowerOpStopHost))) {
    S->ScsiStatus=0;
    UfsComplete(D,S,SRB_STATUS_SUCCESS,0); return TRUE;
  }
  if(D->Stage!=UfsReady) {
    if(D->Stage==UfsStopped) D->Record.NoDevice++; else D->Record.Busy++;
    UfsComplete(D,S,D->Stage==UfsStopped?SRB_STATUS_NO_DEVICE:SRB_STATUS_BUSY,0); return TRUE;
  }
  if(D->MiniPowerAdmissionClosed) {
    UfsComplete(D,S,SRB_STATUS_BUSY,0); return TRUE;
  }
  if((!Flush && (!S->CdbLength || S->CdbLength>16)) ||
     S->DataTransferLength>MTK_UFS_DATA_BYTES ||
     (S->DataTransferLength && !S->DataBuffer) || (Flush && S->DataTransferLength)) {
    UfsSense(D,S,5,0x24); return TRUE;
  }
  Cdb=Flush?FlushCdb:S->Cdb; CdbLength=Flush?10:S->CdbLength;
  Write=(BOOLEAN)MtkUfsTransportWriteCdb(Cdb,CdbLength,S->DataTransferLength);
  if(((S->SrbFlags&SRB_FLAGS_DATA_OUT) && (!Write || (S->SrbFlags&SRB_FLAGS_DATA_IN))) ||
     (S->DataTransferLength && !(S->SrbFlags&(Write?SRB_FLAGS_DATA_OUT:SRB_FLAGS_DATA_IN)))) {
    UfsSense(D,S,5,0x24); return TRUE;
  }
  Bytes=S->DataTransferLength;
  /* A flush does not change the GPT view. Later simple block requests
   * can be checked and queued, but cannot pass the outstanding flush. */
  if(D->Pending) {
    if(UfsBlockRange(Cdb,CdbLength,&Lba,&Blocks) &&
       (Write ? UfsGptWriteAllowed(D,S,Cdb,CdbLength,Bytes) :
                MtkUfsTransportReadCdb(Cdb,CdbLength,Bytes))) {
      Timeout=(ULONGLONG)S->TimeOutValue*10000000ULL;
      if(!Timeout || Timeout>UFS_MAX_TIMEOUT_100NS) Timeout=UFS_MAX_TIMEOUT_100NS;
      if(UfsQueueBlockLocked(D,S,Cdb,CdbLength,Bytes,Write,Timeout)) return TRUE;
    }
    UfsComplete(D,S,SRB_STATUS_BUSY,0); return TRUE;
  }
  if(!Flush && !Write) {
    RtlCopyMemory(Command,S->Cdb,sizeof(Command));
    Bytes=UfsAllocation(Command,CdbLength,Bytes); Cdb=Command;
  }
  /* Present one public LU; neither boot LUs nor RPMB are enumerated. */
  if(!Flush && S->Cdb[0]==0xa0) {
    const UCHAR *C=S->Cdb;
    if(S->CdbLength!=12 || C[1] || C[2] || C[3] || C[4] || C[5] || C[10] || C[11] ||
       Bytes<16) { UfsSense(D,S,5,0x24); return TRUE; }
    N=16;
    RtlZeroMemory(S->DataBuffer,N); ((PUCHAR)S->DataBuffer)[3]=8;
    S->ScsiStatus=0; UfsComplete(D,S,N==Bytes?SRB_STATUS_SUCCESS:SRB_STATUS_DATA_OVERRUN,N); return TRUE;
  }
  /* UFS implements MODE SENSE(10) only (Linux use_10_for_ms, set_dbd_for_ms):
   * send the 10-byte form with DBD and rebuild the 6-byte header on completion. */
  if(!Flush && !Write && S->Cdb[0]==0x1a && MtkUfsTransportReadCdb(Cdb,CdbLength,Bytes)) {
    Bytes=(Bytes<4?4:Bytes)+4;
    ModeCdb[1]=0x08; ModeCdb[2]=S->Cdb[2]; ModeCdb[7]=(UCHAR)(Bytes>>8); ModeCdb[8]=(UCHAR)Bytes;
    Cdb=ModeCdb; CdbLength=10; ModeSense6=TRUE;
  } else if(!Flush && !Write && S->Cdb[0]==0x5a && S->CdbLength==10) {
    /* scsi_mode_sense: cmd[1]=dbd&0x18 with dbd=8 for UFS, so DBD set and
     * LLBAA clear. The 11-29 device answered DBD=0 with 05/24/00. */
    RtlCopyMemory(ModeCdb,Cdb,10); ModeCdb[1]=0x08;
    Cdb=ModeCdb;
  }
  if(!Write && !MtkUfsTransportReadCdb(Cdb,CdbLength,Bytes)) { UfsSense(D,S,5,0x20); return TRUE; }
  /* GptView.h: a write losing or overwriting a firmware partition is
   * refused as write protected (DATA PROTECT, 27h). */
  if(Write && !UfsGptWriteAllowed(D,S,Cdb,CdbLength,Bytes)) { UfsSense(D,S,7,0x27); return TRUE; }
  Timeout=(ULONGLONG)S->TimeOutValue*10000000ULL;
  if(!Timeout || Timeout>UFS_MAX_TIMEOUT_100NS) Timeout=UFS_MAX_TIMEOUT_100NS;
  if(!Flush && UfsQueueBlockLocked(D,S,Cdb,CdbLength,Bytes,Write,Timeout)) return TRUE;
  S->SrbStatus=SRB_STATUS_PENDING; D->Pending=S;
  D->BlocksBeforePending=D->BlockCount; D->FlushRetries=0;
  D->PendingWrite=Write; D->PendingShutdown=(BOOLEAN)(S->Function==SRB_FUNCTION_SHUTDOWN);
  D->PendingIsFlush=(BOOLEAN)(!D->PendingShutdown && !Bytes &&
    ((CdbLength==10 && Cdb[0]==0x35) || (CdbLength==16 && Cdb[0]==0x91)));
  D->PendingModeSense6=ModeSense6;
  D->ShutdownPhase=D->PendingShutdown?UfsShutdownCache:UfsShutdownNone;
  D->PendingCdbLength=CdbLength; D->PendingBytes=Bytes;
  RtlZeroMemory(D->PendingCdb,sizeof(D->PendingCdb));
  RtlCopyMemory(D->PendingCdb,Cdb,CdbLength);
  D->PendingDirect=(BOOLEAN)(!Flush && !ModeSense6 &&
    UfsDirect(D,Cdb,CdbLength,Bytes,Write,Start->List));
  D->IoStart=UfsNow(D);
  D->PendingCommand=TRUE;
  D->Timeout=Timeout;
  D->Started=UfsNow(D); UfsQueueDpcLocked(D,UFS_DPC_WORK_START); return TRUE;
}
/* Dump copy (dumpstorport: crash dump and hibernation file writes).
 * dumpstorport runs at HIGH_LEVEL on one processor with the interrupt clock
 * stopped: it calls HwStartIo directly, then calls HwInterrupt and waits for
 * RequestComplete. Every request here completes before HwStartIo returns,
 * every wait is a counted stall loop, and no DPC, timer, performance
 * counter, lock, allocation or registry call is made. */

/* HwFindAdapter of the dump copy. dumpstorport also calls it when it loads
 * the dump stack, on the running system, so it reads no register and decides
 * nothing on controller state: it checks the live extension's name, the
 * register range and the DumpRegion storport allocated for the live
 * RequestedDumpBufferSize, and takes the live register mapping (dumpstorport
 * StorPortGetDeviceBase looks it up). Memory marking (DUMP_MODE_MARK_MEMORY)
 * and resume (DUMP_MODE_RESUME) are refused, and hibernation too while
 * UFS_DUMP_HIBERNATION is 0. crashdmp prepares a stack in those two modes
 * only for a resume that reads the rest of the image through the
 * hibernation dump stack, which storport offers (DUMP_EX_FLAG_RESUME_SUPPORT)
 * only for a miniport with STOR_FEATURE_DUMP_RESUME_CAPABLE. This one does
 * not set it, so the boot manager restores the whole image. */
static ULONG UfsDumpFind(UFS_DEVICE *D,PPORT_CONFIGURATION_INFORMATION Config) {
  const UFS_DEVICE *Live;
  PACCESS_RANGE Ranges;
  STOR_PHYSICAL_ADDRESS Address;
  ULONGLONG Physical;
  ULONG I,Offset;
  BOOLEAN Registers=FALSE;
  if(!Config || Config->Length<UFS_CONFIG_USED_BYTES) return SP_RETURN_BAD_CONFIG;
  if(Config->DumpMode!=DUMP_MODE_CRASH && (!UFS_DUMP_HIBERNATION || Config->DumpMode!=DUMP_MODE_HIBER))
    return SP_RETURN_NOT_FOUND;
  Live=Config->MiniportDumpData;
  if(!Live || Live==D || Live->DumpSignature!=UFS_DUMP_SIGNATURE || Live->DumpSelf!=Live ||
     Live->DumpBytes!=sizeof(UFS_DEVICE)) return SP_RETURN_NOT_FOUND;
  if(!Config->AccessRanges || !Config->NumberOfAccessRanges) return SP_RETURN_BAD_CONFIG;
  Ranges=*Config->AccessRanges;
  for(I=0;I<Config->NumberOfAccessRanges && I<2;I++)
    if(Ranges[I].RangeInMemory && (ULONGLONG)Ranges[I].RangeStart.QuadPart==UFS_MMIO &&
       Ranges[I].RangeLength>=UFS_MMIO_BYTES) Registers=TRUE;
  if(!Registers) return SP_RETURN_BAD_CONFIG;
  /* The same layout UfsFind makes of its common buffer: 1 KiB aligned for
   * the list bases, below the 36-bit CAP.64AS limit. */
  Physical=(ULONGLONG)Config->DumpRegion.PhysicalBase.QuadPart;
  Offset=(ULONG)((0-Physical)&1023U);
  if(!Config->DumpRegion.VirtualBase || Config->DumpRegion.Length<MTK_UFS_DMA_BYTES+Offset ||
     Physical>=0x1000000000ULL-Offset || MTK_UFS_DMA_BYTES>0x1000000000ULL-Physical-Offset ||
     ((ULONG_PTR)(Config->DumpRegion.VirtualBase+Offset)&7U)) return SP_RETURN_ERROR;
  RtlZeroMemory(D,UFS_DUMP_EXTENSION_BYTES);
  D->DumpMode=Config->DumpMode; D->DumpLive=Live;
  D->Dma=(volatile UCHAR *)Config->DumpRegion.VirtualBase+Offset; D->Physical=Physical+Offset;
  Address.QuadPart=UFS_MMIO;
  D->Registers=StorPortGetDeviceBase(D,Config->AdapterInterfaceType,Config->SystemIoBusNumber,Address,
                                     UFS_MMIO_BYTES,FALSE);
  if(!D->Registers) return SP_RETURN_ERROR;
  MtkGptViewInit(&D->Gpt,MTK_UFS_BLOCK_BYTES);
  UfsConfigure(Config,1);
  return SP_RETURN_FOUND;
}
/* Live state in which the host is enabled and clocked: the live extension
 * is never written; its last state stands still while the dump runs. */
static BOOLEAN UfsDumpLiveUsable(const UFS_DEVICE *L) {
  ULONG P;
  if(!L || L->DumpSignature!=UFS_DUMP_SIGNATURE || L->DumpSelf!=L || L->DumpBytes!=sizeof(UFS_DEVICE) ||
     !L->Registers || L->DmaQuarantined || L->StopPermanent || L->StopRequested) return FALSE;
  /* MtkUfsPower has PRM gate the reference clock and the leaf clocks only
   * after a StopHost; up to DevicePrepared (or once PRM restored the host
   * for a RestartHost) they are on. Hibernate8 entry by PRM PrepareStop
   * leaves them on too. */
  P=L->MiniPowerState;
  if(P!=0 && P!=MtkUfsMiniPowerActive && P!=MtkUfsMiniPowerDevicePreparing &&
     P!=MtkUfsMiniPowerDevicePrepared && P!=MtkUfsMiniPowerHostRestarting) return FALSE;
  if(L->Transport.Attached)
    return (BOOLEAN)(L->Stage!=UfsStopped && !L->Transport.Faulted && !L->Transport.StopInProgress &&
                     !L->Transport.UicPending && !L->Transport.Hibernate8CommandDone);
  /* Lists detached by an idle ScsiStopAdapter (HCE and link kept), or the
   * host PRM restored before a RestartHost attaches it again. */
  return (BOOLEAN)(L->Stage==UfsStopped && (L->Restartable || P==MtkUfsMiniPowerHostRestarting));
}
static BOOLEAN UfsDumpWaitBits(UFS_DEVICE *D,ULONG Offset,ULONG Mask,ULONG Want,ULONG Polls) {
  ULONG I,V;
  for(I=0;;I++) {
    V=UfsRead(D,Offset);
    if(V==MAXULONG) return FALSE;
    if((V&Mask)==Want) return TRUE;
    if(I>=Polls) return FALSE;
    UfsStall(D,UFS_DUMP_POLL_US);
  }
}
/* The T70 link probe (MtkUfsTransport.c SelectT70LinkProbe) without the
 * attached-list checks: the dump copy reads it before it attaches. */
static ULONG UfsDumpLink(UFS_DEVICE *D) {
  ULONG Raw=UfsRead(D,0x2240),Version;
  if(!Raw || Raw==MAXULONG) return MAXULONG;
  Version=(((Raw|0x01000000U)>>24)==1U)?((Raw&0x00FFFFFFU)|0x10000000U):Raw;
  if(((Version>>16)&0xFFU)>=0x36U) {
    UfsWrite(D,0x22C0,0x00820820U); UfsWrite(D,0x22D0,0U); UfsWrite(D,0x22D4,0x55555555U);
    UfsWrite(D,0x22D8,0xAAAAAAAAU); UfsWrite(D,0x22DC,MAXULONG);
  } else UfsWrite(D,0x22C0,0x20U);
  UfsFence(D);
  Raw=UfsRead(D,0x22C8);
  return Raw==MAXULONG?MAXULONG:Raw>>28;
}
/* One UIC command (Linux ufshcd_send_uic_cmd; for Hibernate8 exit
 * ufshcd_uic_pwr_ctrl, which waits for UHXS and then needs UPMCRS
 * PWR_LOCAL). UCRDY first; the status bits it uses are cleared after. */
static BOOLEAN UfsDumpUic(UFS_DEVICE *D,ULONG Command,ULONG Arg1,ULONG Arg3) {
  const ULONG Bits=UFS_IS_UCCS|UFS_IS_UPMS|UFS_IS_UHXS|UFS_IS_UHES;
  ULONG Done=Command==UFS_UIC_HIBERNATE_EXIT?UFS_IS_UHXS:UFS_IS_UCCS,Hcs;
  BOOLEAN Ok;
  if(!UfsDumpWaitBits(D,0x30,UFS_HCS_UCRDY,UFS_HCS_UCRDY,UFS_DUMP_POLLS_PER_SECOND/2)) return FALSE;
  UfsWrite(D,0x20,Bits); UfsFence(D);
  UfsWrite(D,0x94,Arg1); UfsWrite(D,0x98,0); UfsWrite(D,0x9C,Arg3); UfsFence(D);
  UfsWrite(D,0x90,Command); UfsFence(D);
  if(!UfsDumpWaitBits(D,0x20,Done,Done,UFS_DUMP_POLLS_PER_SECOND/2)) return FALSE;
  if(Command==UFS_UIC_HIBERNATE_EXIT) {
    Hcs=UfsRead(D,0x30);
    Ok=(BOOLEAN)(Hcs!=MAXULONG && ((Hcs>>8)&7U)==1U);
  } else Ok=(BOOLEAN)!(UfsRead(D,0x98)&0xFFU);
  UfsWrite(D,0x20,Bits); UfsFence(D);
  return Ok;
}
/* Polls a submitted command: Pending once Polls have passed. */
static MTK_UFS_IO_STATUS UfsDumpWait(UFS_DEVICE *D,MTK_UFS_IO_STATUS Submitted,ULONG Polls,
                                     MTK_UFS_IO_RESULT *Result) {
  MTK_UFS_IO_STATUS Status;
  ULONG I;
  RtlZeroMemory(Result,sizeof(*Result));
  if(Submitted!=MtkUfsIoSuccess) return Submitted==MtkUfsIoInvalid?MtkUfsIoInvalid:MtkUfsIoError;
  for(I=0;;I++) {
    Status=MtkUfsTransportPoll(&D->Transport,Result);
    if(Status!=MtkUfsIoPending) return Status;
    if(I>=Polls) return MtkUfsIoPending;
    UfsStall(D,UFS_DUMP_POLL_US);
  }
}
static ULONG UfsDumpPolls(ULONG Seconds) {
  if(!Seconds) Seconds=UFS_DUMP_DEFAULT_SECONDS;
  if(Seconds>UFS_DUMP_MAX_SECONDS) Seconds=UFS_DUMP_MAX_SECONDS;
  return Seconds*UFS_DUMP_POLLS_PER_SECOND;
}
/* START STOP UNIT to the device WLUN: active (PowerActive) or powered down.
 * A UNIT ATTENTION after the power mode change is retried (Linux
 * ufshcd_set_dev_pwr_mode). */
static BOOLEAN UfsDumpDevicePower(UFS_DEVICE *D,BOOLEAN Active) {
  MTK_UFS_IO_RESULT Result;
  MTK_UFS_IO_STATUS Status=MtkUfsIoError;
  ULONG Try;
  for(Try=0;Try<3;Try++) {
    Status=UfsDumpWait(D,Active?MtkUfsTransportPowerActive(&D->Transport):MtkUfsTransportPowerDown(&D->Transport),
                       UfsDumpPolls(UFS_DUMP_DEFAULT_SECONDS),&Result);
    if(Status==MtkUfsIoSuccess && !Result.ScsiStatus) { D->DumpPoweredDown=(BOOLEAN)!Active; return TRUE; }
    if(Status!=MtkUfsIoSuccess && Status!=MtkUfsIoCommandError) break;
  }
  if(Status!=MtkUfsIoSuccess && Status!=MtkUfsIoCommandError) D->DumpReady=FALSE;
  return FALSE;
}
/* Takes the host over from the live driver, at most UFS_DUMP_RECOVERIES
 * times: HwInitialize, and again from HwStartIo after a time-out or a host
 * fault (dumpstorport skips HwInitialize when it prepares the adapter a
 * second time). */
static BOOLEAN UfsDumpRecover(UFS_DEVICE *D) {
  MTK_UFS_TRANSPORT_IO Io={D,UfsRead,UfsWrite,UfsFence,UfsStall};
  static const UCHAR Rc16[16]={0x9e,0x10,0,0,0,0,0,0,0,0,0,0,0,32};
  const ULONG HalfSecond=UFS_DUMP_POLLS_PER_SECOND/2;
  MTK_UFS_IO_RESULT Result;
  MTK_UFS_IO_STATUS Status;
  UCHAR Capacity[32];
  uint64_t Last;
  uint32_t Block;
  ULONG Try,Link,Is;
  D->DumpReady=FALSE;
  if(D->DumpRefused || D->DumpRecoveries>=UFS_DUMP_RECOVERIES) return FALSE;
  D->DumpRecoveries++;
  /* No register access unless the live state says the host is clocked. */
  if(!D->Registers || !D->Dma || !UfsDumpLiveUsable(D->DumpLive)) { D->DumpRefused=TRUE; return FALSE; }
  if(UfsRead(D,0x00)==MAXULONG || UfsRead(D,0x30)==MAXULONG || UfsRead(D,0x34)!=1U) {
    D->DumpRefused=TRUE; return FALSE;
  }
  RtlCopyMemory(&D->Gpt,&D->DumpLive->Gpt,sizeof(D->Gpt));
  UfsWrite(D,0x24,0); UfsFence(D);
  if(UfsRead(D,0x24)) return FALSE;
  /* A command the live driver left in flight finishes, or is cleared
   * (UTRLCLR/UTMRLCLR: a 0 bit clears its slot). */
  if(!UfsDumpWaitBits(D,0x58,MAXULONG,0,HalfSecond) || !UfsDumpWaitBits(D,0x78,MAXULONG,0,HalfSecond)) {
    UfsWrite(D,0x5C,0); UfsWrite(D,0x7C,0); UfsFence(D);
    if(!UfsDumpWaitBits(D,0x58,MAXULONG,0,HalfSecond) || !UfsDumpWaitBits(D,0x78,MAXULONG,0,HalfSecond))
      return FALSE;
  }
  /* And a UIC command (the live SHUTDOWN Hibernate8 entry). */
  if(!UfsDumpWaitBits(D,0x30,UFS_HCS_UCRDY,UFS_HCS_UCRDY,HalfSecond)) return FALSE;
  UfsWrite(D,0x60,0); UfsWrite(D,0x80,0); UfsFence(D);
  if(UfsRead(D,0x60) || UfsRead(D,0x80)) return FALSE;
  UfsWrite(D,0x50,0); UfsWrite(D,0x54,0); UfsWrite(D,0x70,0); UfsWrite(D,0x74,0);
  if(UfsRead(D,0x18)) UfsWrite(D,0x18,0);
  UfsFence(D);
  if(UfsRead(D,0x50) || UfsRead(D,0x54) || UfsRead(D,0x70) || UfsRead(D,0x74) || UfsRead(D,0x18))
    return FALSE;
  Is=UfsRead(D,0x20);
  if(Is==MAXULONG) return FALSE;
  UfsWrite(D,0x20,Is); UfsFence(D);
  /* PRM PrepareStop leaves the link in Hibernate8 with UniPro powered down
   * (VS_UNIPROPOWERDOWNCONTROL 1): power it up and exit, as Linux
   * ufs_mtk_link_set_hpm, then wait for the link (its 100 ms). */
  Link=UfsDumpLink(D);
  if(Link==UFS_LINK_HIBERNATE8) {
    if(!UfsDumpUic(D,UFS_UIC_DME_SET,(ULONG)UFS_DME_POWERDOWN<<16,0) ||
       !UfsDumpUic(D,UFS_UIC_HIBERNATE_EXIT,0,0)) return FALSE;
    for(Try=0;(Link=UfsDumpLink(D))!=UFS_LINK_UP && Try<UFS_DUMP_POLLS_PER_SECOND/10;Try++)
      UfsStall(D,UFS_DUMP_POLL_US);
  }
  if(Link!=UFS_LINK_UP) return FALSE;
  RtlZeroMemory(&D->Transport,sizeof(D->Transport));
  if(MtkUfsTransportAttach(&D->Transport,&Io,D->Dma,MTK_UFS_DMA_BYTES,D->Physical)!=MtkUfsIoSuccess)
    return FALSE;
  for(Try=0;;Try++) {
    Status=UfsDumpWait(D,MtkUfsTransportNop(&D->Transport),HalfSecond,&Result);
    if(Status==MtkUfsIoSuccess) break;
    if(Status!=MtkUfsIoCommandError || Try>=2) return FALSE;
  }
  /* The device may have been powered down by the live PrepareDevice or a
   * SHUTDOWN; ACTIVE also answers the power-on UNIT ATTENTION. */
  if(!UfsDumpDevicePower(D,TRUE)) return FALSE;
  /* LU2 is the disk the dump was set up for: same exact capacity gate as
   * the live driver. */
  for(Try=0;;Try++) {
    Status=UfsDumpWait(D,MtkUfsTransportScsi(&D->Transport,Rc16,16,32),UFS_DUMP_POLLS_PER_SECOND,&Result);
    if(Status!=MtkUfsIoSuccess) return FALSE;
    if(!UfsCapacityRetryable(&Result) || Try>=2) break;
  }
  if(Result.ScsiStatus || Result.Transferred!=32) return FALSE;
  UfsCopyOut(Capacity,D->Dma+MTK_UFS_DATA_OFFSET,sizeof(Capacity));
  if(MtkUfsDecodeReadCapacity16(Capacity,sizeof(Capacity),&Last,&Block)!=MtkUfsCoreSuccess ||
     Block!=MTK_UFS_BLOCK_BYTES || !MtkUfsCapacityMatches(Last,Block,MTK_UFS_USER_BYTES)) {
    D->DumpRefused=TRUE; return FALSE;
  }
  D->Stage=UfsReady; D->DumpReady=TRUE;
  return TRUE;
}
/* Fixed-format sense of the last CHECK CONDITION, for the REQUEST SENSE
 * dumpstorport sends after it (its requests carry no sense buffer). */
static void UfsDumpKeepSense(UFS_DEVICE *D,const UCHAR *Sense,ULONG Length) {
  if(Length>sizeof(D->DumpSense)) Length=sizeof(D->DumpSense);
  RtlZeroMemory(D->DumpSense,sizeof(D->DumpSense));
  RtlCopyMemory(D->DumpSense,Sense,Length); D->DumpSenseLength=(UCHAR)Length;
}
static void UfsDumpSense(UFS_DEVICE *D,PSCSI_REQUEST_BLOCK S,UCHAR Key,UCHAR Asc) {
  UCHAR Sense[18]={0x70,0,0,0,0,0,0,10};
  Sense[2]=Key; Sense[12]=Asc;
  UfsDumpKeepSense(D,Sense,sizeof(Sense));
  UfsSense(D,S,Key,Asc);
}
static void UfsDumpDone(UFS_DEVICE *D,PSCSI_REQUEST_BLOCK S,ULONG Transferred,ULONG Bytes) {
  S->ScsiStatus=0;
  UfsComplete(D,S,Transferred==Bytes?SRB_STATUS_SUCCESS:SRB_STATUS_DATA_OVERRUN,Transferred);
}
/* The first dump write may precede recovery and its GPT snapshot. Check
 * the live adapter's policy in that case, before touching the controller. */
static BOOLEAN UfsDumpWriteAllowed(UFS_DEVICE *D,ULONGLONG Lba,ULONG Blocks) {
  const ULONGLONG Max=MTK_UFS_USER_BYTES/MTK_UFS_BLOCK_BYTES;
  const MTK_GPT_VIEW *View=D->DumpReady?&D->Gpt:&D->DumpLive->Gpt;
  ULONGLONG Last; ULONG K;
  if(!Blocks) return TRUE;
  if(!View->Writable || !View->PrimaryKnown || Lba<2 || Lba>=Max || Blocks>Max-Lba) return FALSE;
  Last=Lba+Blocks-1;
  if(Last>=Max-1 || MtkGptViewWriteTouches(View,Lba,Blocks)) return FALSE;
  for(K=0;K<View->KeptCount && K<MTK_GPT_MAX_KEPT;K++)
    if(Lba<=View->Kept[K].Last && Last>=View->Kept[K].First) return FALSE;
  return TRUE;
}
typedef enum { UfsDumpScsi, UfsDumpFlush, UfsDumpStart, UfsDumpStop } UFS_DUMP_OP;
static BOOLEAN UfsDumpStartIo(UFS_DEVICE *D,PSCSI_REQUEST_BLOCK S) {
  static const UCHAR Flush[10]={0x35};
  MTK_UFS_IO_RESULT Result;
  MTK_UFS_IO_STATUS Status;
  UFS_DUMP_OP Op=UfsDumpScsi;
  UCHAR Command[16];
  const UCHAR *Cdb=Command;
  ULONG CdbLength=S->CdbLength,Bytes=S->DataTransferLength,N,Blocks=0;
  ULONGLONG Lba=0;
  BOOLEAN Write=FALSE,Block=FALSE;
  if(S->Length<sizeof(*S) || S->PathId || S->TargetId || S->Lun) {
    UfsComplete(D,S,SRB_STATUS_NO_DEVICE,0); return TRUE;
  }
  if(S->Function==SRB_FUNCTION_FLUSH) Op=UfsDumpFlush;
  else if(S->Function==SRB_FUNCTION_SHUTDOWN) Op=UfsDumpStop;
  else if(S->Function!=SRB_FUNCTION_EXECUTE_SCSI) { UfsComplete(D,S,SRB_STATUS_INVALID_REQUEST,0); return TRUE; }
  /* dumpstorport ControlCleanup turns the SRB of the last transfer into its
   * SHUTDOWN and leaves that transfer's length and buffer in it. */
  if(Op!=UfsDumpScsi) Bytes=0;
  if(Bytes>MTK_UFS_DATA_BYTES || (Bytes && !S->DataBuffer) ||
     (Op==UfsDumpScsi && (!CdbLength || CdbLength>16))) {
    UfsDumpSense(D,S,5,0x24); return TRUE;
  }
  RtlCopyMemory(Command,S->Cdb,sizeof(Command));
  if(Op==UfsDumpScsi) Bytes=UfsAllocation(Command,CdbLength,Bytes);
  if(Op==UfsDumpScsi && Cdb[0]==0x03) {
    /* REQUEST SENSE: the kept sense once, then NO SENSE. */
    UCHAR None[18]={0x70,0,0,0,0,0,0,10};
    const UCHAR *Source=D->DumpSenseLength?D->DumpSense:None;
    ULONG Length=D->DumpSenseLength?D->DumpSenseLength:sizeof(None);
    if(CdbLength!=6 || (S->SrbFlags&SRB_FLAGS_DATA_OUT) || (Bytes && !(S->SrbFlags&SRB_FLAGS_DATA_IN))) {
      UfsDumpSense(D,S,5,0x24); return TRUE;
    }
    N=Bytes<Length?Bytes:Length;
    if(N) RtlCopyMemory(S->DataBuffer,Source,N);
    D->DumpSenseLength=0;
    UfsDumpDone(D,S,N,Bytes); return TRUE;
  }
  if(Op==UfsDumpScsi && Cdb[0]==0x1b) {
    /* START STOP UNIT to the disk: START or stop, nothing else. */
    if(CdbLength!=6 || Bytes || (Cdb[1]&~1U) || Cdb[2] || Cdb[3] || (Cdb[4]&~1U) || Cdb[5]) {
      UfsDumpSense(D,S,5,0x24); return TRUE;
    }
    Op=(Cdb[4]&1U)?UfsDumpStart:UfsDumpStop;
  }
  if(Op==UfsDumpScsi) {
    Write=(BOOLEAN)MtkUfsTransportWriteCdb(Cdb,CdbLength,Bytes);
    if(((S->SrbFlags&SRB_FLAGS_DATA_OUT) && (!Write || (S->SrbFlags&SRB_FLAGS_DATA_IN))) ||
       (Bytes && !(S->SrbFlags&(Write?SRB_FLAGS_DATA_OUT:SRB_FLAGS_DATA_IN)))) {
      UfsDumpSense(D,S,5,0x24); return TRUE;
    }
    /* MODE SENSE needs the live 6/10 rework and UNMAP has no use here. */
    if(Cdb[0]==0x1a || Cdb[0]==0x5a || Cdb[0]==0x42 ||
       (!Write && !MtkUfsTransportReadCdb(Cdb,CdbLength,Bytes))) {
      UfsDumpSense(D,S,5,0x20); return TRUE;
    }
    Block=UfsBlockRange(Cdb,CdbLength,&Lba,&Blocks);
    if(Write && Block && !UfsDumpWriteAllowed(D,Lba,Blocks)) { UfsDumpSense(D,S,7,0x27); return TRUE; }
  }
  if(!D->DumpReady && !UfsDumpRecover(D)) { UfsComplete(D,S,SRB_STATUS_NO_DEVICE,0); return TRUE; }
  if(Op==UfsDumpStop && D->DumpPoweredDown) { UfsDumpDone(D,S,0,Bytes); return TRUE; }
  if(D->DumpPoweredDown && !UfsDumpDevicePower(D,TRUE)) {
    UfsComplete(D,S,SRB_STATUS_ERROR,0); return TRUE;
  }
  if(Op==UfsDumpStart) { UfsDumpDone(D,S,0,Bytes); return TRUE; }
  if(Op!=UfsDumpScsi) { Cdb=Flush; CdbLength=sizeof(Flush); Write=TRUE; }
  Status=UfsDumpWait(D,Write?MtkUfsTransportWriteScsi(&D->Transport,Cdb,CdbLength,Bytes,Bytes?S->DataBuffer:NULL):
                             MtkUfsTransportScsi(&D->Transport,Cdb,CdbLength,Bytes),
                     UfsDumpPolls(S->TimeOutValue),&Result);
  if(Status==MtkUfsIoPending) {
    /* Still in flight: the next request takes the host over again. */
    D->DumpReady=FALSE; UfsComplete(D,S,SRB_STATUS_TIMEOUT,0); return TRUE;
  }
  if(Status==MtkUfsIoInvalid) { UfsDumpSense(D,S,5,0x24); return TRUE; }
  if(Status!=MtkUfsIoSuccess) {
    if(Status!=MtkUfsIoCommandError) D->DumpReady=FALSE;
    UfsComplete(D,S,SRB_STATUS_ERROR,0); return TRUE;
  }
  if(Result.ScsiStatus) {
    UCHAR SrbStatus=SRB_STATUS_ERROR;
    UfsDumpKeepSense(D,Result.Sense,Result.SenseLength);
    N=Result.SenseLength<S->SenseInfoBufferLength?Result.SenseLength:S->SenseInfoBufferLength;
    if(N && S->SenseInfoBuffer) {
      RtlCopyMemory(S->SenseInfoBuffer,Result.Sense,N); S->SenseInfoBufferLength=(UCHAR)N;
      SrbStatus|=SRB_STATUS_AUTOSENSE_VALID;
    }
    S->ScsiStatus=Result.ScsiStatus; UfsComplete(D,S,SrbStatus,0); return TRUE;
  }
  if(Result.Transferred>Bytes) { D->DumpReady=FALSE; UfsComplete(D,S,SRB_STATUS_ERROR,0); return TRUE; }
  if(Op==UfsDumpStop && !UfsDumpDevicePower(D,FALSE)) { UfsComplete(D,S,SRB_STATUS_ERROR,0); return TRUE; }
  if(!Write && Result.Transferred) {
    UfsCopyOut(S->DataBuffer,D->Dma+MTK_UFS_DATA_OFFSET,Result.Transferred);
    if(Block) {
      if(Blocks>Result.Transferred/MTK_UFS_BLOCK_BYTES) Blocks=Result.Transferred/MTK_UFS_BLOCK_BYTES;
      (VOID)MtkGptViewRead(&D->Gpt,Lba,Blocks,S->DataBuffer);
    }
  }
  UfsDumpDone(D,S,Result.Transferred,Bytes); return TRUE;
}
/* Block READ/WRITE straight to the caller's pages (UfsDirect) stays out of
 * the driver until its device failure is explained: on the 12-05 tablet run
 * both direct reads completed without error, yet the data never reached the
 * caller (the disk read as blank, "Disk ID 00000000", no partitions), and
 * the same path writes. Every transfer goes through the driver's data area,
 * as before 0.3.3.0. Storport uses DmaAddressWidth only with
 * STOR_ADAPTER_DMA_V3_PREFERRED and STOR_ADAPTER_DMA_ADDRESS_WIDTH_SPECIFIED
 * in FeatureSupport (RaidInitializeDma). Without them the HAL bounces every
 * page above 4 GB (HalpDmaAllocateChildAdapterV2); DataBuffer then maps the
 * bounce pages (RaidXrbSetDataBufferAddress), so the copy still arrives.
 * DriverTest.c sets this to 1 to keep testing the direct path. */
#ifndef UFS_DIRECT_TRANSFERS
#define UFS_DIRECT_TRANSFERS 0
#endif
/* Storport's power SRB is a notification. The retained Stop/Restart path
 * or the filter's completed private operations own the actual transition. */
static UCHAR UfsPowerSrbStatus(const UFS_DEVICE *D,const SCSI_POWER_REQUEST_BLOCK *S) {
  BOOLEAN D0,Ready,Retained;
  if(S->Length!=sizeof(*S) ||
     (S->SrbPowerFlags&~SRB_POWER_FLAGS_ADAPTER_REQUEST) ||
     (S->DevicePowerState!=StorPowerDeviceD0 && S->DevicePowerState!=StorPowerDeviceD3))
    return SRB_STATUS_INVALID_REQUEST;
  if(!(S->SrbPowerFlags&SRB_POWER_FLAGS_ADAPTER_REQUEST) && (S->PathId || S->TargetId || S->Lun))
    return SRB_STATUS_NO_DEVICE;
  if(!D->Registers || !D->Dma || D->StopRequested || D->StopPermanent ||
     D->DmaQuarantined || D->IrqMaskUnverified) return SRB_STATUS_ERROR;
  if(D->MiniPowerActive || UfsIoPending(D) || D->Transport.Active || D->Transport.UicPending ||
     D->Transport.Hibernate8CommandDone || D->Transport.StopInProgress) return SRB_STATUS_BUSY;

  D0=(BOOLEAN)(S->DevicePowerState==StorPowerDeviceD0);
  Ready=(BOOLEAN)(D->Stage==UfsReady && D->Transport.Attached && !D->Transport.Faulted);
  Retained=(BOOLEAN)(D->Stage==UfsStopped && D->Restartable && !D->Transport.Attached &&
                     !D->Transport.Faulted);
  if(!D->MiniPowerAdmissionClosed) {
    /* This includes a filter which forwarded D3 after a read-only preflight
     * refusal. Storport can keep the link live and detach the idle lists. */
    if(!D->MiniPowerState) return SRB_STATUS_BUSY;
    if(D->MiniPowerState!=MtkUfsMiniPowerActive || D->MiniPowerFlags) return SRB_STATUS_ERROR;
    if(D0 && D->Stage==UfsStarting && D->RestartPending &&
       !D->Transport.Attached && !D->Transport.Faulted) return SRB_STATUS_SUCCESS;
    if(!Ready && !Retained) return SRB_STATUS_ERROR;
    if(!D0 && Ready && (D->DpcRunning || D->DpcScheduled || D->WorkFlags)) return SRB_STATUS_BUSY;
    return SRB_STATUS_SUCCESS;
  }

  if(D->MiniPowerResult!=MtkUfsPowerSuccess || D->MiniPowerOperation!=UfsPowerOpNone ||
     !D->MiniPowerGeneration || D->MiniPowerOperationGeneration!=D->MiniPowerGeneration ||
     D->MiniPowerFlags!=MTK_UFS_POWER_DEVICE_DOWN_ACKED) return SRB_STATUS_ERROR;
  /* StopHost retires HCE and the DMA lists. An explicit S4 needs the retained
   * host for dump I/O. D0 leaves I/O closed until the filter's RestartHost. */
  if(D->MiniPowerState==MtkUfsMiniPowerHostStopped && D->MiniPowerLastOperation==UfsPowerOpStopHost &&
     D->Stage==UfsStopped && !D->Transport.Attached && !D->Restartable)
    return (D0 || S->PowerAction!=StorPowerActionHibernate)?SRB_STATUS_SUCCESS:SRB_STATUS_ERROR;

  if(D->MiniPowerState!=MtkUfsMiniPowerDevicePrepared ||
     D->MiniPowerLastOperation!=UfsPowerOpPrepareDevice || (!Ready && !Retained))
    return SRB_STATUS_ERROR;
  /* DevicePrepared without StopHost is the filter's retained S4 path.
   * Storport may omit the system action on a device power notification. */
  if(D0) return SRB_STATUS_SUCCESS;
  if(S->PowerAction!=StorPowerActionHibernate && S->PowerAction!=StorPowerActionNone)
    return SRB_STATUS_ERROR;
  if(Ready && (D->DpcRunning || D->DpcScheduled || D->WorkFlags)) return SRB_STATUS_BUSY;
  return SRB_STATUS_SUCCESS;
}

static BOOLEAN UfsCompletePowerSrbLocked(PVOID Extension,PVOID Context) {
  UFS_DEVICE *D=Extension;
  PSCSI_POWER_REQUEST_BLOCK S=Context;
  S->SrbStatus=UfsPowerSrbStatus(D,S);
  StorPortNotification(RequestComplete,D,(PSCSI_REQUEST_BLOCK)S);
  return TRUE;
}

BOOLEAN UfsBuildIo(PVOID Extension,PSCSI_REQUEST_BLOCK S) {
  if(!S || S->Function!=SRB_FUNCTION_POWER) return TRUE;
  /* Complete at first delivery so a paused queue cannot defer the SRB to
   * StartIo. Synchronize with Stop/Restart and private power operations. */
  (void)UfsStartIo(Extension,S);
  return FALSE;
}

BOOLEAN UfsStartIo(PVOID Extension,PSCSI_REQUEST_BLOCK S) {
  UFS_DEVICE *D=Extension;
  UFS_START Start;
  if(D && S && S->Function==SRB_FUNCTION_POWER) {
    if(!D->DumpMode && StorPortSynchronizeAccess(D,UfsCompletePowerSrbLocked,S)) return TRUE;
    S->SrbStatus=D->DumpMode?SRB_STATUS_INVALID_REQUEST:SRB_STATUS_ERROR;
    StorPortNotification(RequestComplete,D,S);
    return TRUE;
  }
  if(Extension && S && ((UFS_DEVICE *)Extension)->DumpMode) return UfsDumpStartIo(Extension,S);
  Start.Request=S; Start.List=NULL;
  if(!UFS_DIRECT_TRANSFERS) return StorPortSynchronizeAccess(Extension,UfsStartLocked,&Start);
  /* Storport built the request's scatter/gather list (NeedPhysicalAddresses,
   * ScatterGather) through the adapter's DMA object, which owns bouncing and,
   * the host being non-coherent (_CCA 0), cache maintenance before the
   * transfer and when the list is put back after completion. */
  if(Extension && S && S->Function==SRB_FUNCTION_EXECUTE_SCSI && S->DataTransferLength && S->DataBuffer)
    Start.List=StorPortGetScatterGatherList(Extension,S);
  return StorPortSynchronizeAccess(Extension,UfsStartLocked,&Start);
}
static BOOLEAN UfsResetLocked(PVOID Extension,PVOID Context) {
  ULONG PathId=(ULONG)(ULONG_PTR)Context;
  UFS_DEVICE *D=Extension;
  if(D) UfsNote(D,PathId,D->MiniPowerActive);
  /* Powered down (D3) nothing is outstanding, and the host is PRM's
   * (UfsHostParked) or has no clock. */
  if(!D || PathId || D->MiniPowerActive || UfsHostParked(D) || !UfsHostReachable(D)) return FALSE;
  UfsRequestStopLocked(D,SRB_STATUS_BUS_RESET,UfsStopDisableHce);
  /* No false recovery claim: a fresh firmware handoff is required after HCE off. */
  return FALSE;
}
BOOLEAN UfsReset(PVOID Extension,ULONG PathId) {
  /* Dump copy: no request is ever outstanding when HwStartIo returns, so
   * there is nothing to reset (dumpstorport ResetBus needs TRUE). */
  if(Extension && ((UFS_DEVICE *)Extension)->DumpMode) return TRUE;
  return StorPortSynchronizeAccess(Extension,UfsResetLocked,(PVOID)(ULONG_PTR)PathId);
}
SCSI_ADAPTER_CONTROL_STATUS UfsControl(PVOID Extension,SCSI_ADAPTER_CONTROL_TYPE Type,PVOID Parameters) {
  UFS_DEVICE *D=Extension;
  if(D && D->DumpMode && Type!=ScsiQuerySupportedControlTypes) return ScsiAdapterControlUnsuccessful;
  if(Type==ScsiQuerySupportedControlTypes && Parameters) {
    PSCSI_SUPPORTED_CONTROL_TYPE_LIST L=Parameters;
    ULONG I;
    for(I=0;I<L->MaxControlType;I++) L->SupportedTypeList[I]=FALSE;
    if(L->MaxControlType>ScsiStopAdapter) L->SupportedTypeList[ScsiStopAdapter]=TRUE;
    if(L->MaxControlType>ScsiRestartAdapter) L->SupportedTypeList[ScsiRestartAdapter]=TRUE;
    return ScsiAdapterControlSuccess;
  }
  /* Storport invokes Stop/Restart with InterruptLock already held. */
  if(D && (Type==ScsiStopAdapter || Type==ScsiRestartAdapter)) UfsNote(D,Type,D->Restartable);
  if(Type==ScsiStopAdapter && D) {
    if(D->MiniPowerActive) return ScsiAdapterControlUnsuccessful;
    if(D->Stage==UfsStopped && !D->Transport.Attached && !D->DmaQuarantined) return ScsiAdapterControlSuccess;
    D->Restartable=FALSE;
    if(!UfsIoPending(D) && !D->Transport.Active && !D->DpcRunning && !D->DpcScheduled && !D->WorkFlags &&
       MtkUfsTransportDetach(&D->Transport)==MtkUfsIoSuccess) {
      D->Stage=UfsStopped; UfsCancelTimerLocked(D);
      D->Restartable=TRUE; D->InitializationAttempted=FALSE;
      return ScsiAdapterControlSuccess;
    }
    UfsRequestStopLocked(D,SRB_STATUS_ABORTED,UfsStopDisableHce);
    return ScsiAdapterControlUnsuccessful;
  }
  if(Type==ScsiRestartAdapter && D && !D->MiniPowerActive &&
     D->MiniPowerState==MtkUfsMiniPowerDevicePrepared &&
     D->MiniPowerFlags==MTK_UFS_POWER_DEVICE_DOWN_ACKED && D->MiniPowerAdmissionClosed &&
     !D->DmaQuarantined) {
    /* The D0 after a hibernation D3, which kept the host for the dump copy:
       the upper filter brings it up cold (PRM Hibernate8 entry, StopHost,
       PRM Restore, RestartHost). */
    return ScsiAdapterControlSuccess;
  }
  if(Type==ScsiRestartAdapter && D && D->Restartable && !D->MiniPowerActive) {
    D->InitializationAttempted=TRUE;
    D->Restartable=FALSE; D->RestartPending=TRUE; D->Stage=UfsStarting;
    UfsQueueDpcLocked(D,UFS_DPC_WORK_RESTART);
    return ScsiAdapterControlSuccess;
  }
  if(Type==ScsiRestartAdapter && D && !D->MiniPowerActive &&
     D->MiniPowerState==MtkUfsMiniPowerHostStopped && D->MiniPowerAdmissionClosed &&
     D->Stage==UfsStopped && !D->Transport.Attached && !D->DmaQuarantined) {
    /* D0 handoff restored board clocks first; the upper filter owns the later
       private RestartHost request that powers the device back up. */
    return ScsiAdapterControlSuccess;
  }
  return ScsiAdapterControlUnsuccessful;
}
NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject,PUNICODE_STRING RegistryPath) {
    T70_TRACE_ENTRY();
  HW_INITIALIZATION_DATA H;
  /* The dump copy is entered with no driver object and dumpstorport's
   * initialization context in place of the registry path. */
  if(!RegistryPath) return (NTSTATUS)T70_TRACE_RESULT(STATUS_NOT_SUPPORTED);
  RtlZeroMemory(&H,sizeof(H));
  // The controller is enumerated by ACPI (HANA678B).
  H.HwInitializationDataSize=sizeof(H); H.AdapterInterfaceType=ACPIBus;
  H.HwFindAdapter=UfsFind; H.HwInitialize=UfsInitialize; H.HwStartIo=UfsStartIo;
  H.HwInterrupt=UfsInterrupt; H.HwResetBus=UfsReset; H.HwAdapterControl=UfsControl;
  if(DriverObject) H.HwBuildIo=UfsBuildIo;
  H.DeviceExtensionSize=DriverObject?sizeof(UFS_DEVICE):UFS_DUMP_EXTENSION_BYTES;
  H.SrbExtensionSize=16; H.NumberOfAccessRanges=2;
  H.MapBuffers=STOR_MAP_ALL_BUFFERS_INCLUDING_READ_WRITE; H.NeedPhysicalAddresses=TRUE;
  H.AutoRequestSense=TRUE; H.TaggedQueuing=TRUE; H.MultipleRequestPerLu=TRUE;
  H.SrbTypeFlags=SRB_TYPE_FLAG_SCSI_REQUEST_BLOCK;
  H.AddressTypeFlags=ADDRESS_TYPE_FLAG_BTL8;
  H.FeatureSupport=STOR_FEATURE_ADAPTER_NOT_REQUIRE_IO_PORT;
  return (NTSTATUS)T70_TRACE_RESULT((NTSTATUS)StorPortInitialize(DriverObject,RegistryPath,&H,NULL));
}

#undef T70_TRACE_FAILURES_ONLY
#undef T70_TRACE_DRIVER
