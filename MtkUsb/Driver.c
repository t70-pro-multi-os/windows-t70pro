// SPDX-License-Identifier: BSD-2-Clause-Patent
/* USB2 PIO host controller for the MT6789 MUSB instance.
 * UCX owns USB enumeration/HID. No fabricated device descriptors or VID/PID.
 * A passive worker owns the indexed controller registers; all URB completions
 * run on a separate DPC, including cancellation while a request is queued.
 * Interrupt and bulk IN endpoints own hardware endpoints 2..8 (IN pipes): the
 * controller polls them itself, as Linux musb does, and the worker only
 * collects packets. Control, OUT, and IN endpoints beyond the seven pipes
 * share the EP1 PIO path. */
#include <ntifs.h>
#define T70_TRACE_DRIVER "MtkUsb"
#define T70_TRACE_FAILURES_ONLY
#include "../Tools/T70DriverTrace.h"
#include <wdf.h>
#include <initguid.h>
#include <usbiodef.h>
#include <ucxclass.h>
#include <acpiioct.h>
#include <spb.h>
#include <reshub.h>
#include <gpio.h>
#if defined(MTK_USB_CONNECTOR_DRIVER) || defined(MTK_USB_CONNECTOR_TEST)
#include <UcmCx.h>
#include <MtkTypecRolePortInterface.h>
#define USB_CONNECTOR_CODE 1
#endif
#include <Library/MtkHusb311TypecCore.h>
#include <Library/MusbHostCore.h>
#include <Library/MtkMusbPlatformCore.h>
#include <Library/MtkUsbPhyCore.h>
#include <MtkTypecDevicePortInterface.h>
#include "TypecSource.h"
#include "UsbIsochronous.h"
#include "UsbIsoFifo.h"
#include "UsbIsoSof.h"
#include "UsbStats.h"
C_ASSERT(sizeof(MTK_USB_STATS)==64);
#include "../MtkGpio/OutputReadyInterface.h"
#include "../MtkUsbRole/HostPeer.h"
#include "../Tools/T70Delay.h"

#define USB_BASE 0x11200000ULL
#define USB_BYTES 0x10000U
#define USB_HANDOFF 0x43f7f100ULL
#define USB_HANDOFF_BYTES 64U
#define USB_HANDOFF_REVISION_LEGACY 1U
#define USB_HANDOFF_REVISION_POWER_PATH 2U
#define USB_HANDOFF_FLAGS_COMMON 0x6fU
#define USB_HANDOFF_FLAGS_TYPEC_SOURCE (USB_HANDOFF_FLAGS_COMMON | (1U<<4))
#define USB_HANDOFF_FLAGS_ID_LOW_HUB_POWER (USB_HANDOFF_FLAGS_COMMON | (1U<<7))
#define USB_HANDOFF_PATH_LEGACY 0U
#define USB_HANDOFF_PATH_TYPEC_SOURCE 1U
#define USB_HANDOFF_PATH_ID_LOW_HUB_POWER 2U
#define USB_HANDOFF_PATH_TYPEC_ONLY 3U
#define USB_TYPEC_POWER_SAMPLE 0x01000000U
/* A source with VCONN on also reports TCPC_CONTROL: VCONN, the plug
 * orientation and BIST. Without VCONN these bits stay clear. */
#define USB_TYPEC_SAMPLE_VCONN 0x02000000U
#define USB_TYPEC_SAMPLE_ORIENT 0x04000000U
#define USB_TYPEC_SAMPLE_BIST 0x08000000U
#define USB_TYPEC_SAMPLE_MARKER_MASK 0xf1000000U
#define USB_TYPEC_POLL_US 100000U
#define USB_SERVICE_US 1000U
/* USB0 connections, in _CRS order: HUSB311 and SC8989x on I2C6, then the
 * GPIO48 charge-enable and GPIO86 OTG outputs. */
#define USB_TC_TCPC 0U
#define USB_TC_CHARGER 1U
#define USB_TC_PIN48 2U
#define USB_TC_PIN86 3U
#define USB_TC_TARGETS 4U
#define USB_TC_STOP_BUDGET_MS 3000U
#define USB_REG_POWER 0x01U
#define USB_REG_INTRTX  0x02U
#define USB_REG_INTRRX  0x04U
#define USB_REG_INTRTXE 0x06U
#define USB_REG_INTRRXE 0x08U
#define USB_REG_INTRUSB 0x0aU
#define USB_REG_INTRUSBE 0x0bU
#define USB_REG_L1INTS 0xa0U
#define USB_REG_L1INTM 0xa4U
#define USB_L1_IRQ_GROUPS 0x0fU
#define USB_L1_TX 0x01U
#define USB_L1_RX 0x02U
#define USB_L1_COMMON 0x04U
#define USB_PORT_IRQ_MASK (MUSB_HOST_CONNECT_DISCONNECT_MASK|MUSB_HOST_RESUME_MASK)
#define USB_SOF_IRQ 0x08U
#define USB_ISO_BATCH_PACKETS 16U
#define USB_ISO_BATCH_COUNT 2U
#define USB_ISO_ARM_WINDOW_US USB_ISO_SOF_FRESH_US
#define USB_ISO_DPC_BUDGET_US 80U
/* Interrupt bounds: unclaimed interrupts in a row before every source is
 * masked, and how long the worker leaves the port interrupt masked after the
 * USB common group asserted with no enabled event (it polls the port then). */
#define USB_ISR_UNCLAIMED_LIMIT 8U
#define USB_ISR_HOLDOFF_US 50000U
/* Requests one completion DPC completes; the rest wait for a timer tick. */
#define USB_COMPLETION_BATCH 32U
/* Stop starting new callbacks near the 100 us DPC guidance. An individual
 * client completion cannot be preempted here. */
#define USB_COMPLETION_SLICE_US 80U
#define USB_POWER_MODE_MASK 0x21U // HSENAB and ENSUSPEND
#define USB_POWER_SUSPENDM 0x02U
#define USB_POWER_TRANSIENT_MASK 0x0cU // RESUME and RESET
#define USB_POWER_SOFTCONN 0x40U
#define USB_PHY_ACR5 0x314U
#define USB_PHY_CALIBRATING 0x8000U

/* intr_cal (generic-tphy-v2 efuse field), eye levels, slew and comparator
 * tuning from the stock MT6789 USB2 path. Role, UART, BC1.2 and VBUS bits are
 * outside these masks. The slew field precedes eye/receiver tuning in the
 * stock host path; the exact device-specific values come from live D0. */
static const struct { ULONG Offset,Mask; } UsbPhyTuningFields[]={
  {USB_PHY_ACR5,MTK_USB_TPHY_RESUME_ACR5_MASK},
  {MTK_MUSB_PLATFORM_PHY_ACR1,MTK_USB_TPHY_RESUME_ACR1_MASK},
  {MTK_MUSB_PLATFORM_PHY_ACR6,MTK_USB_TPHY_RESUME_ACR6_MASK}
};
typedef struct { ULONG Values[ARRAYSIZE(UsbPhyTuningFields)]; } USB_PHY_TUNING;
#define USB_DEVCTL_REGISTER 0x60U
#define USB_DEVCTL_SESSION 0x01U
#define USB_DEVCTL_HOST_SESSION_MASK 0x85U
#define USB_DEVCTL_BDEVICE 0x80U
#define USB_DEVCTL_HOST_SESSION 0x05U
#define USB_DEVCTL_HOST_READY_MASK 0x9dU
#define USB_DEVCTL_HOST_READY_VALUE 0x1dU
#define USB_DEVCTL_VBUS_VALID 0x18U
#define USB_GSIV 160U
/* MSDN, USB bandwidth allocation, maximum transfer size: bulk and interrupt. */
#define USB_MAX_TRANSFER (4U*1024U*1024U)
#define USB_ISO_MAX_PACKET_BYTES 1024U
#define USB_ISO_MAX_INTERVAL_BYTES (3U*USB_ISO_MAX_PACKET_BYTES)
#define USB_MAX_ISO_TRANSFER (USB_ISO_HS_MAX_PACKETS*USB_ISO_MAX_INTERVAL_BYTES)
#define USB_INTERRUPT_POLL_TIMEOUT_MAX_MS 100U
/* One hardware poll of an idle interrupt IN endpoint. Software paces each
 * endpoint by bInterval (NextPoll); the controller polls every (micro)frame
 * while armed, so a NAKing device costs at most this slice of the worker. */
#define USB_INTERRUPT_POLL_SLICE_MS 3U
/* Bulk and interrupt OUT URBs have no timeout of their own: class drivers
 * cancel them. The worker serves them in slices of at most this many packets
 * and carries the rest to its next pass, so one slow endpoint cannot starve
 * HID or hub polling. An OUT slice that runs out of time only discards an
 * unacknowledged packet, which the data toggle makes safe to send again.
 * A NAKing OUT endpoint busy waits for its whole slice, so a slice is no
 * longer than the worker's budget (USB_WORK_BUDGET_US) and the bulk IN NAK
 * limit: at 20 ms, two NAKing endpoints held a pass for 40 ms while the IN
 * pipes, whose FIFO holds one packet, went unread. */
#define USB_DATA_SLICE_PACKETS 32U
#define USB_DATA_OUT_SLICE_MS 4U
/* Bulk IN slices end at the hardware NAK limit (about 4 ms), which leaves no
 * IN transaction in flight. The software deadline is only a fault bound. */
#define USB_BULK_IN_FAULT_MS 100U
#define USB_BULK_IDLE_US 1000U
/* Stock musb_stage0_irq answers VBUSERROR in A_HOST with musb_session_restart
 * up to VBUSERR_RETRY_COUNT (3) times until a root port reset succeeds, and
 * then reports over-current. */
#define USB_SESSION_RETRIES 3U
#define USB_SESSION_SETTLE_US 200000U
#define USB_SESSION_SLOW_US 1000000U
#define USB_TAG 'U07T'
#define USB_EP_BUDGET 32U
/* Bulk IN packets one pipe pass reads (32 KiB at 512 bytes). */
#define USB_PIPE_SLICE_PACKETS 64U
/* RXCSR reads spent on a bulk pipe just armed: a device that has its data
 * (the data or status phase after a command) answers within them. */
#define USB_PIPE_ARM_POLLS 64U
/* Time for a transaction already on the bus to land when a pipe stops: a
 * microframe at high speed, a frame plus the TT's complete-split otherwise. */
#define USB_PIPE_SETTLE_HS_US 250U
#define USB_PIPE_SETTLE_FS_US 1250U
/* One work item keeps serving endpoints while transfers move, up to this
 * many passes or this long, and then queues itself again. */
#define USB_WORK_PASSES 16U
#define USB_WORK_BUDGET_US 4000U
/* Services\MtkUsb\Parameters\Diag scheduling record, written this often. */
#define USB_DIAG_WINDOW_US 10000000ULL
/* Minimum interval for publishing interrupt counters. */
#define USB_ISR_DIAG_GAP_US 1000000ULL
/* The longest the USB-C record waits for a PD message sequence to end. */
#define USB_TC_DIAG_BUSY_US 1000000ULL
#define USB_STOP_PURGE 1L
#define USB_STOP_ABORT 2L
#define USB_STOP_DEVICE_DISABLE 4L

typedef struct USB_CONTROLLER USB_CONTROLLER;
typedef struct USB_ENDPOINT USB_ENDPOINT;
typedef enum { JobTransfer,JobRootControl,JobRootInterrupt,JobAddress,JobConfigure } USB_JOB;
/* Parameters\Diag Stage = USB_STAGE << 24 | detail, recorded before
 * the step it names (UsbStage). The detail of each stage: */
typedef enum {
  UsbStageAdd=1,          // 0
  UsbStagePrepare,        // 0
  UsbStageD0Entry,        // 0x200 hardware lost | 0x100 first D0 | previous WDF_POWER_DEVICE_STATE
  UsbStageTakeOver,       // boot record valid << 8 | power path
  UsbStageCoreStart,      // DEVCTL
  UsbStageAdopted,        // root port status
  UsbStageMasked,         // L1INTM << 8 | INTRUSBE found before masking
  UsbStageConnected,      // 0: the framework connected the interrupt
  UsbStageRunning,        // root port status once the port interrupt is armed
  UsbStageVbusWait,       // USB_VBUS_WAIT << 16 | DEVCTL
  UsbStageRouteHalt,      // source << 16 | previous power path << 8 | CC
  UsbStageSessionRestart, // DEVCTL
  UsbStageResume,         // previous WDF_POWER_DEVICE_STATE
  UsbStageD0Exit,         // target WDF_POWER_DEVICE_STATE
  UsbStageD0Off,          // 0x8000 not stopped | 0x4000 hardware lost | 0x100 waiting for VBUS | target
  UsbStageFailed,         // the stage the controller failed in
  UsbStageReleased        // 0
} USB_STAGE;
typedef enum {
  UsbVbusWaitFirstD0=1,UsbVbusWaitRoute,UsbVbusWaitResume,UsbVbusWaitLostSession,
  UsbVbusWaitHostAbsent
} USB_VBUS_WAIT;
typedef struct {
  WDFREQUEST Request;
  USB_CONTROLLER *Controller;
  USB_ENDPOINT *Endpoint;
  LIST_ENTRY CompletionLink;
  volatile LONG Cancelled,Completed;
  KEVENT CancelDone;
  USB_JOB Job;
  BOOLEAN Marked,Started; // Started: its SETUP packet was sent; never send it again
  NTSTATUS Status;
  PURB Urb;
  ULONG Bytes; // Byte offset for sliced transfers, transferred bytes for isochronous URBs.
  ULONGLONG IsoId;
  USB_ISO_REQUEST Iso;
} USB_REQUEST;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(USB_REQUEST,UsbRequest)
typedef struct {
  USB_CONTROLLER *Controller;
  UCXUSBDEVICE Handle,TtHub;
  USB_DEVICE_SPEED Speed;
  USB_DEVICE_PORT_PATH Path;
  volatile LONG Enabled;
  UCHAR Address,ReservedAddress;
  BOOLEAN MultiTt;
  USB_ENDPOINT *DefaultEndpoint;
  WDFREQUEST DisableRequest;
} USB_DEVICE;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(USB_DEVICE,UsbDeviceContext)
typedef struct { USB_CONTROLLER *Controller; USB_ENDPOINT *Endpoint; } USB_QUEUE;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(USB_QUEUE,UsbQueue)
typedef struct { USB_CONTROLLER *Controller; } USB_OBJECT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(USB_OBJECT,UsbObject)
struct USB_ENDPOINT {
  USB_CONTROLLER *Controller;
  USB_DEVICE *Device;
  UCXENDPOINT Handle;
  WDFQUEUE Incoming,Pending;
  LIST_ENTRY Link,StartLink;
  // Inflight: URBs from admission to their completion DPC; Completing: those
  // of them already finished and waiting for that DPC.
  volatile LONG Dead,Stopped,StopKind,Purges,Inflight,Completing;
  UCHAR Address,Type,Interval,Toggle;
  UCHAR IsoPacketsPerFrame,IsoTransactions;
  USHORT MaximumPacket,IsoIntervalBytes;
  ULONGLONG PollUs,NextPoll;
  ULONG IsoNextFrame,IsoTimelineEpoch,IsoTimelineGeneration;
  BOOLEAN IsoTimelineValid;
  PETHREAD QueueStartThread;
  BOOLEAN Listed,StartListed,QueueStartActive,QueueStartDispatching,QueueStopPending,QueueStopIssued,ConfigStopPending;
  /* IN pipe (hardware endpoint) owned by the worker, 0 for none. PipeEpoch
   * changes, under EndpointLock, whenever Toggle is reset from outside. */
  UCHAR Pipe;
  BOOLEAN PipeRefused;
  ULONG PipeEpoch;
};
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(USB_ENDPOINT,UsbEndpoint)
typedef struct {
  USB_ENDPOINT *Owner; // referenced while bound
  MUSB_HOST_IN_PIPE Pipe;
  ULONG Epoch,Generation;
  BOOLEAN Open;
} USB_PIPE;
/* The transfer on EP0. Its request waits at the head of its queue, where it
 * can be cancelled at any time; the client's buffer is not used until the end. */
typedef struct {
  USB_REQUEST *Request;  // referenced
  USB_ENDPOINT *Owner;   // referenced; NULL for SET_ADDRESS
  MUSB_HOST_CONTROL Transfer;
  ULONGLONG Started,Deadline; // Deadline 0: no timeout
} USB_CONTROL;
typedef struct {
  USBD_STATUS Status;
  USHORT Length,Actual;
} USB_ISO_BATCH_PACKET;
typedef struct {
  // The DPC owns completion fields under EndpointLock. Its reference keeps
  // the request context alive for cancellation flags, never for URB access.
  USB_REQUEST *Request;
  ULONG StartFrame,FirstPacket;
  UCHAR PacketsPerFrame,Count,Done;
  BOOLEAN Input,Armed,NeedsRetire;
  USB_ISO_BATCH_PACKET Packets[USB_ISO_BATCH_PACKETS];
} USB_ISO_BATCH;
typedef struct {
  USB_ISO_BATCH Batches[USB_ISO_BATCH_COUNT];
  USHORT IntervalBytes;
  UCHAR Head,Used;
  UCHAR Data[];
} USB_FAST_ISO_PIPE;
typedef struct {
  ULONG Frame;
  UCHAR Phase;
  BOOLEAN PhaseValid;
  ULONGLONG DeadlineUs;
} USB_ISO_TICK;
typedef struct {
  USB_ENDPOINT *Owner;
  MUSB_HOST_ISO_PIPE Pipe;
  USB_ISO_FIFO_LEASE Fifo;
  USB_FAST_ISO_PIPE *Fast;
  ULONG Epoch,Generation;
  ULONGLONG ArmedId,RetryAt;
  BOOLEAN Faulted;
} USB_ISO_PIPE;
/* What the worker spent its time on; see UsbDiagStats. */
typedef struct {
  ULONGLONG WindowStart,LastEnd,BusyUs,SpinUs,MaxWorkUs,MaxGapUs,InBytes,MaxXferUs;
  ULONGLONG Works,Packets,StartWorks,StartBusy,StartSpin;
  ULONG Passes,PipeOpens,PipeRefusals,PipeMask,PipeFaults,ReportedFaults;
  ULONG PeakWork,PeakSpin,PeakMaxWork,PeakGap;
  /* The longest EP0 transfer or EP1 PIO slice (UsbEpId) in the window and
   * since start, and where the last pipe fault was (UsbPipeFault). */
  ULONG MaxXferId,PeakMaxXfer,PeakXferId,LastPipeFault;
} USB_STATS;
/* The new USB0 resource list carries the HUSB311 alone. BAT0 owns both
 * output connections and charger transfers. No link is needed by the hub. */
typedef struct {
  KEVENT Gate;
  WDFIOTARGET Target;
  MTK_CHARGER_INTERFACE Api;
  ULONGLONG Token, PortEpoch;
  USB_TC_SUPPLY Supply;
  MTK_CHARGER_INPUT Last;
  /* The last owner query and PD message (UsbNow), for UsbTcPdTalking. */
  ULONGLONG QueriedAt,PdActiveAt;
  /* The last refused answer to "VBUS off": the status of the call (or of the
   * result), and State << 8 | Reason. Recorded with TcStopLate. */
  ULONG OffStatus,OffAnswer;
  BOOLEAN Reported,UnboundOff;
} USB_CHARGER;
typedef struct {
  USB_CONTROLLER *Controller;
  BOOLEAN Gone,Dispose;
} USB_CHARGER_TARGET;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(USB_CHARGER_TARGET,UsbChargerTarget)
#ifdef USB_CONNECTOR_CODE
typedef struct {
  ULONGLONG Attachment;
  UCM_TYPEC_PARTNER Partner;
  UCM_TYPEC_CURRENT Current;
  UCM_POWER_ROLE PowerRole;
  UCM_DATA_ROLE DataRole;
  ULONG Contracts,Rdo;
  UCHAR SourceCount;
  BOOLEAN PdConnected;
  UCM_PD_POWER_DATA_OBJECT SourcePdo[USB_PD_MAX_OBJECTS];
} USB_CONNECTOR_STATE;

typedef struct {
  ULONGLONG Attachment;
  USB_PD_SWAP_KIND Kind;
  ULONG From,Target; /* UCM_DATA_ROLE or UCM_POWER_ROLE, according to Kind */
} USB_CONNECTOR_SWAP;
#endif
struct USB_CONTROLLER {
  WDFDEVICE Device;
#ifdef USB_CONNECTOR_CODE
  UCMCONNECTOR Connector;
  USB_CONNECTOR_STATE ConnectorPublished;
  USB_CONNECTOR_SWAP ConnectorSwap;
  MTK_TYPEC_DEVICE_PORT_STATE HostSinkProof;
  KSPIN_LOCK RoleLock;
  MTK_TYPEC_ROLE_PORT_STATE RoleState;
  MTK_TYPEC_ROLE_PORT_CHANGED *RoleChanged;
  PVOID RoleClient;
  ULONGLONG RoleToken,RoleTokens;
#endif
  UCXCONTROLLER Ucx;
  UCXROOTHUB RootHub;
  WDFQUEUE Management,RootInterrupt;
  WDFWORKITEM Worker;
  WDFTIMER Timer;
  WDFINTERRUPT Interrupt;
  BOOLEAN UrsHost;
  volatile LONG HostRevoked;
  MTK_USB_ROLE_HOST_PEER HostPeer;
  MTK_USB_ROLE_HOST_LEASE HostLease;
  WDFIOTARGET TcpcTarget;
  WDFIOTARGET TcTargets[USB_TC_TARGETS];
  WDFWORKITEM TcWorker;
  WDFTIMER TcTimer;
  WDFSPINLOCK EndpointLock;
  KEVENT QueueStartsDrained,ResetDrained,CompletionDrained;
  LIST_ENTRY Endpoints,QueueStartingEndpoints;
  ULONG EndpointCount;
  KSPIN_LOCK CompletionLock;
  LIST_ENTRY Completions;
  KDPC CompletionDpc;
  PEX_TIMER CompletionTimer;
  /* Protected by CompletionLock. Ownership covers queueing, execution and
   * the entire timer delay between batches. */
  BOOLEAN CompletionScheduled;
  volatile ULONG DpcRuns,DpcBudgetYields,DpcMaxUs;
  volatile LONG CompletionCount,Online,Stopping,CoreLock,QueueStartsActive;
  USB_REQUEST *Active;
  USB_ENDPOINT *ActiveEndpoint;
  PUCHAR Registers;
  PUCHAR Phy;
  PULONG Handoff;
  MUSB_HOST Core;
  MTK_USB_PHY_CORE ColdPhy;
  MTK_USB_PHY_MUSB_SESSION ColdPhySession;
  MTK_USB_PHY_RESUME_SNAPSHOT ColdPhySnapshot;
  MTK_USB_PHY_CONFIG ColdPhyConfig;
  MTK_USB_PHY_HOST_TUNING ColdPhyHostTuning;
  MTK_MUSB_PLATFORM_COLD_HOST_STATE ColdHost;
  ULONG LastPortChange,ResumeClock,PhyBytes,PowerPath,ColdSampleSequence,ColdGeneration;
  ULONGLONG NextVbusProbe,TcpcConnection,ColdOwnerToken,ColdRoleToken,ColdIdLowToken;
  USB_PHY_TUNING ResumeTuning;
  UCHAR ResumePowerMode,TypecCc,ColdPhyMode,ColdTypecCc;
  UCHAR SavedInterruptGroups,SessionRetries;
  /* Written by the ISR only (interrupt lock); read by the worker. */
  ULONG IsrClaims,IsrUnclaimed,IsrUnclaimedRun,IsrForeign,IsrSpurious,IsrMaskFailures,IsrQuiesces;
  ULONG IsrLastStatus,IsrLastMask;
  BOOLEAN IsrHoldoff;
  BOOLEAN InterruptMaskFault; /* Cleared after a verified mask before D0 interrupt delivery. */
  ULONGLONG IsrHoldoffUntil;
  BOOLEAN SessionRestart,SessionOvercurrent;
  ULONGLONG SessionDeadline;
  WDF_POWER_DEVICE_STATE ResumeState;
  PETHREAD WorkerThread,ResetThread;
  BOOLEAN WorkerScheduled,KickPending,SeenD0,Prepared,WaitingForVbus,TypecProbe,RouteProbe;
  /* HardwareLost: the next D0 entry finds what firmware started, not what
   * D0 exit left. HostAbsent: it found no host there, and the worker starts
   * one when the board supplies the port. */
  BOOLEAN HardwareLost,HostAbsent;
  BOOLEAN ColdPhyBound,ColdStartPending,ColdStartOwned,ColdResumeRequested,ResumeTuningValid;
  BOOLEAN InterruptReady,InterruptOwned,InterruptUnmasked,LeavingD0;
  BOOLEAN AddressInUse[128];
  BOOLEAN AddressWaiting; // SET_ADDRESS is next on EP0
  USB_CONTROL Control;
  USB_PIPE Pipes[MUSB_HOST_PIPE_LAST_ENDPOINT+1];
  USB_ISO_PIPE IsoPipes[MUSB_HOST_PIPE_LAST_ENDPOINT+1];
  USB_ISO_FRAME_CLOCK FrameClock; // EndpointLock serializes UCX and worker samples.
  ULONGLONG IsoRequestIds;
  volatile LONG IsoPipeCount,IsoFastCount;
  ULONG IsoFifoMask; // owned by the passive controller worker
  USB_ISO_SOF_CLOCK IsoSofClock; // interrupt lock
  ULONGLONG IsoSofUs;
  USHORT IsoTxInterrupts,IsoRxInterrupts;
  USHORT IsoLastSofFrame,IsoLastDpcFrame;
  UCHAR IsoFastCursor;
  BOOLEAN IsoSofSeen,IsoDpcFrameSeen;
  ULONG PipeGeneration;
  volatile LONG WorkAgain;
  BOOLEAN PassProgress,PassData; // this pass finished a URB / moved data
  USB_STATS Stats; // private to the worker
  MTK_USB_STATS Published; // last completed pass, protected by EndpointLock
  /* USB-C source; a separate worker so I2C never delays USB transfers. */
  USB_TC Tc;
  USB_CHARGER Charger;
  ULONGLONG TcConnections[USB_TC_TARGETS];
  volatile LONG TcRunning;
  BOOLEAN TcEnabled,TcPinBlocked;
  ULONG TcDiagState,TcDiagError,TcDiagEvents,TcDiagPowerUps,TcDiagBusFaults;
  ULONG TcI2cRetries;    /* repeated TCPC transfers */
  NTSTATUS TcI2cStatus;  /* the last failed attempt */
  ULONGLONG TcDiagAt;
  /* The longest USB-C step and charger query, in microseconds, since start,
   * and the values last written. */
  ULONG TcStepPeakUs,TcQueryPeakUs;
  /* Worker passes that stepped a PD sink without calling BAT0, and passes
   * that found a BAT0 charger poll in progress, or a failed charger read, and
   * went on. */
  ULONG TcOwnerDefers,TcOwnerBusy,TcOwnerErrors;
  /* MtkTypecAccessoryInterface.h: the published state and the one client.
   * AccLock guards all of it; AccIdle is set while no callback runs. */
  KSPIN_LOCK AccLock;
  KEVENT AccIdle;
  MTK_TYPEC_ACCESSORY_STATE AccState;
  MTK_TYPEC_ACCESSORY_CLIENT AccClient;
  ULONGLONG AccToken,AccTokens;
  BOOLEAN AccLive,AccBusy;
  ULONG AccCalls,AccOverruns;
  /* Parameters\Diag stage marker and records (UsbStage, UsbRecord). */
  ULONG StageValue;
  ULONGLONG IsrDiagAt;
  BOOLEAN StageRunning;
  ULONG IsrDiag[11];
  ULONG D0Failures,UcxFailures,VbusWaits,VbusLosses,RouteHalts,RestoreFailures;
};
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(USB_CONTROLLER,UsbControllerContext)

DRIVER_INITIALIZE DriverEntry;
#ifdef MTK_USB_CONNECTOR_DRIVER
__attribute__((unused))
#endif
static EVT_WDF_DRIVER_DEVICE_ADD UsbAdd;
static EVT_WDF_DEVICE_PREPARE_HARDWARE UsbPrepare;
static EVT_WDF_DEVICE_RELEASE_HARDWARE UsbRelease;
static EVT_WDF_DEVICE_D0_ENTRY UsbD0Entry;
static EVT_WDF_DEVICE_D0_EXIT UsbD0Exit;
static EVT_WDF_DEVICE_D0_ENTRY_POST_INTERRUPTS_ENABLED UsbD0PostInterruptsEnabled;
static EVT_WDF_DEVICE_D0_EXIT_PRE_INTERRUPTS_DISABLED UsbD0PreInterruptsDisabled;
static EVT_WDF_INTERRUPT_ISR UsbPortIsr;
static EVT_WDF_INTERRUPT_DPC UsbPortDpc;
static EVT_WDF_INTERRUPT_DISABLE UsbPortInterruptDisable;
static EVT_WDF_INTERRUPT_SYNCHRONIZE UsbPortInterruptSync;
static EVT_WDF_OBJECT_CONTEXT_CLEANUP UsbCleanup;
static EVT_WDF_OBJECT_CONTEXT_CLEANUP UsbEndpointCleanup;
static EVT_WDF_IO_QUEUE_IO_INTERNAL_DEVICE_CONTROL UsbSubmit;
static EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL UsbIoControl;
static EVT_WDF_IO_QUEUE_IO_CANCELED_ON_QUEUE UsbQueuedCancel;
static EVT_WDF_IO_QUEUE_STATE UsbPurgeDone;
static NTSTATUS UsbWaitForQueueStarts(USB_CONTROLLER *D);
static void UsbPollVbus(USB_CONTROLLER *D);
static int UsbColdFreshGuard(void *Context,uint32_t Phase,
                             MTK_MUSB_PLATFORM_COLD_EVIDENCE *Evidence);
static int UsbColdSetPhyMode(void *Context,uint32_t Mode);
static int UsbColdGetTimeUs(void *Context,uint64_t *Microseconds);
static NTSTATUS UsbBeginColdResume(USB_CONTROLLER *D);
static void UsbAdvanceColdResume(USB_CONTROLLER *D);
static NTSTATUS UsbStopColdResume(USB_CONTROLLER *D);
static EVT_WDF_REQUEST_CANCEL UsbCancel;
static EVT_WDF_WORKITEM UsbWork;
static EVT_WDF_TIMER UsbTimer;
static EVT_UCX_CONTROLLER_QUERY_USB_CAPABILITY UsbCapability;
static EVT_UCX_CONTROLLER_GET_CURRENT_FRAMENUMBER UsbFrame;
static EVT_UCX_CONTROLLER_USBDEVICE_ADD UsbDeviceAdd;
static EVT_UCX_CONTROLLER_RESET UsbControllerReset;
static EVT_UCX_USBDEVICE_ENABLE UsbEnable;
static EVT_UCX_USBDEVICE_DISABLE UsbDisable;
static EVT_UCX_USBDEVICE_RESET UsbResetDevice;
static EVT_UCX_USBDEVICE_ADDRESS UsbAddressDevice;
static EVT_UCX_USBDEVICE_UPDATE UsbUpdateDevice;
static EVT_UCX_USBDEVICE_HUB_INFO UsbHubInfo;
static EVT_UCX_USBDEVICE_ENDPOINTS_CONFIGURE UsbConfigure;
static EVT_UCX_USBDEVICE_DEFAULT_ENDPOINT_ADD UsbDefaultEndpointAdd;
static EVT_UCX_USBDEVICE_ENDPOINT_ADD UsbEndpointAdd;
static EVT_UCX_ENDPOINT_PURGE UsbEndpointPurge;
static EVT_UCX_ENDPOINT_ABORT UsbEndpointAbort;
static EVT_UCX_ENDPOINT_START UsbEndpointStart;
static EVT_UCX_ENDPOINT_RESET UsbEndpointReset;
static EVT_UCX_DEFAULT_ENDPOINT_UPDATE UsbDefaultUpdate;
static EVT_UCX_ENDPOINT_OK_TO_CANCEL_TRANSFERS UsbOkToCancel;
static EVT_UCX_ROOTHUB_CONTROL_URB UsbRootControl;
static EVT_UCX_ROOTHUB_INTERRUPT_TX UsbRootInterrupt;
static EVT_UCX_ROOTHUB_GET_INFO UsbRootInfo;
static EVT_UCX_ROOTHUB_GET_20PORT_INFO UsbRoot20Info;
static EVT_UCX_ROOTHUB_GET_30PORT_INFO UsbRoot30Info;

static void UsbMaybeStopComplete(USB_ENDPOINT *E);
static NTSTATUS UsbQuiesce(USB_CONTROLLER *D,BOOLEAN Hardware,PBOOLEAN Drained);
static BOOLEAN UsbUnmark(USB_REQUEST *R);
static BOOLEAN UsbFastIsoDpcLocked(USB_CONTROLLER *D,WDFINTERRUPT Interrupt);
static PVOID UsbArgument(WDFREQUEST R) {
  WDF_REQUEST_PARAMETERS P;
  WDF_REQUEST_PARAMETERS_INIT(&P); WdfRequestGetParameters(R,&P);
  return P.Parameters.Others.Arg1;
}
static ULONGLONG UsbNow(void *P) {
  ULONGLONG T; UNREFERENCED_PARAMETER(P); return KeQueryInterruptTimePrecise(&T)/10;
}
static void UsbDelay(void *P,unsigned Us) {
  LARGE_INTEGER Interval;

  if(Us<=50U) {
    // The core polls with these; the worker's busy waiting is recorded.
    if(P) ((USB_CONTROLLER *)P)->Stats.SpinUs+=Us;
    KeStallExecutionProcessor(Us);
    return;
  }
  /* These signaling and settling intervals run at PASSIVE_LEVEL. */
  Interval.QuadPart=-(LONGLONG)Us*10;
  (void)T70DelayThread(KernelMode,FALSE,&Interval);
}
/* Owner 2 is the fast ISO DPC. It holds the lock for one packet and never
 * waits for it; the passive caller waits that packet out. */
static int UsbLock(void *P) {
  volatile LONG *Lock=&((USB_CONTROLLER *)P)->CoreLock; LONG Held;
  const LONG Owner=KeGetCurrentIrql()>=DISPATCH_LEVEL?2:1;
  while((Held=InterlockedCompareExchange(Lock,Owner,0))==2 && Owner==1) YieldProcessor();
  return Held==0;
}
static void UsbUnlock(void *P) { InterlockedExchange(&((USB_CONTROLLER *)P)->CoreLock,0); }
static int UsbCancelled(void *P) {
  USB_CONTROLLER *D=P;
  if(D->Stopping || !D->Online) return TRUE;
  // The ISO DPC uses its batch's cancellation flags. Active belongs only
  // to the passive PIO operation that runs ordinary transfers.
  if(KeGetCurrentIrql()>=DISPATCH_LEVEL) return FALSE;
  return (D->Active && D->Active->Cancelled) ||
    (D->ActiveEndpoint && (D->ActiveEndpoint->Dead || D->ActiveEndpoint->Stopped || !D->ActiveEndpoint->Device->Enabled));
}
#define USB_READ(W,T,F) static int UsbRead##W(void *P,uint32_t O,T *V) { \
  USB_CONTROLLER *D=P; if(!V || !D->Registers || O>USB_BYTES-sizeof(*V) || (O&(sizeof(*V)-1))) return 0; \
  *V=F((volatile T *)(D->Registers+O)); return 1; }
#define USB_WRITE(W,T,F) static int UsbWrite##W(void *P,uint32_t O,T V) { \
  USB_CONTROLLER *D=P; if(!D->Registers || O>USB_BYTES-sizeof(V) || (O&(sizeof(V)-1))) return 0; \
  F((volatile T *)(D->Registers+O),V); return 1; }
USB_READ(8,uint8_t,READ_REGISTER_UCHAR)
USB_READ(16,uint16_t,READ_REGISTER_USHORT)
static int UsbRead32(void *P,uint32_t O,uint32_t *V) { USB_CONTROLLER *D=P; if(!V || !D->Registers || O>USB_BYTES-4 || (O&3)) return 0; *V=READ_REGISTER_ULONG((PULONG)(D->Registers+O));return 1; }
USB_WRITE(8,uint8_t,WRITE_REGISTER_UCHAR)
USB_WRITE(16,uint16_t,WRITE_REGISTER_USHORT)
static int UsbWrite32(void *P,uint32_t O,uint32_t V) { USB_CONTROLLER *D=P; if(!D->Registers || O>USB_BYTES-4 || (O&3)) return 0; WRITE_REGISTER_ULONG((PULONG)(D->Registers+O),V);return 1; }

static NTSTATUS UsbStatus(MUSB_STATUS S,USBD_STATUS *U) {
  switch(S) {
  case MusbOk:*U=USBD_STATUS_SUCCESS;return STATUS_SUCCESS;
  case MusbCancelled:*U=USBD_STATUS_CANCELED;return STATUS_CANCELLED;
  case MusbStall:*U=USBD_STATUS_STALL_PID;return STATUS_UNSUCCESSFUL;
  case MusbTimeout:*U=USBD_STATUS_TIMEOUT;return STATUS_IO_TIMEOUT;
  case MusbDisconnected:*U=USBD_STATUS_DEVICE_GONE;return STATUS_DEVICE_NOT_CONNECTED;
  case MusbBufferOverflow:*U=USBD_STATUS_DATA_OVERRUN;return STATUS_BUFFER_OVERFLOW;
  case MusbInvalid:*U=USBD_STATUS_INVALID_PARAMETER;return STATUS_INVALID_PARAMETER;
  case MusbUnsupported:*U=USBD_STATUS_NOT_SUPPORTED;return STATUS_NOT_SUPPORTED;
  case MusbNotReady:*U=USBD_STATUS_DEVICE_GONE;return STATUS_DEVICE_NOT_READY;
  default:*U=USBD_STATUS_XACT_ERROR;return STATUS_IO_DEVICE_ERROR;
  }
}
static void UsbCompleteNow(WDFREQUEST R,NTSTATUS Status) {
  KIRQL Old=KeGetCurrentIrql();
  if(Old<DISPATCH_LEVEL) KeRaiseIrql(DISPATCH_LEVEL,&Old);
  WdfRequestComplete(R,Status);
  if(Old<DISPATCH_LEVEL) KeLowerIrql(Old);
}
/* Complete at most USB_COMPLETION_BATCH of the requests queued when this DPC
 * started. A client that resubmits from its completion routine and is refused
 * at admission queues another completion; that round, like the rest of a long
 * queue, waits for a timer tick, so the processor leaves DISPATCH_LEVEL
 * between rounds instead of looping here. */
static void UsbCompletionDpc(PKDPC Dpc,PVOID Context,PVOID A,PVOID B) {
  USB_CONTROLLER *D=Context; PLIST_ENTRY Link; USB_REQUEST *R; LIST_ENTRY Batch;
  ULONG Count;
  ULONGLONG Start=UsbNow(NULL),Elapsed=0;
  UNREFERENCED_PARAMETER(Dpc); UNREFERENCED_PARAMETER(A); UNREFERENCED_PARAMETER(B);
  InitializeListHead(&Batch);
  KeAcquireSpinLockAtDpcLevel(&D->CompletionLock);
  for(Count=0;Count<USB_COMPLETION_BATCH && !IsListEmpty(&D->Completions);Count++)
    InsertTailList(&Batch,RemoveHeadList(&D->Completions));
  KeReleaseSpinLockFromDpcLevel(&D->CompletionLock);
  while(!IsListEmpty(&Batch)) {
    Link=RemoveHeadList(&Batch);
    R=CONTAINING_RECORD(Link,USB_REQUEST,CompletionLink);
    {
      WDFREQUEST Request=R->Request; USB_ENDPOINT *E=R->Endpoint; NTSTATUS S=R->Status;
      R->Endpoint=NULL;
      /* Completion may free the request and call purge completion inline. */
      WdfRequestCompleteWithInformation(Request,S,0);
      if(E) {
        InterlockedDecrement(&E->Inflight);InterlockedDecrement(&E->Completing);
        UsbMaybeStopComplete(E);WdfObjectDereference(E->Handle);
      }
      InterlockedDecrement(&D->CompletionCount);
    }
    Elapsed=UsbNow(NULL)-Start;
    if(Elapsed>=USB_COMPLETION_SLICE_US) break;
  }
  KeAcquireSpinLockAtDpcLevel(&D->CompletionLock);
  D->DpcRuns++;
  if(Elapsed>D->DpcMaxUs) D->DpcMaxUs=Elapsed>MAXULONG?MAXULONG:(ULONG)Elapsed;
  if(!IsListEmpty(&Batch)) {
    D->DpcBudgetYields++;
    /* Preserve order ahead of submissions made from completion callbacks. */
    while(!IsListEmpty(&Batch)) {
      Link=RemoveTailList(&Batch);
      InsertHeadList(&D->Completions,Link);
    }
  }
  if(!IsListEmpty(&D->Completions)) {
    (void)ExSetTimer(D->CompletionTimer,-10000LL,0,NULL); // 1 ms, relative
  } else {
    D->CompletionScheduled=FALSE;
    KeSetEvent(&D->CompletionDrained,IO_NO_INCREMENT,FALSE);
  }
  KeReleaseSpinLockFromDpcLevel(&D->CompletionLock);
}
static EXT_CALLBACK UsbCompletionTimer;
static VOID UsbCompletionTimer(PEX_TIMER Timer,PVOID Context) {
  UNREFERENCED_PARAMETER(Timer);
  UsbCompletionDpc(&((USB_CONTROLLER *)Context)->CompletionDpc,Context,NULL,NULL);
}
static void UsbFinish(USB_REQUEST *R,NTSTATUS S,USBD_STATUS U,ULONG Bytes) {
  USB_CONTROLLER *D=R->Controller; KIRQL Old; BOOLEAN Queue;
  if(R->Marked) {
    D->Active=NULL;D->ActiveEndpoint=NULL;
    if(!UsbUnmark(R)) {S=STATUS_CANCELLED;U=USBD_STATUS_CANCELED;}
    R->Marked=FALSE;
  }
  if(InterlockedCompareExchange(&R->Completed,1,0)) return;
  if(R->Endpoint) InterlockedIncrement(&R->Endpoint->Completing);
  if(R->IsoId) {
    const BOOLEAN Cancel=U==USBD_STATUS_CANCELED;
    if(!Cancel) {
      ULONG Count=R->Urb->UrbIsochronousTransfer.NumberOfPackets;
      while(R->Iso.NextPacket<Count &&
            UsbIsoRecordPacket(R->Urb,&R->Iso,R->Iso.NextPacket,USBD_STATUS_ISO_NOT_ACCESSED_BY_HW,0)) { }
    }
    if(UsbIsoFinishRequest(R->Urb,&R->Iso,Cancel)) Bytes=R->Iso.TransferredBytes;
    else if(NT_SUCCESS(S)) {S=STATUS_DEVICE_DATA_ERROR;U=USBD_STATUS_INVALID_PARAMETER;}
  } else if(U==USBD_STATUS_CANCELED && R->Urb &&
      UsbIsoHasPacketArray(&R->Urb->UrbIsochronousTransfer)) {
    UsbIsoInitRequest(&R->Iso,R->Urb->UrbIsochronousTransfer.StartFrame);
    (void)UsbIsoFinishRequest(R->Urb,&R->Iso,TRUE);
  }
  R->Status=S; R->Bytes=Bytes;
  if(R->Urb) {
    R->Urb->UrbHeader.Status=U;
    switch(R->Urb->UrbHeader.Function) {
    case URB_FUNCTION_CONTROL_TRANSFER:R->Urb->UrbControlTransfer.TransferBufferLength=Bytes;break;
    case URB_FUNCTION_CONTROL_TRANSFER_EX:R->Urb->UrbControlTransferEx.TransferBufferLength=Bytes;break;
    case URB_FUNCTION_BULK_OR_INTERRUPT_TRANSFER:R->Urb->UrbBulkOrInterruptTransfer.TransferBufferLength=Bytes;break;
    }
  }
  InterlockedIncrement(&D->CompletionCount);
  KeAcquireSpinLock(&D->CompletionLock,&Old);
  InsertTailList(&D->Completions,&R->CompletionLink);
  Queue=!D->CompletionScheduled;
  if(Queue) {
    KeClearEvent(&D->CompletionDrained);
    D->CompletionScheduled=TRUE;
  }
  KeReleaseSpinLock(&D->CompletionLock,Old);
  // A busy queue already has a DPC or timer responsible for progress.
  if(Queue) KeInsertQueueDpc(&D->CompletionDpc,NULL,NULL);
}
static NTSTATUS UsbNewRequest(USB_CONTROLLER *D,USB_ENDPOINT *E,WDFREQUEST Request,USB_JOB Job,PURB Urb,USB_REQUEST **Out) {
  WDF_OBJECT_ATTRIBUTES A; USB_REQUEST *R=NULL; NTSTATUS S;
  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&A,USB_REQUEST);
  S=WdfObjectAllocateContext(Request,&A,(PVOID *)&R);
  if(S==STATUS_OBJECT_NAME_EXISTS) { R=UsbRequest(Request); S=STATUS_SUCCESS; }
  if(!NT_SUCCESS(S)) return S;
  RtlZeroMemory(R,sizeof(*R)); KeInitializeEvent(&R->CancelDone,NotificationEvent,FALSE);
  R->Request=Request; R->Controller=D; R->Endpoint=E; R->Job=Job; R->Urb=Urb;
  if(E) {WdfObjectReference(E->Handle);InterlockedIncrement(&E->Inflight);}
  *Out=R; return STATUS_SUCCESS;
}
/* EndpointLock protects enqueue admission across D0 exit and serializes the worker. */
static void UsbScheduleLocked(USB_CONTROLLER *D) {
  if(!D->Online || D->Stopping || D->HostRevoked || D->LeavingD0) return;
  if(D->WorkerThread) D->KickPending=TRUE;
  if(!D->WorkerScheduled) {
    D->WorkerScheduled=TRUE;
    WdfWorkItemEnqueue(D->Worker);
  }
}

/* The interrupt lock protects the masks. The passive worker owns status
 * acknowledgement and indexed registers, including PIO endpoint status. */

// Called with the interrupt synchronized. Only the fast ISO endpoints use
// data-completion interrupts; the other endpoints continue to use polling.
static BOOLEAN UsbProgramIsoInterrupts(USB_CONTROLLER *D,USHORT Tx,USHORT Rx) {
  PUSHORT TxEnable=(PUSHORT)(D->Registers+USB_REG_INTRTXE);
  PUSHORT RxEnable=(PUSHORT)(D->Registers+USB_REG_INTRRXE);
  D->IsoTxInterrupts=READ_REGISTER_USHORT(TxEnable);
  D->IsoRxInterrupts=READ_REGISTER_USHORT(RxEnable);
  if(D->IsoTxInterrupts!=Tx) {
    WRITE_REGISTER_USHORT(TxEnable,Tx);
    D->IsoTxInterrupts=READ_REGISTER_USHORT(TxEnable);
  }
  if(D->IsoRxInterrupts!=Rx) {
    WRITE_REGISTER_USHORT(RxEnable,Rx);
    D->IsoRxInterrupts=READ_REGISTER_USHORT(RxEnable);
  }
  return D->IsoTxInterrupts==Tx && D->IsoRxInterrupts==Rx;
}

static BOOLEAN UsbMaskAllInterrupts(USB_CONTROLLER *D) {
  PULONG Mask=(PULONG)(D->Registers+USB_REG_L1INTM);
  WRITE_REGISTER_ULONG(Mask,0);
  WRITE_REGISTER_UCHAR(D->Registers+USB_REG_INTRUSBE,0);
  D->InterruptUnmasked=FALSE;D->IsoSofSeen=FALSE;
  UsbIsoSofReset(&D->IsoSofClock);
  BOOLEAN IsoMasked=UsbProgramIsoInterrupts(D,0,0);
  if(IsoMasked && !READ_REGISTER_ULONG(Mask) &&
      !READ_REGISTER_UCHAR(D->Registers+USB_REG_INTRUSBE)) return TRUE;
  D->IsrMaskFailures++;
  D->InterruptMaskFault=TRUE;
  D->SavedInterruptGroups=0;
  return FALSE;
}

static BOOLEAN UsbDropInterruptGroups(USB_CONTROLLER *D,ULONG Groups) {
  PULONG Mask=(PULONG)(D->Registers+USB_REG_L1INTM);
  WRITE_REGISTER_ULONG(Mask,READ_REGISTER_ULONG(Mask)&~Groups);
  if(!(READ_REGISTER_ULONG(Mask)&Groups)) return TRUE;
  return UsbMaskAllInterrupts(D);
}
static BOOLEAN UsbMaskPortInterrupt(USB_CONTROLLER *D) {
  WRITE_REGISTER_UCHAR(D->Registers+USB_REG_INTRUSBE,0);
  D->InterruptUnmasked=FALSE;D->IsoSofSeen=FALSE;
  UsbIsoSofReset(&D->IsoSofClock);
  BOOLEAN IsoMasked=UsbProgramIsoInterrupts(D,0,0);
  if(IsoMasked && !READ_REGISTER_UCHAR(D->Registers+USB_REG_INTRUSBE)) return TRUE;
  (void)UsbDropInterruptGroups(D,USB_L1_COMMON|USB_L1_TX|USB_L1_RX);
  return FALSE;
}

/* Level-1 groups above TX/RX/USB common/DMA (QMU, PSR, DPDM, VBUSVALID,
 * IDDIG, DRVVBUS, ...) have no owner in this driver. Boot firmware can leave
 * them enabled (stock LK: L1INTM=0x2f), so every owned write drops them. */
static void UsbReleasePortInterrupt(USB_CONTROLLER *D) {
  if(D->UrsHost || D->InterruptMaskFault) {
    if(D->UrsHost && !D->HostLease.Token) return;
    if(UsbMaskAllInterrupts(D)) D->InterruptOwned=FALSE;
    return;
  }
  if(!D->InterruptOwned) return;
  if(UsbMaskPortInterrupt(D)) {
    PULONG Mask=(PULONG)(D->Registers+USB_REG_L1INTM);
    WRITE_REGISTER_ULONG(Mask,D->SavedInterruptGroups);
    D->InterruptOwned=FALSE;
  }
}

static BOOLEAN UsbMaskResetInterrupt(WDFINTERRUPT Interrupt,WDFCONTEXT Context) {
  USB_CONTROLLER *D=Context;
  PULONG Mask=(PULONG)(D->Registers+USB_REG_L1INTM);
  UNREFERENCED_PARAMETER(Interrupt);
  if(!D->InterruptOwned) {
    D->SavedInterruptGroups=D->InterruptMaskFault?0:
        (UCHAR)(READ_REGISTER_ULONG(Mask)&USB_L1_IRQ_GROUPS);
    D->InterruptOwned=TRUE;
  }
  /* SWRST can re-enable the controller sources before they are remasked. */
  return UsbMaskAllInterrupts(D);
}

static VOID NTAPI UsbHostKick(PVOID Context) {
  USB_CONTROLLER *D=Context;
  if(!InterlockedExchange(&D->HostRevoked,1)) {
    InterlockedExchange(&D->Stopping,1);
    WdfWorkItemEnqueue(D->Worker);
  }
}

static BOOLEAN UsbPortInterruptSync(WDFINTERRUPT Interrupt,WDFCONTEXT Context) {
  USB_CONTROLLER *D=UsbControllerContext(WdfInterruptGetDevice(Interrupt));
  PULONG Mask=(PULONG)(D->Registers+USB_REG_L1INTM);
  ULONG Groups,DesiredGroups=USB_L1_COMMON;
  USHORT Tx=0,Rx=0;
  UCHAR Desired=USB_PORT_IRQ_MASK, Current;

  if(D->UrsHost && D->HostRevoked)
    return D->HostLease.Token && UsbMaskAllInterrupts(D);
  if(D->InterruptMaskFault) return FALSE;
  if(Context && D->ColdStartPending) return UsbMaskResetInterrupt(Interrupt,D);
  if(!Context || !D->Online || D->Stopping || D->WaitingForVbus ||
      !D->Core.Initialized || D->Core.State!=MUSB_HOST_STATE_OPERATIONAL ||
      !(D->Core.PortStatus&MUSB_PORT_POWER)) {
    UsbReleasePortInterrupt(D);
    return TRUE;
  }
  // After the common group asserted with nothing enabled, leave the port
  // interrupt masked until a one-shot deadline or an earlier work item.
  if(D->IsrHoldoff) {
    D->IsrHoldoff=FALSE;
    D->IsrHoldoffUntil=UsbNow(NULL)+USB_ISR_HOLDOFF_US;
  }
  if(D->IsoPipeCount && !(D->Core.PortStatus&MUSB_PORT_SUSPEND)) {
    Desired|=USB_SOF_IRQ;
    for(ULONG N=MUSB_HOST_PIPE_FIRST_ENDPOINT;N<=MUSB_HOST_PIPE_LAST_ENDPOINT;++N) {
      USB_ISO_PIPE *Pipe=&D->IsoPipes[N];
      if(!Pipe->Fast) continue;
      if(Pipe->Pipe.EndpointAddress&USB_ENDPOINT_DIRECTION_MASK) Rx|=(USHORT)(1U<<N);
      else Tx|=(USHORT)(1U<<N);
    }
  }
  if(Tx) DesiredGroups|=USB_L1_TX;
  if(Rx) DesiredGroups|=USB_L1_RX;
  Current=READ_REGISTER_UCHAR(D->Registers+USB_REG_INTRUSBE);
  Groups=READ_REGISTER_ULONG(Mask);
  if((D->InterruptUnmasked && Current==Desired && Groups==DesiredGroups &&
      D->IsoTxInterrupts==Tx && D->IsoRxInterrupts==Rx) ||
      UsbNow(NULL)<D->IsrHoldoffUntil) return TRUE;
  // Preserve the observed SOF phase when only data interrupt masks change.
  if(Current && (!D->InterruptUnmasked || Current!=Desired) && !UsbMaskPortInterrupt(D)) return FALSE;
  if(!D->InterruptOwned) {
    D->SavedInterruptGroups=(UCHAR)(Groups&USB_L1_IRQ_GROUPS);
    D->InterruptOwned=TRUE;
  }
  if(UsbProgramIsoInterrupts(D,Tx,Rx)) WRITE_REGISTER_ULONG(Mask,DesiredGroups);
  if(READ_REGISTER_ULONG(Mask)==DesiredGroups && D->IsoTxInterrupts==Tx && D->IsoRxInterrupts==Rx) {
    if(Current!=Desired || !D->InterruptUnmasked) WRITE_REGISTER_UCHAR(D->Registers+USB_REG_INTRUSBE,Desired);
    if(READ_REGISTER_UCHAR(D->Registers+USB_REG_INTRUSBE)==Desired) {
      D->InterruptUnmasked=TRUE;
      return TRUE;
    }
  }
  (void)UsbMaskAllInterrupts(D);
  return FALSE;
}

/* EndpointLock also serializes the worker's rearm with D0 exit. The ISR
 * never takes this lock, and the DPC never takes the interrupt lock. */
static void UsbUpdatePortInterruptLocked(USB_CONTROLLER *D,BOOLEAN Enable) {
  if(D->InterruptReady)
    WdfInterruptSynchronize(D->Interrupt,UsbPortInterruptSync,Enable?D:NULL);
}

static BOOLEAN UsbMaskInterruptsBeforeConnect(USB_CONTROLLER *D) {
  BOOLEAN Masked;
  WdfSpinLockAcquire(D->EndpointLock);
  if(D->Stopping || D->LeavingD0) {
    WdfSpinLockRelease(D->EndpointLock);
    return FALSE;
  }
  Masked=D->InterruptReady?
      WdfInterruptSynchronize(D->Interrupt,UsbMaskResetInterrupt,D):
      UsbMaskResetInterrupt(D->Interrupt,D);
  WdfSpinLockRelease(D->EndpointLock);
  return Masked;
}

/* The line is level-triggered. Claim an enabled source that is asserting
 * and try to mask it. If read-back fails, keep polling without rearming.
 * The line can stay asserted when the hardware ignores the mask writes.
 * - Boot firmware can leave other level-1 sources enabled that nothing here
 *   acknowledges: the stock LK USB init writes L1INTM=0x2f, adding the QMU
 *   group. Only USB common and the enabled ISO data groups are owned.
 * - The USB common group asserts for INTRUSB & INTRUSBE (stock
 *   generic_interrupt services exactly that). An armed port event masks
 *   INTRUSBE and queues the DPC. SOF is acknowledged independently while
 *   isochronous pipes run, and schedules work once per USB frame. An
 *   unexpected enabled event is masked. The common group asserting with
 *   no enabled event pending
 *   drops the group itself, and the worker re-arms only after a holdoff.
 * - Nothing enabled asserting: unclaimed. A run of those masks every group
 *   and the USB common enables, in case the source hides behind them, and
 *   that interrupt is claimed: the GIC re-delivers a refused level line at
 *   once, so FALSE only ever means nothing was pending and nothing masked.
 * - No registers, or a URS host without its lease: the controller is not
 *   ours to touch. KMDF connects the line after the lease is taken in D0
 *   entry and disconnects it before the lease is returned in D0 exit. */
static BOOLEAN UsbPortIsr(WDFINTERRUPT Interrupt,ULONG MessageId) {
  USB_CONTROLLER *D=UsbControllerContext(WdfInterruptGetDevice(Interrupt));
  ULONG Status,Enabled,Active,Foreign,Owned=USB_L1_COMMON;
  UCHAR Pending;
  BOOLEAN Port=FALSE,Sof=FALSE,Data=FALSE;
  UNREFERENCED_PARAMETER(MessageId);
  if(!D->Registers || (D->UrsHost && !D->HostLease.Token)) return FALSE;
  Status=READ_REGISTER_ULONG((PULONG)(D->Registers+USB_REG_L1INTS));
  Enabled=READ_REGISTER_ULONG((PULONG)(D->Registers+USB_REG_L1INTM));
  Active=Status&Enabled;
  D->IsrLastStatus=Status;D->IsrLastMask=Enabled;
  if(D->UrsHost && D->HostRevoked) {
    if(Active) (void)UsbMaskAllInterrupts(D);
    return Active!=0;
  }
  if(!Active) {
    D->IsrUnclaimed++;
    if(D->InterruptMaskFault || ++D->IsrUnclaimedRun<USB_ISR_UNCLAIMED_LIMIT) return FALSE;
    D->IsrUnclaimedRun=0;D->IsrQuiesces++;
    (void)UsbMaskAllInterrupts(D);
    D->IsrHoldoff=TRUE;
    // Start the holdoff now, even if the next session check is 100 ms away.
    if(!D->InterruptMaskFault) WdfInterruptQueueDpcForIsr(Interrupt);
    return TRUE;
  }
  D->IsrUnclaimedRun=0;
  D->IsrClaims++;
  if(D->InterruptMaskFault) {
    // Retry a bounded mask if the hardware recovers. Keep the latch for D0.
    (void)UsbMaskAllInterrupts(D);
    return TRUE;
  }
  if(D->IsoTxInterrupts) Owned|=USB_L1_TX;
  if(D->IsoRxInterrupts) Owned|=USB_L1_RX;
  Foreign=Active&~Owned;
  if(Foreign) {
    D->IsrForeign++;
    if(D->InterruptOwned) D->SavedInterruptGroups&=(UCHAR)~Foreign;
    if(!UsbDropInterruptGroups(D,Foreign)) return TRUE;
  }
  if(Active&Owned&USB_L1_TX) {
    PUSHORT Register=(PUSHORT)(D->Registers+USB_REG_INTRTX);
    USHORT Tx=READ_REGISTER_USHORT(Register)&D->IsoTxInterrupts;
    if(Tx) {WRITE_REGISTER_USHORT(Register,Tx);Data=TRUE;}
    if(!Tx || (READ_REGISTER_USHORT(Register)&Tx)) {
      (void)UsbDropInterruptGroups(D,USB_L1_TX);
      D->IsrHoldoff=TRUE;
    }
  }
  if(Active&Owned&USB_L1_RX) {
    PUSHORT Register=(PUSHORT)(D->Registers+USB_REG_INTRRX);
    USHORT Rx=READ_REGISTER_USHORT(Register)&D->IsoRxInterrupts;
    if(Rx) {WRITE_REGISTER_USHORT(Register,Rx);Data=TRUE;}
    if(!Rx || (READ_REGISTER_USHORT(Register)&Rx)) {
      (void)UsbDropInterruptGroups(D,USB_L1_RX);
      D->IsrHoldoff=TRUE;
    }
  }
  if(!(Active&USB_L1_COMMON)) {
    if((Data || D->IsrHoldoff) && !D->InterruptMaskFault) WdfInterruptQueueDpcForIsr(Interrupt);
    return TRUE;
  }
  Pending=(UCHAR)(READ_REGISTER_UCHAR(D->Registers+USB_REG_INTRUSB)&
                  READ_REGISTER_UCHAR(D->Registers+USB_REG_INTRUSBE));
  Port=(BOOLEAN)(D->InterruptUnmasked && (Pending&USB_PORT_IRQ_MASK));
  if(Pending) {
    if(D->InterruptUnmasked && D->IsoPipeCount && (Pending&USB_SOF_IRQ)) {
      USHORT Frame=READ_REGISTER_USHORT((PUSHORT)(D->Registers+0x0c))&0x7ff;
      // SOF is W1C, independent of the port events the worker still owns.
      WRITE_REGISTER_UCHAR(D->Registers+USB_REG_INTRUSB,USB_SOF_IRQ);
      if(READ_REGISTER_UCHAR(D->Registers+USB_REG_INTRUSB)&USB_SOF_IRQ) {
        (void)UsbMaskPortInterrupt(D);
        D->IsrHoldoff=TRUE;
      } else {
        Sof=!D->IsoSofSeen || D->IsoLastSofFrame!=Frame;
        D->IsoLastSofFrame=Frame;D->IsoSofSeen=TRUE;
        if(D->IsoFastCount) {
          D->IsoSofUs=UsbNow(NULL);
          UsbIsoSofObserve(&D->IsoSofClock,Frame,D->IsoSofUs);
          Sof=TRUE;
        } else {
          RtlZeroMemory(&D->IsoSofClock,sizeof(D->IsoSofClock));
        }
      }
      Pending=(UCHAR)(Pending&~USB_SOF_IRQ);
    }
    if(Pending) (void)UsbMaskPortInterrupt(D);
    if((Port || Sof || Data || D->IsrHoldoff) && !D->InterruptMaskFault) WdfInterruptQueueDpcForIsr(Interrupt);
    return TRUE;
  }
  D->IsrSpurious++;
  D->InterruptUnmasked=FALSE;
  (void)UsbDropInterruptGroups(D,USB_L1_COMMON);
  D->IsrHoldoff=TRUE;
  if(!D->InterruptMaskFault) WdfInterruptQueueDpcForIsr(Interrupt);
  return TRUE;
}

static void UsbPortDpc(WDFINTERRUPT Interrupt,WDFOBJECT Device) {
  USB_CONTROLLER *D=UsbControllerContext((WDFDEVICE)Device);
  WdfSpinLockAcquire(D->EndpointLock);
  if(D->InterruptReady &&
      (!D->IsoFastCount || UsbFastIsoDpcLocked(D,Interrupt)))
    UsbScheduleLocked(D);
  WdfSpinLockRelease(D->EndpointLock);
}

static NTSTATUS UsbPortInterruptDisable(WDFINTERRUPT Interrupt,WDFDEVICE Device) {
  USB_CONTROLLER *D=UsbControllerContext(Device);
  UNREFERENCED_PARAMETER(Interrupt);
  UsbReleasePortInterrupt(D);
  if(D->UrsHost && D->HostLease.Token && D->InterruptMaskFault)
    return STATUS_IO_DEVICE_ERROR;
  return STATUS_SUCCESS;
}

static void UsbEnqueue(USB_CONTROLLER *D,USB_ENDPOINT *E,WDFREQUEST Request,USB_JOB Job,PURB Urb,WDFQUEUE Queue) {
  USB_REQUEST *R; NTSTATUS S=UsbNewRequest(D,E,Request,Job,Urb,&R);
  if(!NT_SUCCESS(S)) {
    if(Urb) Urb->UrbHeader.Status=USBD_STATUS_INSUFFICIENT_RESOURCES;
    UsbCompleteNow(Request,S); return;
  }
  WdfSpinLockAcquire(D->EndpointLock);
  if(D->Stopping || !D->Online || (E && (E->Dead || E->Stopped || !E->Device->Enabled))) {
    WdfSpinLockRelease(D->EndpointLock);
    UsbFinish(R,STATUS_DEVICE_NOT_READY,USBD_STATUS_DEVICE_GONE,0); return;
  }
  S=WdfRequestForwardToIoQueue(Request,Queue);
  if(NT_SUCCESS(S)) {
    // A request arriving during a worker pass (often a resubmission from a
    // completion) is served by another pass instead of the next timer tick.
    if(D->WorkerThread) InterlockedExchange(&D->WorkAgain,1);
    UsbScheduleLocked(D);
  }
  WdfSpinLockRelease(D->EndpointLock);
  if(!NT_SUCCESS(S)) UsbFinish(R,S,USBD_STATUS_CANCELED,0);
}
static void UsbCancel(WDFREQUEST Request) {
  USB_REQUEST *R=UsbRequest(Request);
  InterlockedExchange(&R->Cancelled,1);
  KeSetEvent(&R->CancelDone,IO_NO_INCREMENT,FALSE);
}
static void UsbQueuedCancel(WDFQUEUE Q,WDFREQUEST Request) {
  UNREFERENCED_PARAMETER(Q); UsbFinish(UsbRequest(Request),STATUS_CANCELLED,USBD_STATUS_CANCELED,0);
}
// Copy N bytes between B and the MDL chain starting Offset bytes into it.
static NTSTATUS UsbMdlCopyAt(PMDL M,ULONG Offset,PUCHAR B,ULONG N,BOOLEAN Input) {
  ULONG Done=0;
  while(M && Done<N) {
    ULONG K=MmGetMdlByteCount(M); PUCHAR V;
    if(Offset>=K) { Offset-=K; M=M->Next; continue; }
    V=MmGetSystemAddressForMdlSafe(M,NormalPagePriority|MdlMappingNoExecute);
    if(!V) return STATUS_INSUFFICIENT_RESOURCES;
    K-=Offset; if(K>N-Done) K=N-Done;
    if(Input) RtlCopyMemory(V+Offset,B+Done,K); else RtlCopyMemory(B+Done,V+Offset,K);
    Done+=K; Offset=0; M=M->Next;
  }
  return Done==N?STATUS_SUCCESS:STATUS_INVALID_BUFFER_SIZE;
}
static NTSTATUS UsbMdlCopy(PMDL M,PUCHAR B,ULONG N,BOOLEAN Input) {
  return UsbMdlCopyAt(M,0,B,N,Input);
}
static NTSTATUS UsbMdlProbe(PMDL M,ULONG N) {
  ULONG Done=0,Count=0;
  while(M && Done<N) {
    ULONG K=MmGetMdlByteCount(M);
    if(++Count>1024 || !MmGetSystemAddressForMdlSafe(M,NormalPagePriority|MdlMappingNoExecute)) return STATUS_INSUFFICIENT_RESOURCES;
    if(K>N-Done) K=N-Done;
    Done+=K;M=M->Next;
  }
  return Done==N?STATUS_SUCCESS:STATUS_INVALID_BUFFER_SIZE;
}
static unsigned UsbSpeed(USB_DEVICE *U) {
  return U->Speed==UsbLowSpeed?MUSB_SPEED_LOW:U->Speed==UsbHighSpeed?MUSB_SPEED_HIGH:MUSB_SPEED_FULL;
}
// RXINTERVAL NAK limit 2^(m-1): 32 microframes at high speed, 4 frames otherwise.
static UCHAR UsbBulkNakLimit(USB_DEVICE *U) {
  return U->Speed==UsbHighSpeed?6U:3U;
}
static NTSTATUS UsbRoute(USB_DEVICE *U,MUSB_HOST_ROUTE *R) {
  RtlZeroMemory(R,sizeof(*R));
  if(U->TtHub) {
    USB_DEVICE *H=UsbDeviceContext(U->TtHub); ULONG Depth=U->Path.TTHubDepth;
    if(!H->Address || H->Speed!=UsbHighSpeed || !Depth || Depth>=U->Path.PortPathDepth ||
       Depth>=MAX_USB_DEVICE_DEPTH || !U->Path.PortPath[Depth] || U->Path.PortPath[Depth]>127)
      return STATUS_DEVICE_CONFIGURATION_ERROR;
    R->HubAddress=H->Address; R->HubPort=(uint8_t)U->Path.PortPath[Depth]; R->MultiTt=H->MultiTt?1:0;
  }
  return STATUS_SUCCESS;
}
static BOOLEAN UsbUnmark(USB_REQUEST *R) {
  NTSTATUS S=WdfRequestUnmarkCancelable(R->Request);
  if(S==STATUS_CANCELLED) {
    KeWaitForSingleObject(&R->CancelDone,Executive,KernelMode,FALSE,NULL);
    return FALSE;
  }
  return NT_SUCCESS(S) && !R->Cancelled;
}
/* An endpoint in Diag: engine status << 24 | device address << 16 |
 * endpoint address << 8 | endpoint type (0 for EP0, without a direction). */
static ULONG UsbEpId(const USB_ENDPOINT *E,MUSB_STATUS Engine) {
  ULONG Id=((ULONG)Engine&0xfU)<<24;
  if(E) Id|=((ULONG)(E->Device?E->Device->Address:0U)<<16)|((ULONG)E->Address<<8)|E->Type;
  return Id;
}
/* LastPipeFault = site << 28 | UsbEpId: 1 closing a pipe, 2 retiring an
 * isochronous pipe (no endpoint or status), 3 a pipe receive, 4 opening a
 * pipe, 5 a fault with no URB waiting. */
static void UsbPipeFault(USB_CONTROLLER *D,ULONG Site,const USB_ENDPOINT *E,MUSB_STATUS Engine) {
  D->Stats.PipeFaults++;
  D->Stats.LastPipeFault=(Site<<28)|UsbEpId(E,Engine);
}
static ULONG UsbInterruptTimeoutMs(const USB_ENDPOINT *E,ULONG Length) {
  ULONGLONG Packets,TimeoutUs,TimeoutMs;
  if(!E || !E->MaximumPacket || !E->PollUs || !Length) return 0;
  Packets=((ULONGLONG)Length+E->MaximumPacket-1U)/E->MaximumPacket;
  TimeoutUs=E->PollUs*(Packets+1U)+1000U;
  TimeoutMs=(TimeoutUs+999U)/1000U;
  /* The core clamps a single transfer to one minute. Refuse larger interrupt
   * URBs before touching hardware instead of reporting a misleading short read. */
  return (TimeoutMs==0U || TimeoutMs>60000U)?0U:(ULONG)TimeoutMs;
}

static void UsbRunTransfer(USB_CONTROLLER *D,USB_ENDPOINT *E,USB_REQUEST *R) {
  PURB U=R->Urb; ULONG Length=0,Flags=0,Timeout;
  PUCHAR Direct=NULL,Data=NULL;
  PMDL Mdl=NULL; MUSB_HOST_ROUTE Route; MUSB_STATUS Engine=MusbInvalid;
  uint32_t Done=0,TransferOffset=0,TransferLength=0,BytesDone=0;
  NTSTATUS S=STATUS_INVALID_PARAMETER; USBD_STATUS Us=USBD_STATUS_INVALID_PARAMETER;
  BOOLEAN Input=FALSE,Marked=FALSE,Retry=FALSE,Sliced=FALSE;
  uint8_t TransferType=0,TransferInterval=0,Toggle; ULONG Epoch; ULONGLONG Started,Elapsed;
  if(!U || U->UrbHeader.Length<sizeof(struct _URB_BULK_OR_INTERRUPT_TRANSFER) ||
      U->UrbHeader.Function!=URB_FUNCTION_BULK_OR_INTERRUPT_TRANSFER) goto Finish;
  Length=U->UrbBulkOrInterruptTransfer.TransferBufferLength; Flags=U->UrbBulkOrInterruptTransfer.TransferFlags;
  Direct=U->UrbBulkOrInterruptTransfer.TransferBuffer; Mdl=U->UrbBulkOrInterruptTransfer.TransferBufferMDL;
  Input=(Flags&USBD_TRANSFER_DIRECTION_IN)!=0;
  if(Length>USB_MAX_TRANSFER || (Length && !Direct && !Mdl) ||
      Input!=((E->Address&USB_ENDPOINT_DIRECTION_MASK)!=0)) goto Finish;
  if(E->Type==USB_ENDPOINT_TYPE_INTERRUPT && Input) {
    if(R->Bytes>Length) {S=STATUS_DATA_ERROR;Us=USBD_STATUS_INTERNAL_HC_ERROR;goto Finish;}
    TransferOffset=R->Bytes;
    BytesDone=TransferOffset;
    // The core services one interrupt packet per poll. Keep each worker
    // invocation bounded and carry a full packet into the next poll tick.
    Timeout=UsbInterruptTimeoutMs(E,E->MaximumPacket);
    if(!Timeout) { S=STATUS_NOT_SUPPORTED;Us=USBD_STATUS_INVALID_PARAMETER;goto Finish; }
    if(Timeout>USB_INTERRUPT_POLL_SLICE_MS) Timeout=USB_INTERRUPT_POLL_SLICE_MS;
    TransferType=MUSB_TRANSFER_INTERRUPT_POLL; TransferInterval=1;
  } else {
    ULONG Slice=(ULONG)E->MaximumPacket*USB_DATA_SLICE_PACKETS;
    if(R->Bytes>Length) {S=STATUS_DATA_ERROR;Us=USBD_STATUS_INTERNAL_HC_ERROR;goto Finish;}
    Sliced=TRUE;
    TransferOffset=R->Bytes;
    BytesDone=TransferOffset;
    if(E->Type==USB_ENDPOINT_TYPE_BULK && Input) {
      TransferType=MUSB_TRANSFER_BULK_NAK_YIELD;
      TransferInterval=UsbBulkNakLimit(E->Device);
      Timeout=USB_BULK_IN_FAULT_MS;
    } else {
      TransferType=E->Type;
      // TXINTERVAL is a NAK limit for bulk; a bulk bInterval is only a NAK
      // rate hint. Linux programs 0 (no limit), as for bulk IN pipes.
      TransferInterval=E->Type==USB_ENDPOINT_TYPE_BULK?0U:E->Interval;
      Timeout=USB_DATA_OUT_SLICE_MS;
      /* A NAKing interrupt OUT endpoint is asked again at its next poll
       * (NextPoll below): one slice waits for at most two of its intervals. */
      if(E->Type==USB_ENDPOINT_TYPE_INTERRUPT) {
        ULONG Poll=UsbInterruptTimeoutMs(E,E->MaximumPacket);
        if(Poll && Poll<Timeout) Timeout=Poll;
      }
    }
    TransferLength=Length-TransferOffset;
    if(TransferLength>Slice) TransferLength=Slice;
  }
  if(!Sliced) TransferLength=Length-TransferOffset;
  if(!E->Device->Enabled || !D->Online || D->WaitingForVbus ||
      D->Core.PortPowerLost || E->Stopped || E->Dead) {
    S=STATUS_DEVICE_NOT_CONNECTED; Us=USBD_STATUS_DEVICE_GONE; goto Finish;
  }
  S=UsbRoute(E->Device,&Route); if(!NT_SUCCESS(S)) goto Finish;
  if(Mdl && Length) {S=UsbMdlProbe(Mdl,Length);if(!NT_SUCCESS(S)) goto Finish;}
  // The bounce buffer covers this pass only, at TransferOffset in the URB.
  if(TransferLength) {
    Data=ExAllocatePool2(POOL_FLAG_NON_PAGED,TransferLength,USB_TAG);
    if(!Data) { S=STATUS_INSUFFICIENT_RESOURCES;Us=USBD_STATUS_INSUFFICIENT_RESOURCES;goto Finish; }
    if(!Input) {
      if(Mdl) S=UsbMdlCopyAt(Mdl,TransferOffset,Data,TransferLength,FALSE);
      else { RtlCopyMemory(Data,Direct+TransferOffset,TransferLength); S=STATUS_SUCCESS; }
      if(!NT_SUCCESS(S)) goto Finish;
    }
  }
  S=WdfRequestMarkCancelableEx(R->Request,UsbCancel);
  if(!NT_SUCCESS(S)) { S=STATUS_CANCELLED; Us=USBD_STATUS_CANCELED; goto Finish; }
  Marked=TRUE; D->Active=R; D->ActiveEndpoint=E;
  WdfSpinLockAcquire(D->EndpointLock);Toggle=E->Toggle;Epoch=E->PipeEpoch;WdfSpinLockRelease(D->EndpointLock);
  Started=UsbNow(NULL);
  Engine=MusbHostDataTransferRouted(&D->Core,TransferType,E->Device->Address,E->Address,
      UsbSpeed(E->Device),E->MaximumPacket,TransferInterval,Data,TransferLength,
      &Toggle,Timeout,&Route,&Done);
  Elapsed=UsbNow(NULL)-Started;
  // An endpoint reset during the slice wins: the next one starts with DATA0.
  WdfSpinLockAcquire(D->EndpointLock);if(E->PipeEpoch==Epoch) E->Toggle=Toggle&1U;WdfSpinLockRelease(D->EndpointLock);
  if(Elapsed>D->Stats.MaxXferUs) { D->Stats.MaxXferUs=Elapsed; D->Stats.MaxXferId=UsbEpId(E,Engine); }
  D->Active=NULL; D->ActiveEndpoint=NULL;
  S=UsbStatus(Engine,&Us);
  if(Done>TransferLength) { Done=0; S=STATUS_DATA_ERROR;Us=USBD_STATUS_DATA_OVERRUN; }
  BytesDone=TransferOffset+Done;
  if(Done) D->PassProgress=D->PassData=TRUE;
  if(Input && Done) {
    NTSTATUS Copy;
    if(Mdl) Copy=UsbMdlCopyAt(Mdl,TransferOffset,Data,Done,TRUE);
    else {RtlCopyMemory(Direct+TransferOffset,Data,Done);Copy=STATUS_SUCCESS;}
    if(!NT_SUCCESS(Copy)) {S=Copy;Us=USBD_STATUS_INSUFFICIENT_RESOURCES;BytesDone=0;Done=0;Engine=MusbIoError;}
  }
  if(Sliced) {
    /* Continue after a slice that ran out of time or of its packet budget.
     * A short IN packet, or the whole length, completes the URB. A
     * zero-length URB waits for its one packet like any other bulk URB. */
    BOOLEAN More=(Engine==MusbTimeout && (BytesDone<Length || !Length)) ||
        (Engine==MusbOk && BytesDone<Length && Done==TransferLength && TransferLength);
    Retry=More && !E->Stopped && !D->Stopping;
    if(Retry && Engine==MusbTimeout && !Done) E->NextPoll=UsbNow(NULL)+USB_BULK_IDLE_US;
    // An endpoint stop ends an unfinished URB; it never completes as success.
    if(More && !Retry) { S=STATUS_CANCELLED; Us=USBD_STATUS_CANCELED; }
  } else {
    Retry=E->Type==USB_ENDPOINT_TYPE_INTERRUPT && Input && !E->Stopped && !D->Stopping &&
        ((Engine==MusbTimeout && Done==0U) ||
         (Engine==MusbOk && Done==E->MaximumPacket && BytesDone<Length));
  }
  if(Retry) R->Bytes=BytesDone;
  if(!UsbUnmark(R)) { S=STATUS_CANCELLED; Us=USBD_STATUS_CANCELED; Retry=FALSE; }
  Marked=FALSE;
  if(NT_SUCCESS(S) && Input && BytesDone<Length && !(Flags&USBD_SHORT_TRANSFER_OK)) {
    S=STATUS_DEVICE_DATA_ERROR; Us=USBD_STATUS_ERROR_SHORT_TRANSFER;
  }
Finish:
  if(Marked && !UsbUnmark(R)) { S=STATUS_CANCELLED;Us=USBD_STATUS_CANCELED;Retry=FALSE; }
  if(Data) ExFreePoolWithTag(Data,USB_TAG);
  if(E->Type==USB_ENDPOINT_TYPE_INTERRUPT) E->NextPoll=UsbNow(NULL)+E->PollUs;
  if(Retry) {
    R->Cancelled=0; KeClearEvent(&R->CancelDone);
    S=WdfRequestRequeue(R->Request);
    if(NT_SUCCESS(S)) return;
    Us=USBD_STATUS_CANCELED;
  }
  // A completed URB is usually followed by the client's next one.
  D->PassProgress=TRUE;
  UsbFinish(R,S,Us,BytesDone);
}
/* Control transfers. EP0 takes them one at a time, as musb_h_ep0_irq does.
 * Each is served in steps, so a device that answers NAK for as long as its
 * timeout allows holds neither the worker nor the other endpoints. */
static void UsbReleaseControl(USB_CONTROLLER *D,BOOLEAN Hardware) {
  USB_CONTROL *C=&D->Control;
  if(!C->Request) return;
  if(Hardware && D->Registers && D->Core.Initialized) (void)MusbHostControlAbort(&D->Core);
  if(C->Transfer.Data) ExFreePoolWithTag(C->Transfer.Data,USB_TAG);
  WdfObjectDereference(C->Request->Request);
  if(C->Owner) WdfObjectDereference(C->Owner->Handle);
  RtlZeroMemory(C,sizeof(*C));
}
/* Send R's SETUP packet through the default endpoint E. EP0 owns Data now. */
static MUSB_STATUS UsbStartControl(USB_CONTROLLER *D,USB_ENDPOINT *E,USB_REQUEST *R,UCHAR Address,
                                   const UCHAR *Setup,PUCHAR Data,ULONG Length,ULONG TimeoutMs) {
  USB_CONTROL *C=&D->Control; MUSB_HOST_CONTROL *T=&C->Transfer; MUSB_STATUS Engine=MusbInvalid;
  C->Request=R;C->Owner=R->Endpoint;
  WdfObjectReference(R->Request);
  if(C->Owner) WdfObjectReference(C->Owner->Handle);
  RtlCopyMemory(T->Setup,Setup,sizeof(T->Setup));
  T->DeviceAddress=Address;T->DeviceSpeed=(uint8_t)UsbSpeed(E->Device);
  T->MaximumPacketLength=(uint8_t)E->MaximumPacket;T->Data=Data;T->DataCapacity=Length;
  C->Started=UsbNow(NULL);
  C->Deadline=TimeoutMs?C->Started+(ULONGLONG)TimeoutMs*1000U:0;
  if(NT_SUCCESS(UsbRoute(E->Device,&T->Route))) Engine=MusbHostControlStart(&D->Core,T);
  if(Engine==MusbOk) R->Started=TRUE;
  else UsbReleaseControl(D,FALSE);
  return Engine;
}
/* MusbBusy: the transfer goes on. Any other result has left EP0 idle. */
static MUSB_STATUS UsbStepControl(USB_CONTROLLER *D) {
  USB_CONTROL *C=&D->Control; MUSB_STATUS Engine; ULONGLONG Now;
  const uint32_t Packets=C->Transfer.Packets,Actual=C->Transfer.Actual;
  D->ActiveEndpoint=C->Owner;
  Engine=MusbHostControlContinue(&D->Core,&C->Transfer);
  D->ActiveEndpoint=NULL;
  if(C->Transfer.Packets!=Packets) D->PassProgress=TRUE;
  if(C->Transfer.Actual!=Actual) D->PassData=TRUE;
  Now=UsbNow(NULL);
  if(Engine==MusbBusy && C->Deadline && Now>=C->Deadline) {
    (void)MusbHostControlAbort(&D->Core);Engine=MusbTimeout;
  }
  if(Engine!=MusbBusy && Now-C->Started>D->Stats.MaxXferUs) {
    D->Stats.MaxXferUs=Now-C->Started;D->Stats.MaxXferId=UsbEpId(C->Owner,Engine);
  }
  return Engine;
}
/* One step of the control URB at the head of E's queue. */
static void UsbRunControl(USB_CONTROLLER *D,USB_ENDPOINT *E,USB_REQUEST *R) {
  USB_CONTROL *C=&D->Control; PURB U=R->Urb; PUCHAR Direct,Data=NULL; PMDL Mdl; const UCHAR *Setup;
  ULONG Size,Flags,Length,Done=0,Timeout=5000; /* USB 2.0 9.2.6.1: upper limit for any request */
  NTSTATUS S=STATUS_INVALID_PARAMETER; USBD_STATUS Us=USBD_STATUS_INVALID_PARAMETER;
  MUSB_STATUS Engine=MusbCancelled; BOOLEAN Input;
  // The queue returned another request: the one on EP0 was cancelled.
  if(C->Request!=R) UsbReleaseControl(D,TRUE);
  if(!U || U->UrbHeader.Length<sizeof(struct _URB_HEADER)) goto Finish;
  if(U->UrbHeader.Function==URB_FUNCTION_CONTROL_TRANSFER &&
      U->UrbHeader.Length>=sizeof(struct _URB_CONTROL_TRANSFER)) {
    Size=U->UrbControlTransfer.TransferBufferLength; Flags=U->UrbControlTransfer.TransferFlags;
    Direct=U->UrbControlTransfer.TransferBuffer; Mdl=U->UrbControlTransfer.TransferBufferMDL; Setup=U->UrbControlTransfer.SetupPacket;
  } else if(U->UrbHeader.Function==URB_FUNCTION_CONTROL_TRANSFER_EX &&
      U->UrbHeader.Length>=sizeof(struct _URB_CONTROL_TRANSFER_EX)) {
    Size=U->UrbControlTransferEx.TransferBufferLength; Flags=U->UrbControlTransferEx.TransferFlags;
    Direct=U->UrbControlTransferEx.TransferBuffer; Mdl=U->UrbControlTransferEx.TransferBufferMDL; Setup=U->UrbControlTransferEx.SetupPacket;
    Timeout=U->UrbControlTransferEx.Timeout; // milliseconds, 0 for none
  } else goto Finish;
  Length=(ULONG)Setup[6]|((ULONG)Setup[7]<<8);Input=(Setup[0]&0x80)!=0;
  // WDK: USBD_TRANSFER_DIRECTION_IN is optional for control URBs; Setup[0]
  // bit 7 is authoritative, and TransferBufferLength may exceed wLength.
  if(Size>USB_MAX_TRANSFER || Length>Size || (Length && !Direct && !Mdl) ||
      (Length && !Input && (Flags&USBD_TRANSFER_DIRECTION_IN))) goto Finish;
  if(!C->Request) {
    if(R->Started || !E->Device->Enabled || !D->Online || D->WaitingForVbus ||
        D->Core.PortPowerLost || E->Stopped || E->Dead) {
      S=STATUS_DEVICE_NOT_CONNECTED; Us=USBD_STATUS_DEVICE_GONE; goto Finish;
    }
    if(Length) {
      if(Mdl) {S=UsbMdlProbe(Mdl,Length);if(!NT_SUCCESS(S)) goto Finish;}
      Data=ExAllocatePool2(POOL_FLAG_NON_PAGED,Length,USB_TAG);
      if(!Data) { S=STATUS_INSUFFICIENT_RESOURCES;Us=USBD_STATUS_INSUFFICIENT_RESOURCES;goto Finish; }
      if(!Input && !Mdl) RtlCopyMemory(Data,Direct,Length);
      else if(!Input) {
        S=UsbMdlCopy(Mdl,Data,Length,FALSE);
        if(!NT_SUCCESS(S)) {ExFreePoolWithTag(Data,USB_TAG);goto Finish;}
      }
    }
    Engine=UsbStartControl(D,E,R,E->Device->Address,Setup,Data,Length,Timeout);
  } else Engine=MusbOk;
  if(Engine==MusbOk) Engine=UsbStepControl(D);
  if(Engine==MusbBusy) {
    if(NT_SUCCESS(WdfRequestRequeue(R->Request))) return;
    Engine=MusbCancelled;
  }
  S=UsbStatus(Engine,&Us);
  Done=C->Transfer.Actual;
  if(Input && Done) {
    NTSTATUS Copy=STATUS_SUCCESS;
    if(Mdl) Copy=UsbMdlCopy(Mdl,C->Transfer.Data,Done,TRUE);else RtlCopyMemory(Direct,C->Transfer.Data,Done);
    if(!NT_SUCCESS(Copy)) {S=Copy;Us=USBD_STATUS_INSUFFICIENT_RESOURCES;Done=0;}
  }
  if(NT_SUCCESS(S) && Input && Done<Length && !(Flags&USBD_SHORT_TRANSFER_OK)) {
    S=STATUS_DEVICE_DATA_ERROR; Us=USBD_STATUS_ERROR_SHORT_TRANSFER;
  }
Finish:
  UsbReleaseControl(D,Engine==MusbCancelled);
  // A completed URB is usually followed by the client's next one.
  D->PassProgress=TRUE;
  UsbFinish(R,S,Us,Done);
}
static void UsbServiceControl(USB_CONTROLLER *D,USB_ENDPOINT *E) {
  WDFREQUEST Request;
  if(D->Control.Request?D->Control.Owner!=E:D->AddressWaiting) return;
  if(NT_SUCCESS(WdfIoQueueRetrieveNextRequest(E->Pending,&Request))) UsbRunControl(D,E,UsbRequest(Request));
}
/* IN pipes. The old scheme polled every interrupt IN endpoint through EP1 in
 * software: a 3 ms slice of busy waiting plus a 1.25 ms stop for each idle
 * poll, one endpoint at a time, so an idle keyboard of three interfaces held
 * the worker (and a processor) about 13 ms out of every 14 ms, the stick got
 * one slice per round, and between its slices a keyboard endpoint was not
 * polled at all. A pipe is armed once and the controller polls it at the
 * descriptor interval, through the hub TT if needed, while the worker does
 * other work; the worker reads a packet only when RXPKTRDY says one is there. */
/* URBs of E still waiting for data (admitted and not yet finished). */
static BOOLEAN UsbWaiting(const USB_ENDPOINT *E) {
  return E->Inflight-E->Completing>0;
}
static BOOLEAN UsbCurrentFrame(USB_CONTROLLER *D,ULONG *Frame) {
  BOOLEAN Ready;
  WdfSpinLockAcquire(D->EndpointLock);
  Ready=D->Online && !D->Stopping && !D->WaitingForVbus && D->Registers &&
      !(D->Core.PortStatus&MUSB_PORT_SUSPEND);
  if(Ready) {
    USHORT Raw=READ_REGISTER_USHORT((PUSHORT)(D->Registers+0x0c))&0x7ff;
    *Frame=UsbIsoSampleFrame(&D->FrameClock,Raw,UsbNow(NULL));
  }
  WdfSpinLockRelease(D->EndpointLock);
  return Ready;
}
static ULONG UsbPipeSettleUs(const USB_PIPE *P) {
  return P->Pipe.DeviceSpeed==MUSB_SPEED_HIGH?USB_PIPE_SETTLE_HS_US:USB_PIPE_SETTLE_FS_US;
}
static BOOLEAN UsbPipesLive(USB_CONTROLLER *D) {
  return D->Online && !D->Stopping && !D->WaitingForVbus && !D->SessionRestart &&
      D->Registers && D->Core.Initialized && D->Core.State==MUSB_HOST_STATE_OPERATIONAL &&
      !D->Core.PortPowerLost &&
      (D->Core.PortStatus&(MUSB_PORT_POWER|MUSB_PORT_ENABLE))==(MUSB_PORT_POWER|MUSB_PORT_ENABLE);
}
/* Mirror the hardware toggle unless the endpoint was reset meanwhile. */
static void UsbPipeToggle(USB_CONTROLLER *D,USB_ENDPOINT *E,const USB_PIPE *P,uint8_t Toggle) {
  WdfSpinLockAcquire(D->EndpointLock);
  if(E->PipeEpoch==P->Epoch) E->Toggle=(UCHAR)(Toggle&1U);
  WdfSpinLockRelease(D->EndpointLock);
}
static void UsbReleasePipe(USB_CONTROLLER *D,USB_PIPE *P,BOOLEAN Hardware) {
  USB_ENDPOINT *E=P->Owner; uint8_t Toggle=0,Landed=0; BOOLEAN Known=FALSE;
  if(!E) return;
  if(Hardware && P->Open && D->Registers && D->Core.Initialized) {
    BOOLEAN Live=UsbPipesLive(D) && !(D->Core.PortStatus&MUSB_PORT_SUSPEND);
    MUSB_STATUS Closed;
    // A packet that lands while stopping is flushed with the endpoint;
    // the toggle read afterwards accounts for it.
    Known=MusbHostInPipeStop(&D->Core,&P->Pipe,Live?UsbPipeSettleUs(P):0U,&Toggle,&Landed)==MusbOk;
    Closed=MusbHostInPipeClose(&D->Core,&P->Pipe,&Toggle);
    if(Closed!=MusbOk) {Known=FALSE;UsbPipeFault(D,1U,E,Closed);}
  }
  if(Known) UsbPipeToggle(D,E,P,Toggle);
  E->Pipe=0;
  D->Stats.PipeMask&=~(1UL<<P->Pipe.HwEndpoint);
  RtlZeroMemory(P,sizeof(*P));
  WdfObjectDereference(E->Handle);
}
static BOOLEAN UsbRetireIsoPipe(USB_CONTROLLER *D,USB_ISO_PIPE *P,BOOLEAN Hardware) {
  ULONG Mask=P->Fifo.Mask;
  if(Hardware && D->Registers && D->Core.Initialized &&
      MusbHostIsoStop(&D->Core,&P->Pipe)!=MusbOk) goto Retry;
  if(Hardware && P->Fifo.Dirty &&
      (!D->Registers || !D->Core.Initialized ||
       UsbIsoFifoRestore(&D->Core.Io,&P->Fifo)!=MusbOk)) goto Retry;
  D->IsoFifoMask&=~Mask;
  RtlZeroMemory(P,sizeof(*P));
  return TRUE;
Retry:
  P->Faulted=TRUE;P->RetryAt=UsbNow(NULL)+20000U;
  UsbPipeFault(D,2U,NULL,MusbOk);
  return FALSE;
}
static void UsbReleaseIsoPipe(USB_CONTROLLER *D,USB_ISO_PIPE *P,BOOLEAN Hardware) {
  USB_ENDPOINT *E=P->Owner;
  BOOLEAN Retired;
  USB_FAST_ISO_PIPE *Fast;
  if(!E) return;
  // Detach the batches under the DPC's lock before flushing the hardware.
  WdfSpinLockAcquire(D->EndpointLock);
  Fast=P->Fast;P->Fast=NULL;
  if(Fast) InterlockedDecrement(&D->IsoFastCount);
  WdfSpinLockRelease(D->EndpointLock);
  if(Fast) {
    for(ULONG I=0;I<USB_ISO_BATCH_COUNT;++I)
      if(Fast->Batches[I].Request) WdfObjectDereference(Fast->Batches[I].Request->Request);
    ExFreePoolWithTag(Fast,USB_TAG);
  }
  Retired=UsbRetireIsoPipe(D,P,Hardware);
  if(!Retired) {
    P->ArmedId=0;
    // A live pipe holds endpoint abort/purge completion until it retires.
    if(UsbPipesLive(D)) return;
    P->Owner=NULL;
  }
  WdfSpinLockAcquire(D->EndpointLock);
  E->Pipe=0;
  WdfSpinLockRelease(D->EndpointLock);
  InterlockedDecrement(&D->IsoPipeCount);
  UsbMaybeStopComplete(E);
  WdfObjectDereference(E->Handle);
}
static void UsbReleasePipes(USB_CONTROLLER *D,BOOLEAN Hardware) {
  UsbReleaseControl(D,Hardware);
  for(ULONG N=MUSB_HOST_PIPE_FIRST_ENDPOINT;N<=MUSB_HOST_PIPE_LAST_ENDPOINT;N++) {
    if(D->Pipes[N].Owner) UsbReleasePipe(D,&D->Pipes[N],Hardware);
    if(D->IsoPipes[N].Owner) UsbReleaseIsoPipe(D,&D->IsoPipes[N],Hardware);
    else if(D->IsoPipes[N].Faulted) UsbRetireIsoPipe(D,&D->IsoPipes[N],Hardware);
  }
}
/* A pipe, or the transfer on EP0, outlives nothing it was programmed for: the
 * endpoint stopping or being reset, its device losing its address, the port or
 * the controller; nor does the transfer outlive its request. */
static void UsbAuditPipes(USB_CONTROLLER *D) {
  BOOLEAN Live=UsbPipesLive(D);
  USB_CONTROL *C=&D->Control;
  if(C->Request) {
    BOOLEAN Valid=Live && !C->Request->Completed;
    if(Valid && C->Owner) {
      USB_ENDPOINT *E=C->Owner;
      WdfSpinLockAcquire(D->EndpointLock);
      Valid=!E->Dead && !E->Stopped && E->Device->Enabled && E->Device->Address==C->Transfer.DeviceAddress;
      WdfSpinLockRelease(D->EndpointLock);
    }
    if(!Valid) UsbReleaseControl(D,TRUE);
  }
  for(ULONG N=MUSB_HOST_PIPE_FIRST_ENDPOINT;N<=MUSB_HOST_PIPE_LAST_ENDPOINT;N++) {
    USB_PIPE *P=&D->Pipes[N]; USB_ENDPOINT *E=P->Owner; BOOLEAN Valid;
    USB_ISO_PIPE *Iso=&D->IsoPipes[N];
    if(Iso->Owner) {
      USB_ENDPOINT *Owner=Iso->Owner;
      WdfSpinLockAcquire(D->EndpointLock);
      Valid=Live && !Owner->Dead && !Owner->Stopped && Owner->Device->Enabled &&
          Owner->PipeEpoch==Iso->Epoch && Owner->Device->Address==Iso->Pipe.DeviceAddress &&
          Iso->Generation==D->PipeGeneration;
      if(!Valid) Owner->IsoTimelineValid=FALSE;
      WdfSpinLockRelease(D->EndpointLock);
      if((!Valid || Iso->Faulted) && (!Iso->Faulted || !Live || UsbNow(NULL)>=Iso->RetryAt))
        UsbReleaseIsoPipe(D,Iso,TRUE);
    } else if(Iso->Faulted && Live && UsbNow(NULL)>=Iso->RetryAt) {
      UsbRetireIsoPipe(D,Iso,TRUE);
    }
    if(!E) continue;
    WdfSpinLockAcquire(D->EndpointLock);
    Valid=Live && !E->Dead && !E->Stopped && E->Device->Enabled &&
        E->PipeEpoch==P->Epoch && E->Device->Address==P->Pipe.DeviceAddress &&
        P->Generation==D->PipeGeneration;
    WdfSpinLockRelease(D->EndpointLock);
    if(!Valid) UsbReleasePipe(D,P,P->Generation==D->PipeGeneration);
  }
}
static USB_PIPE *UsbPipeFor(USB_CONTROLLER *D,USB_ENDPOINT *E) {
  MUSB_HOST_ROUTE Route; USB_PIPE *P=NULL; ULONG I,N=0;
  const ULONG Count=MUSB_HOST_PIPE_LAST_ENDPOINT-MUSB_HOST_PIPE_FIRST_ENDPOINT+1U;
  if(E->Pipe) return &D->Pipes[E->Pipe];
  if((E->Type!=USB_ENDPOINT_TYPE_INTERRUPT && E->Type!=USB_ENDPOINT_TYPE_BULK) ||
      !(E->Address&USB_ENDPOINT_DIRECTION_MASK) || !UsbWaiting(E) || !E->Device->Address ||
      !UsbPipesLive(D) || !NT_SUCCESS(UsbRoute(E->Device,&Route)))
    return NULL;
  for(I=0;I<Count && !P;I++) {
    // Small packets take EP8 (64-byte FIFO) first, then the top; 512-byte
    // bulk packets fill from EP2 up.
    N=E->MaximumPacket<=MUSB_HOST_PIPE_SMALL_FIFO_BYTES?
        MUSB_HOST_PIPE_LAST_ENDPOINT-I:MUSB_HOST_PIPE_FIRST_ENDPOINT+I;
    if(N==MUSB_HOST_PIPE_SMALL_ENDPOINT && E->MaximumPacket>MUSB_HOST_PIPE_SMALL_FIFO_BYTES) continue;
    if(!(D->IsoFifoMask&(1UL<<N)) &&
        !D->Pipes[N].Owner && !D->IsoPipes[N].Owner && !D->IsoPipes[N].Faulted)
      P=&D->Pipes[N];
  }
  if(!P) {
    if(!E->PipeRefused) {E->PipeRefused=TRUE;D->Stats.PipeRefusals++;}
    return NULL;
  }
  RtlZeroMemory(P,sizeof(*P));
  P->Pipe.HwEndpoint=(uint8_t)N;
  P->Pipe.TransferType=E->Type==USB_ENDPOINT_TYPE_INTERRUPT?MUSB_TRANSFER_INTERRUPT:MUSB_TRANSFER_BULK;
  P->Pipe.DeviceAddress=E->Device->Address;
  P->Pipe.EndpointAddress=E->Address;
  P->Pipe.DeviceSpeed=(uint8_t)UsbSpeed(E->Device);
  P->Pipe.Interval=E->Type==USB_ENDPOINT_TYPE_INTERRUPT?E->Interval:0U;
  P->Pipe.MaximumPacketLength=E->MaximumPacket;
  P->Pipe.Route=Route;
  WdfSpinLockAcquire(D->EndpointLock);P->Epoch=E->PipeEpoch;WdfSpinLockRelease(D->EndpointLock);
  P->Generation=D->PipeGeneration;
  WdfObjectReference(E->Handle);
  P->Owner=E;E->Pipe=(UCHAR)N;
  D->Stats.PipeMask|=1UL<<N;
  return P;
}
/* Serve one URB from the packet(s) waiting in a pipe. Like UsbRunTransfer,
 * a URB that wants more goes back to the head of its queue with R->Bytes. */
static void UsbRunPipeTransfer(USB_CONTROLLER *D,USB_ENDPOINT *E,USB_REQUEST *R,USB_PIPE *P) {
  PURB U=R->Urb; ULONG Length=0,Flags=0,Chunk=0,Offset=R->Bytes,Packets,BytesDone=R->Bytes;
  PUCHAR Direct=NULL,Data=NULL; PMDL Mdl=NULL; MUSB_STATUS Engine;
  NTSTATUS S=STATUS_INVALID_PARAMETER; USBD_STATUS Us=USBD_STATUS_INVALID_PARAMETER;
  uint32_t Done=0; uint8_t Toggle=E->Toggle,Ended=0; BOOLEAN Retry=FALSE;
  if(!U || U->UrbHeader.Length<sizeof(struct _URB_BULK_OR_INTERRUPT_TRANSFER) ||
      U->UrbHeader.Function!=URB_FUNCTION_BULK_OR_INTERRUPT_TRANSFER) goto Finish;
  Length=U->UrbBulkOrInterruptTransfer.TransferBufferLength;
  Flags=U->UrbBulkOrInterruptTransfer.TransferFlags;
  Direct=U->UrbBulkOrInterruptTransfer.TransferBuffer;
  Mdl=U->UrbBulkOrInterruptTransfer.TransferBufferMDL;
  if(Length>USB_MAX_TRANSFER || (Length && !Direct && !Mdl) || !(Flags&USBD_TRANSFER_DIRECTION_IN)) goto Finish;
  if(Offset>Length) {S=STATUS_DATA_ERROR;Us=USBD_STATUS_INTERNAL_HC_ERROR;goto Finish;}
  if(Mdl && Length) {S=UsbMdlProbe(Mdl,Length);if(!NT_SUCCESS(S)) goto Finish;}
  Packets=E->Type==USB_ENDPOINT_TYPE_INTERRUPT?1U:USB_PIPE_SLICE_PACKETS;
  Chunk=Length-Offset;
  if(Chunk>Packets*E->MaximumPacket) Chunk=Packets*E->MaximumPacket;
  if(Chunk) {
    Data=ExAllocatePool2(POOL_FLAG_NON_PAGED,Chunk,USB_TAG);
    if(!Data) {S=STATUS_INSUFFICIENT_RESOURCES;Us=USBD_STATUS_INSUFFICIENT_RESOURCES;goto Finish;}
  }
  Engine=MusbHostInPipeReceive(&D->Core,&P->Pipe,Data,Chunk,Packets,&Done,&Toggle,&Ended);
  UsbPipeToggle(D,E,P,Toggle);
  S=UsbStatus(Engine,&Us);
  if(Engine!=MusbOk && Engine!=MusbTimeout) UsbPipeFault(D,3U,E,Engine);
  if(Done>Chunk) {Done=0;S=STATUS_DATA_ERROR;Us=USBD_STATUS_DATA_OVERRUN;}
  if(Done) {
    NTSTATUS Copy=STATUS_SUCCESS;
    if(Mdl) Copy=UsbMdlCopyAt(Mdl,Offset,Data,Done,TRUE);
    else RtlCopyMemory(Direct+Offset,Data,Done);
    if(!NT_SUCCESS(Copy)) {S=Copy;Us=USBD_STATUS_INSUFFICIENT_RESOURCES;Done=0;Engine=MusbIoError;}
    D->PassProgress=D->PassData=TRUE;D->Stats.InBytes+=Done;
    D->Stats.Packets+=(Done+E->MaximumPacket-1U)/E->MaximumPacket;
  }
  BytesDone=Offset+Done;
  // Nothing waiting after all, or more of this URB to come.
  Retry=Engine==MusbTimeout || (Engine==MusbOk && !Ended && BytesDone<Length);
  if(Retry) {
    S=STATUS_SUCCESS;Us=USBD_STATUS_SUCCESS;
    if(E->Stopped || D->Stopping) {Retry=FALSE;S=STATUS_CANCELLED;Us=USBD_STATUS_CANCELED;}
  }
  if(!Retry && NT_SUCCESS(S) && BytesDone<Length && !(Flags&USBD_SHORT_TRANSFER_OK)) {
    S=STATUS_DEVICE_DATA_ERROR;Us=USBD_STATUS_ERROR_SHORT_TRANSFER;
  }
Finish:
  if(Data) ExFreePoolWithTag(Data,USB_TAG);
  if(Retry) {
    R->Bytes=BytesDone;
    if(NT_SUCCESS(WdfRequestRequeue(R->Request))) {
      // Have the controller fetch the next packet while the worker goes on.
      (void)MusbHostInPipeArm(&D->Core,&P->Pipe);
      return;
    }
    S=STATUS_CANCELLED;Us=USBD_STATUS_CANCELED;
  }
  D->PassProgress=TRUE;
  UsbFinish(R,S,Us,BytesDone);
}
static void UsbServicePipe(USB_CONTROLLER *D,USB_ENDPOINT *E,USB_PIPE *P) {
  WDFREQUEST Request; uint8_t State=MUSB_PIPE_IDLE,Toggle=0,Landed=0; ULONG Polls;
  MUSB_STATUS Engine;
  if(!P->Open) {
    if(!UsbWaiting(E)) return;
    Engine=MusbHostInPipeOpen(&D->Core,&P->Pipe,E->Toggle);
    if(Engine!=MusbOk) {
      // Let the PIO path report why this endpoint cannot run.
      UsbPipeFault(D,4U,E,Engine);
      UsbReleasePipe(D,P,FALSE);
      if(NT_SUCCESS(WdfIoQueueRetrieveNextRequest(E->Pending,&Request)))
        UsbRunTransfer(D,E,UsbRequest(Request));
      return;
    }
    P->Open=TRUE;D->Stats.PipeOpens++;
  }
  if(MusbHostInPipeState(&D->Core,&P->Pipe,&State)!=MusbOk) return;
  switch(State) {
  case MUSB_PIPE_IDLE:
    // Poll only while a URB waits for the data (Linux: an hw_ep is idle
    // without a qh).
    if(!UsbWaiting(E) || MusbHostInPipeArm(&D->Core,&P->Pipe)!=MusbOk ||
        P->Pipe.TransferType!=MUSB_TRANSFER_BULK) return;
    for(Polls=0;Polls<USB_PIPE_ARM_POLLS && State!=MUSB_PIPE_READY && State!=MUSB_PIPE_FAULT;Polls++)
      if(MusbHostInPipeState(&D->Core,&P->Pipe,&State)!=MusbOk) return;
    if(State!=MUSB_PIPE_READY && State!=MUSB_PIPE_FAULT) return;
    break;
  case MUSB_PIPE_ARMED:
    // Every URB was cancelled: stop polling, keeping a packet that lands.
    if(!UsbWaiting(E) &&
        MusbHostInPipeStop(&D->Core,&P->Pipe,UsbPipeSettleUs(P),&Toggle,&Landed)==MusbOk)
      UsbPipeToggle(D,E,P,Toggle);
    return;
  default:
    break;
  }
  if(NT_SUCCESS(WdfIoQueueRetrieveNextRequest(E->Pending,&Request))) {
    UsbRunPipeTransfer(D,E,UsbRequest(Request),P);
  } else if(State==MUSB_PIPE_FAULT) {
    // Nobody to report it to: clear it, as Linux does for a dequeued URB.
    uint32_t Done=0;uint8_t Ended=0;
    Engine=MusbHostInPipeReceive(&D->Core,&P->Pipe,NULL,0,1,&Done,&Toggle,&Ended);
    UsbPipeFault(D,5U,E,Engine);
  }
  // A packet without a URB stays in the FIFO; the controller sends no
  // further IN token until it is read.
}
static BOOLEAN UsbIsoSlotIdle(USB_CONTROLLER *D,ULONG Slot,BOOLEAN Reclaim) {
  USB_PIPE *In=&D->Pipes[Slot];
  USB_ISO_PIPE *Iso=&D->IsoPipes[Slot];
  uint8_t State=MUSB_PIPE_IDLE;

  if((D->IsoFifoMask&(1UL<<Slot)) || Iso->Owner || Iso->Faulted) return FALSE;
  if(!In->Owner) return TRUE;
  if(!Reclaim || UsbWaiting(In->Owner)) return FALSE;
  // A transaction or an acknowledged packet in the FIFO must stay with
  // the ordinary pipe. An idle owner can fall back to EP1.
  return !In->Open ||
         (MusbHostInPipeState(&D->Core,&In->Pipe,&State)==MusbOk && State==MUSB_PIPE_IDLE);
}

static BOOLEAN UsbIsoSlotAvailable(USB_CONTROLLER *D,ULONG Slot,BOOLEAN Reclaim) {
  if(!UsbIsoSlotIdle(D,Slot,Reclaim)) return FALSE;
  if(D->Pipes[Slot].Owner) UsbReleasePipe(D,&D->Pipes[Slot],TRUE);
  return TRUE;
}

static MUSB_STATUS UsbSelectIsoSlot(USB_CONTROLLER *D,USB_ENDPOINT *E,ULONG *Slot,
                                    USB_ISO_FIFO_LEASE *Lease) {
  BOOLEAN Input=(E->Address&USB_ENDPOINT_DIRECTION_MASK)!=0;
  RtlZeroMemory(Lease,sizeof(*Lease));
  for(ULONG Pass=0;Pass<2;++Pass) {
    if(E->IsoIntervalBytes<=MUSB_HOST_DATA_FIFO_BYTES) {
      ULONG First=Input && E->IsoIntervalBytes>MUSB_HOST_PIPE_SMALL_FIFO_BYTES?
          MUSB_HOST_PIPE_LAST_ENDPOINT-1U:MUSB_HOST_PIPE_LAST_ENDPOINT;
      for(ULONG N=First;N>=MUSB_HOST_PIPE_FIRST_ENDPOINT;--N) {
        if(UsbIsoSlotAvailable(D,N,Pass!=0)) {
          *Slot=N;
          return MusbOk;
        }
      }
    } else {
      ULONG Idle=0;
      for(ULONG N=MUSB_HOST_PIPE_FIRST_ENDPOINT;N<=MUSB_HOST_PIPE_LAST_ENDPOINT;++N)
        if(UsbIsoSlotIdle(D,N,Pass!=0)) Idle|=1UL<<N;
      if(!UsbIsoFifoPlan(Idle,E->IsoIntervalBytes,Input,Lease)) continue;
      for(ULONG N=MUSB_HOST_PIPE_FIRST_ENDPOINT;N<=MUSB_HOST_PIPE_LAST_ENDPOINT;++N)
        if((Lease->Mask&(1UL<<N)) && !UsbIsoSlotAvailable(D,N,Pass!=0))
          return MusbBusy;
      *Slot=Lease->Slot;
      return MusbOk;
    }
  }
  return MusbUnsupported;
}

static MUSB_STATUS UsbOpenIsoPipe(USB_CONTROLLER *D,USB_ENDPOINT *E,USB_ISO_PIPE **Out) {
  MUSB_HOST_ROUTE Route;
  USB_ISO_FIFO_LEASE Lease;
  USB_ISO_PIPE *P;
  USB_FAST_ISO_PIPE *Fast=NULL;
  MUSB_STATUS Status;
  ULONG N;
  if(E->Pipe) {
    *Out=&D->IsoPipes[E->Pipe];
    return (*Out)->Faulted?MusbBusy:MusbOk;
  }
  if(!UsbPipesLive(D) || !E->Device->Address || !NT_SUCCESS(UsbRoute(E->Device,&Route)))
    return MusbNotReady;

  Status=UsbSelectIsoSlot(D,E,&N,&Lease);
  if(Status!=MusbOk) return Status;
  if(E->IsoPacketsPerFrame>1) {
    SIZE_T Size=sizeof(*Fast)+USB_ISO_BATCH_COUNT*USB_ISO_BATCH_PACKETS*E->IsoIntervalBytes;
    Fast=ExAllocatePool2(POOL_FLAG_NON_PAGED,Size,USB_TAG);
    if(!Fast) return MusbUnsupported;
    Fast->IntervalBytes=E->IsoIntervalBytes;
  }
  P=&D->IsoPipes[N];
  RtlZeroMemory(P,sizeof(*P));
  P->Generation=D->PipeGeneration;
  P->Pipe.HardwareEndpoint=(uint8_t)N;
  P->Pipe.DeviceAddress=E->Device->Address;
  P->Pipe.DeviceSpeed=(uint8_t)UsbSpeed(E->Device);
  P->Pipe.EndpointAddress=E->Address;
  P->Pipe.MaximumPacket=E->MaximumPacket;
  P->Pipe.Transactions=E->IsoTransactions;
  P->Pipe.FifoBytes=Lease.FifoBytes;
  P->Pipe.Interval=E->Interval;
  P->Pipe.Route=Route;
  WdfSpinLockAcquire(D->EndpointLock);P->Epoch=E->PipeEpoch;WdfSpinLockRelease(D->EndpointLock);

  if(Lease.Mask) {
    P->Fifo=Lease;
    D->IsoFifoMask|=Lease.Mask;
    Status=UsbIsoFifoApply(&D->Core.Io,&P->Fifo);
    if(Status!=MusbOk) {
      if(P->Fifo.Dirty) {
        P->Faulted=TRUE;P->RetryAt=UsbNow(NULL)+20000U;
      } else {
        D->IsoFifoMask&=~Lease.Mask;
        RtlZeroMemory(P,sizeof(*P));
      }
      if(Fast) ExFreePoolWithTag(Fast,USB_TAG);
      return Status;
    }
  }

  Status=MusbHostIsoOpen(&D->Core,&P->Pipe);
  if(Status!=MusbOk) {
    if(Fast) ExFreePoolWithTag(Fast,USB_TAG);
    if(P->Fifo.Mask || Status==MusbIoError || Status==MusbTimeout) UsbRetireIsoPipe(D,P,TRUE);
    return Status;
  }
  WdfObjectReference(E->Handle);
  WdfSpinLockAcquire(D->EndpointLock);
  P->Owner=E;P->Fast=Fast;E->Pipe=(UCHAR)N;
  InterlockedIncrement(&D->IsoPipeCount);
  if(Fast) InterlockedIncrement(&D->IsoFastCount);
  *Out=P;
  WdfSpinLockRelease(D->EndpointLock);
  return MusbOk;
}

static BOOLEAN UsbPlanIso(USB_CONTROLLER *D,USB_ENDPOINT *E,USB_REQUEST *R,
                          ULONG Frame,USBD_STATUS *Status) {
  struct _URB_ISOCH_TRANSFER *Iso=&R->Urb->UrbIsochronousTransfer;
  ULONG Start;
  const ULONG *Next=NULL;
  if(!UsbIsoValidateUrb(R->Urb,E->Address,E->IsoIntervalBytes,USB_MAX_ISO_TRANSFER) ||
      !UsbIsoValidatePacketCount(Iso->NumberOfPackets,E->Device->Speed,E->Interval))
    return FALSE;
  if(Iso->TransferBufferMDL && Iso->TransferBufferLength &&
      !NT_SUCCESS(UsbMdlProbe(Iso->TransferBufferMDL,Iso->TransferBufferLength))) {
    *Status=USBD_STATUS_INSUFFICIENT_RESOURCES;
    return FALSE;
  }
  WdfSpinLockAcquire(D->EndpointLock);
  if(E->IsoTimelineValid && E->IsoTimelineEpoch==E->PipeEpoch &&
      E->IsoTimelineGeneration==D->PipeGeneration &&
      UsbIsoStartFrameInRange(Frame,E->IsoNextFrame)) Next=&E->IsoNextFrame;
  // A subframe pipe needs time to observe and validate a full SOF sequence.
  *Status=UsbIsoPlanStartFrame(R->Urb,Frame,Frame+(E->IsoPacketsPerFrame>1?3U:2U),Next,&Start);
  if(*Status==USBD_STATUS_SUCCESS && (D->Stopping || E->Stopped || E->Dead))
    *Status=USBD_STATUS_CANCELED;
  if(*Status==USBD_STATUS_SUCCESS) {
    E->IsoNextFrame=Start+Iso->NumberOfPackets/E->IsoPacketsPerFrame;
    E->IsoTimelineEpoch=E->PipeEpoch;
    E->IsoTimelineGeneration=D->PipeGeneration;
    E->IsoTimelineValid=TRUE;
  }
  WdfSpinLockRelease(D->EndpointLock);
  if(*Status!=USBD_STATUS_SUCCESS) return FALSE;

  if(++D->IsoRequestIds==0) ++D->IsoRequestIds;
  R->IsoId=D->IsoRequestIds;
  UsbIsoInitRequest(&R->Iso,Start);
  return TRUE;
}

static NTSTATUS UsbIsoCopy(struct _URB_ISOCH_TRANSFER *Iso,ULONG Offset,
                          PUCHAR Temp,ULONG Length,BOOLEAN ToUrb) {
  if(!Length) return STATUS_SUCCESS;
  if(Iso->TransferBufferMDL) return UsbMdlCopyAt(Iso->TransferBufferMDL,Offset,Temp,Length,ToUrb);
  PUCHAR Payload=(PUCHAR)Iso->TransferBuffer+Offset;
  if(ToUrb) RtlCopyMemory(Payload,Temp,Length);
  else RtlCopyMemory(Temp,Payload,Length);
  return STATUS_SUCCESS;
}

static BOOLEAN UsbBeginOperation(USB_CONTROLLER *D,USB_REQUEST *R);

static PUCHAR UsbFastIsoBuffer(USB_FAST_ISO_PIPE *Fast,const USB_ISO_BATCH *Batch,UCHAR Index) {
  SIZE_T Slot=(SIZE_T)(Batch-Fast->Batches)*USB_ISO_BATCH_PACKETS+Index;
  return Fast->Data+Slot*Fast->IntervalBytes;
}

static BOOLEAN UsbFastSlotPast(const USB_ISO_SLOT *Slot,const USB_ISO_TICK *Tick) {
  return UsbIsoFrameBefore(Slot->Frame,Tick->Frame) ||
      (Slot->Frame==Tick->Frame && Tick->PhaseValid && Slot->Microframe<Tick->Phase);
}

/* EndpointLock serializes the batch with cancellation/retirement. Only
 * pre-mapped pool memory and nonblocking MUSB operations are used here. */
static BOOLEAN UsbFastIsoStep(USB_CONTROLLER *D,USB_ISO_PIPE *P,USB_ISO_BATCH *Batch,
                              const USB_ISO_TICK *Tick) {
  USB_ENDPOINT *E=P->Owner;
  USB_REQUEST *R=Batch->Request;
  if(!R) return FALSE;
  if(Batch->NeedsRetire || ReadAcquire(&R->Cancelled) || ReadAcquire(&R->Completed) ||
      E->Stopped || E->Dead || !E->Device->Enabled || E->PipeEpoch!=P->Epoch ||
      P->Generation!=D->PipeGeneration)
    return TRUE;

  for(;Batch->Done<Batch->Count;) {
    USB_ISO_BATCH_PACKET *Packet=&Batch->Packets[Batch->Done];
    USB_ISO_SLOT Slot=UsbIsoPacketSlot(Batch->StartFrame,Batch->FirstPacket+Batch->Done,
                                       Batch->PacketsPerFrame);
    BOOLEAN Past=UsbFastSlotPast(&Slot,Tick);
    PUCHAR Data=UsbFastIsoBuffer(P->Fast,Batch,Batch->Done);
    MUSB_STATUS Result;

    if(Batch->Armed) {
      uint16_t Actual=0;
      if(UsbIsoFrameBefore(Tick->Frame,Slot.Frame) ||
          (Tick->PhaseValid && Tick->Frame==Slot.Frame && Tick->Phase<Slot.Microframe))
        return FALSE;
      Result=MusbHostIsoResult(&D->Core,&P->Pipe,Batch->Input?Data:NULL,
                              Batch->Input?Packet->Length:0,&Actual);
      if(Result==MusbBusy && !Past) return FALSE;
      Batch->Armed=FALSE;
      if(Result==MusbBusy) {
        Packet->Status=USBD_STATUS_ISO_NOT_ACCESSED_BY_HW;
      } else {
        (void)UsbStatus(Result,&Packet->Status);
        Packet->Actual=Actual;
      }
      ++Batch->Done;
      if(Result!=MusbOk) {
        Batch->NeedsRetire=TRUE;
        return TRUE;
      }
      continue;
    }

    if(Past || (Tick->PhaseValid && Slot.Frame==Tick->Frame && Slot.Microframe==Tick->Phase)) {
      Packet->Status=USBD_STATUS_ISO_NOT_ACCESSED_LATE;
      ++Batch->Done;
      continue;
    }
    // The MUSB scheduler samples periodic endpoints at the start of a
    // microframe. Prepare the next slot while the current one is still live.
    ULONG NextFrame=Tick->Frame+(Tick->Phase==USB_ISO_SOF_PER_FRAME-1U);
    UCHAR NextPhase=(UCHAR)((Tick->Phase+1U)%USB_ISO_SOF_PER_FRAME);
    if(!Tick->PhaseValid || Slot.Frame!=NextFrame || Slot.Microframe!=NextPhase ||
        UsbNow(NULL)>=Tick->DeadlineUs ||
        (READ_REGISTER_USHORT((PUSHORT)(D->Registers+0x0c))&0x7ff)!=(Tick->Frame&0x7ff) ||
        ReadAcquire(&R->Cancelled) || ReadAcquire(&R->Completed)) return FALSE;

    Result=MusbHostIsoArmTimed(&D->Core,&P->Pipe,Batch->Input?NULL:Data,
                              Batch->Input?0:Packet->Length,(uint16_t)(Tick->Frame&0x7ff),
                              Tick->DeadlineUs);
    if(Result==MusbBusy) return FALSE;
    if(Result==MusbOk) {
      Batch->Armed=TRUE;
      return FALSE;
    }
    if(Result==MusbTimeout) Packet->Status=USBD_STATUS_ISO_NOT_ACCESSED_LATE;
    else (void)UsbStatus(Result,&Packet->Status);
    ++Batch->Done;
    Batch->NeedsRetire=TRUE;
    return TRUE;
  }
  return TRUE;
}

typedef struct {
  ULONGLONG Now,Deadline;
  USHORT Raw;
  UCHAR Phase;
  BOOLEAN Valid;
} USB_ISO_SOF_SAMPLE;

static BOOLEAN UsbSampleIsoSof(WDFINTERRUPT Interrupt,WDFCONTEXT Context) {
  USB_CONTROLLER *D=UsbControllerContext(WdfInterruptGetDevice(Interrupt));
  USB_ISO_SOF_SAMPLE *Sample=Context;
  Sample->Raw=READ_REGISTER_USHORT((PUSHORT)(D->Registers+0x0c))&0x7ff;
  Sample->Now=UsbNow(NULL);
  Sample->Deadline=D->IsoSofUs+USB_ISO_ARM_WINDOW_US;
  Sample->Valid=D->InterruptUnmasked && Sample->Now<Sample->Deadline &&
      UsbIsoSofPhase(&D->IsoSofClock,Sample->Raw,Sample->Now,&Sample->Phase);
  return TRUE;
}

static BOOLEAN UsbFastIsoDpcLocked(USB_CONTROLLER *D,WDFINTERRUPT Interrupt) {
  USB_ISO_SOF_SAMPLE Sample={0};
  USB_ISO_TICK Tick;
  if(!UsbPipesLive(D) || (D->Core.PortStatus&MUSB_PORT_SUSPEND)) return TRUE;
  if(!WdfInterruptSynchronize(Interrupt,UsbSampleIsoSof,&Sample)) return TRUE;
  Tick.Frame=UsbIsoSampleFrame(&D->FrameClock,Sample.Raw,Sample.Now);
  Tick.Phase=Sample.Phase;Tick.PhaseValid=Sample.Valid;Tick.DeadlineUs=Sample.Deadline;
  BOOLEAN NewFrame=!D->IsoDpcFrameSeen || Sample.Raw!=D->IsoLastDpcFrame;
  BOOLEAN Schedule=!D->InterruptUnmasked || (NewFrame && D->IsoPipeCount>D->IsoFastCount);
  D->IsoLastDpcFrame=Sample.Raw;D->IsoDpcFrameSeen=TRUE;
  const ULONG First=MUSB_HOST_PIPE_FIRST_ENDPOINT, Last=MUSB_HOST_PIPE_LAST_ENDPOINT;
  ULONGLONG Exit=Sample.Now+USB_ISO_DPC_BUDGET_US;
  if(D->IsoFastCursor<First || D->IsoFastCursor>Last) D->IsoFastCursor=(UCHAR)First;
  for(ULONG I=First;I<=Last;++I) {
    if(I!=First && UsbNow(NULL)>=Exit) return TRUE;
    ULONG N=D->IsoFastCursor;
    USB_ISO_PIPE *P=&D->IsoPipes[N];
    D->IsoFastCursor=(UCHAR)(N==Last?First:N+1U);
    USB_FAST_ISO_PIPE *Fast=P->Fast;
    if(!Fast) continue;
    for(UCHAR J=0;J<Fast->Used;++J) {
      USB_ISO_BATCH *Batch=&Fast->Batches[(Fast->Head+J)%USB_ISO_BATCH_COUNT];
      if(Batch->Done<Batch->Count && UsbFastIsoStep(D,P,Batch,&Tick)) Schedule=TRUE;
      if(Batch->NeedsRetire || Batch->Done<Batch->Count) break;
    }
  }
  return Schedule;
}

static BOOLEAN UsbStageIsoBatch(USB_CONTROLLER *D,USB_FAST_ISO_PIPE *Fast,USB_REQUEST *R,
                                ULONG First,UCHAR PerFrame) {
  struct _URB_ISOCH_TRANSFER *Iso=&R->Urb->UrbIsochronousTransfer;
  USB_ISO_BATCH *Batch=&Fast->Batches[(Fast->Head+Fast->Used)%USB_ISO_BATCH_COUNT];
  ULONG Count=Iso->NumberOfPackets-First;
  BOOLEAN Input=(Iso->TransferFlags&USBD_TRANSFER_DIRECTION_IN)!=0;
  if(Count>USB_ISO_BATCH_PACKETS) Count=USB_ISO_BATCH_PACKETS;
  for(ULONG I=0;I<Count;++I) {
    ULONG Offset,Length;
    USB_ISO_BATCH_PACKET *Packet=&Batch->Packets[I];
    if(!UsbIsoPacketSpan(R->Urb,First+I,&Offset,&Length) || Length>Fast->IntervalBytes)
      return FALSE;
    Packet->Length=(USHORT)Length;Packet->Actual=0;
    if(!Input && !NT_SUCCESS(UsbIsoCopy(Iso,Offset,UsbFastIsoBuffer(Fast,Batch,(UCHAR)I),Length,FALSE)))
      return FALSE;
  }

  WdfObjectReference(R->Request);
  WdfSpinLockAcquire(D->EndpointLock);
  Batch->StartFrame=R->Iso.StartFrame;Batch->FirstPacket=First;
  Batch->Count=(UCHAR)Count;Batch->Done=0;Batch->PacketsPerFrame=PerFrame;
  Batch->Input=Input;Batch->Armed=Batch->NeedsRetire=FALSE;
  Batch->Request=R;
  ++Fast->Used;
  WdfSpinLockRelease(D->EndpointLock);
  return TRUE;
}

static BOOLEAN UsbPrepareIsoRequest(USB_CONTROLLER *D,USB_ENDPOINT *E,USB_REQUEST *R,ULONG *Frame) {
  USBD_STATUS Us=USBD_STATUS_INVALID_PARAMETER;

  if(!UsbPipesLive(D) || !E->Device->Enabled || E->Stopped || E->Dead ||
      !UsbCurrentFrame(D,Frame)) {
    UsbFinish(R,STATUS_DEVICE_NOT_CONNECTED,USBD_STATUS_DEVICE_GONE,R->Bytes);
    return FALSE;
  }
  if(!R->IsoId && !UsbPlanIso(D,E,R,*Frame,&Us)) {
    NTSTATUS Status=STATUS_INVALID_PARAMETER;
    if(Us==USBD_STATUS_INSUFFICIENT_RESOURCES) Status=STATUS_INSUFFICIENT_RESOURCES;
    else if(Us==USBD_STATUS_CANCELED) Status=STATUS_CANCELLED;
    UsbFinish(R,Status,Us,0);
    return FALSE;
  }
  return TRUE;
}

static void UsbPopIsoBatch(USB_CONTROLLER *D,USB_FAST_ISO_PIPE *Fast) {
  USB_REQUEST *R;
  WdfSpinLockAcquire(D->EndpointLock);
  R=Fast->Batches[Fast->Head].Request;
  Fast->Batches[Fast->Head].Request=NULL;
  Fast->Head=(Fast->Head+1U)%USB_ISO_BATCH_COUNT;
  --Fast->Used;
  WdfSpinLockRelease(D->EndpointLock);
  WdfObjectDereference(R->Request);
}

static BOOLEAN UsbCollectIsoBatches(USB_CONTROLLER *D,USB_ISO_PIPE *P,USB_REQUEST *R,
                                    ULONG Frame,BOOLEAN *Retire) {
  USB_FAST_ISO_PIPE *Fast=P->Fast;
  while(Fast->Used) {
    USB_ISO_BATCH *Batch=&Fast->Batches[Fast->Head];
    ULONG Last;
    BOOLEAN Drained;
    if(Batch->Request!=R) break;
    // Without a timestamped SOF only reap results and expire older frames.
    USB_ISO_TICK Fallback={.Frame=Frame};
    WdfSpinLockAcquire(D->EndpointLock);
    (void)UsbFastIsoStep(D,P,Batch,&Fallback);
    Last=Batch->FirstPacket+Batch->Done;
    *Retire=Batch->NeedsRetire;
    Drained=Batch->Done==Batch->Count;
    WdfSpinLockRelease(D->EndpointLock);

    while(R->Iso.NextPacket<Last) {
      UCHAR Index=(UCHAR)(R->Iso.NextPacket-Batch->FirstPacket);
      USB_ISO_BATCH_PACKET *Packet=&Batch->Packets[Index];
      ULONG Offset,Length,Actual=Packet->Actual;
      USBD_STATUS Status=Packet->Status;
      if(!UsbIsoPacketSpan(R->Urb,R->Iso.NextPacket,&Offset,&Length)) return FALSE;
      if(Status==USBD_STATUS_SUCCESS && Actual>Length) Status=USBD_STATUS_DATA_OVERRUN;
      if(Status==USBD_STATUS_SUCCESS && Batch->Input &&
          !NT_SUCCESS(UsbIsoCopy(&R->Urb->UrbIsochronousTransfer,Offset,
              UsbFastIsoBuffer(Fast,Batch,Index),Actual,TRUE)))
        Status=USBD_STATUS_INSUFFICIENT_RESOURCES;
      if(!UsbIsoRecordPacket(R->Urb,&R->Iso,R->Iso.NextPacket,Status,Actual)) return FALSE;
    }
    if(*Retire || !Drained) break;
    UsbPopIsoBatch(D,Fast);
    D->PassProgress=TRUE;
  }
  return TRUE;
}

#define USB_FAST_ISO_REQUEUE  1U
#define USB_FAST_ISO_LOOKAHEAD 2U

static ULONG UsbRunFastIso(USB_CONTROLLER *D,USB_ENDPOINT *E,USB_REQUEST *R,BOOLEAN Lookahead) {
  USB_ISO_PIPE *P=NULL;
  USB_FAST_ISO_PIPE *Fast;
  ULONG Frame,Total,Covered,Disposition=USB_FAST_ISO_REQUEUE;
  BOOLEAN Retire=FALSE;
  if(!UsbPrepareIsoRequest(D,E,R,&Frame) || !UsbBeginOperation(D,R))
    return USB_FAST_ISO_LOOKAHEAD;
  D->ActiveEndpoint=E;
  Total=R->Urb->UrbIsochronousTransfer.NumberOfPackets;

  if(!Lookahead && E->Pipe && (Fast=D->IsoPipes[E->Pipe].Fast)!=NULL) {
    while(Fast->Used && Fast->Batches[Fast->Head].Request!=R) {
      USB_ISO_BATCH *Abandoned=&Fast->Batches[Fast->Head];
      BOOLEAN Drained;
      WdfSpinLockAcquire(D->EndpointLock);
      Drained=Abandoned->Done==Abandoned->Count && !Abandoned->NeedsRetire;
      WdfSpinLockRelease(D->EndpointLock);
      if(!Drained) {
        UsbReleaseIsoPipe(D,&D->IsoPipes[E->Pipe],TRUE);
        break;
      }
      UsbPopIsoBatch(D,Fast);
    }
  }
  MUSB_STATUS Open=UsbOpenIsoPipe(D,E,&P);
  if(Open==MusbBusy) goto Hold;
  if(Open!=MusbOk || !P->Fast) {
    UsbFinish(R,STATUS_INSUFFICIENT_RESOURCES,USBD_STATUS_INSUFFICIENT_RESOURCES,R->Bytes);
    return USB_FAST_ISO_LOOKAHEAD;
  }
  Fast=P->Fast;
  if(!UsbCollectIsoBatches(D,P,R,Frame,&Retire)) goto Invalid;
  if(Retire) {
    UsbReleaseIsoPipe(D,P,TRUE);
    D->PassProgress=TRUE;
  }
  if(R->Iso.NextPacket==Total) {
    BOOLEAN Failed=R->Iso.ErrorCount==Total;
    USBD_STATUS Status=Failed?(R->Iso.LateCount==Total?
        USBD_STATUS_ISO_NOT_ACCESSED_LATE:USBD_STATUS_ISOCH_REQUEST_FAILED):USBD_STATUS_SUCCESS;
    UsbFinish(R,Failed?STATUS_UNSUCCESSFUL:STATUS_SUCCESS,Status,R->Bytes);
    D->PassProgress=TRUE;
    return USB_FAST_ISO_LOOKAHEAD;
  }
  if(Retire) goto Hold;

  Covered=R->Iso.NextPacket;
  for(UCHAR I=0;I<Fast->Used;++I) {
    USB_ISO_BATCH *Batch=&Fast->Batches[(Fast->Head+I)%USB_ISO_BATCH_COUNT];
    if(Batch->Request==R) Covered=Batch->FirstPacket+Batch->Count;
  }
  while(Covered<Total && Fast->Used<USB_ISO_BATCH_COUNT) {
    if(!UsbStageIsoBatch(D,Fast,R,Covered,E->IsoPacketsPerFrame)) goto Invalid;
    Covered+=min(Total-Covered,USB_ISO_BATCH_PACKETS);
    D->PassProgress=TRUE;
  }
  if(Covered==Total && Fast->Used<USB_ISO_BATCH_COUNT) Disposition|=USB_FAST_ISO_LOOKAHEAD;

Hold:
  D->Active=NULL;D->ActiveEndpoint=NULL;R->Marked=FALSE;
  if(UsbUnmark(R) && !D->Stopping && !E->Stopped && !E->Dead) {
    KeClearEvent(&R->CancelDone);
    return Disposition;
  }
  UsbFinish(R,STATUS_CANCELLED,USBD_STATUS_CANCELED,R->Bytes);
  return 0;

Invalid:
  if(!Lookahead) UsbReleaseIsoPipe(D,P,TRUE);
  UsbFinish(R,STATUS_INVALID_PARAMETER,USBD_STATUS_INVALID_PARAMETER,R->Bytes);
  return 0;
}

static void UsbServiceFastIso(USB_CONTROLLER *D,USB_ENDPOINT *E) {
  USB_REQUEST *Deferred[USB_ISO_BATCH_COUNT];
  ULONG DeferredCount=0;
  for(ULONG I=0;I<USB_ISO_BATCH_COUNT;++I) {
    WDFREQUEST Request;
    if(!NT_SUCCESS(WdfIoQueueRetrieveNextRequest(E->Pending,&Request))) break;
    USB_REQUEST *R=UsbRequest(Request);
    ULONG Disposition=UsbRunFastIso(D,E,R,DeferredCount!=0);
    if(Disposition&USB_FAST_ISO_REQUEUE) Deferred[DeferredCount++]=R;
    if(!(Disposition&USB_FAST_ISO_LOOKAHEAD)) break;
  }
  // Requeue inserts at the head. Return lookahead before the first request.
  while(DeferredCount) {
    USB_REQUEST *R=Deferred[--DeferredCount];
    if(D->Stopping || E->Stopped || E->Dead || !NT_SUCCESS(WdfRequestRequeue(R->Request)))
      UsbFinish(R,STATUS_CANCELLED,USBD_STATUS_CANCELED,R->Bytes);
  }
  if(E->Pipe && !UsbWaiting(E)) UsbReleaseIsoPipe(D,&D->IsoPipes[E->Pipe],TRUE);
}

static void UsbRunIso(USB_CONTROLLER *D,USB_ENDPOINT *E,USB_REQUEST *R) {
  UCHAR Packet[USB_ISO_MAX_PACKET_BYTES];
  USB_ISO_PIPE *P=NULL;
  ULONG Frame,Offset,Length;
  NTSTATUS S=STATUS_INVALID_PARAMETER;
  USBD_STATUS Us=USBD_STATUS_INVALID_PARAMETER;
  BOOLEAN Input=(E->Address&USB_ENDPOINT_DIRECTION_MASK)!=0;
  if(!UsbPrepareIsoRequest(D,E,R,&Frame)) return;
  if(!UsbBeginOperation(D,R)) return;
  D->ActiveEndpoint=E;

  if(E->Pipe && D->IsoPipes[E->Pipe].ArmedId &&
      D->IsoPipes[E->Pipe].ArmedId!=R->IsoId) {
    // A cancelled request may already have copied a packet into the FIFO.
    UsbReleaseIsoPipe(D,&D->IsoPipes[E->Pipe],TRUE);
  }
  if(R->Iso.NextPacket<R->Urb->UrbIsochronousTransfer.NumberOfPackets && E->Pipe) {
    P=&D->IsoPipes[E->Pipe];
    if(P->ArmedId==R->IsoId) {
      uint16_t Actual=0;
      MUSB_STATUS Engine;
      ULONG Due=R->Iso.StartFrame+R->Iso.NextPacket;
      if(!UsbIsoPacketSpan(R->Urb,R->Iso.NextPacket,&Offset,&Length)) goto Invalid;
      Engine=MusbHostIsoResult(&D->Core,&P->Pipe,Input?Packet:NULL,
                               Input?(uint16_t)Length:0,&Actual);
      if(Engine==MusbBusy && (LONG)(Frame-Due)<=0) goto Retry;
      if(Engine==MusbBusy) {
        UsbReleaseIsoPipe(D,P,TRUE);
        if(!UsbIsoRecordPacket(R->Urb,&R->Iso,R->Iso.NextPacket,USBD_STATUS_ISO_NOT_ACCESSED_BY_HW,0))
          goto Invalid;
      } else {
        P->ArmedId=0;
        S=UsbStatus(Engine,&Us);
        if(Engine==MusbOk && Actual>Length) {
          S=STATUS_DATA_ERROR;Us=USBD_STATUS_DATA_OVERRUN;
        } else if(Engine==MusbOk && Input) {
          S=UsbIsoCopy(&R->Urb->UrbIsochronousTransfer,Offset,Packet,Actual,TRUE);
          if(!NT_SUCCESS(S)) Us=USBD_STATUS_INSUFFICIENT_RESOURCES;
        }
        if(!UsbIsoRecordPacket(R->Urb,&R->Iso,R->Iso.NextPacket,Us,NT_SUCCESS(S)?Actual:0))
          goto Invalid;
      }
      D->PassProgress=TRUE;
    }
  }

  while(R->Iso.NextPacket<R->Urb->UrbIsochronousTransfer.NumberOfPackets) {
    ULONG Due=R->Iso.StartFrame+R->Iso.NextPacket;
    LONG Distance=(LONG)(Frame-Due);
    MUSB_STATUS Engine;
    if(Distance>0) {
      if(!UsbIsoRecordPacket(R->Urb,&R->Iso,R->Iso.NextPacket,USBD_STATUS_ISO_NOT_ACCESSED_LATE,0))
        goto Invalid;
      D->PassProgress=TRUE;
      continue;
    }
    Engine=UsbOpenIsoPipe(D,E,&P);
    if(Engine==MusbBusy) goto Retry;
    if(Engine!=MusbOk) {
      if(Engine==MusbUnsupported) {
        S=STATUS_INSUFFICIENT_RESOURCES;Us=USBD_STATUS_INSUFFICIENT_RESOURCES;
      } else S=UsbStatus(Engine,&Us);
      UsbFinish(R,S,Us,R->Bytes);
      return;
    }
    // Reserve the pipe and its SOF source in advance of the first frame.
    if(Distance<0) goto Retry;
    if(!UsbIsoPacketSpan(R->Urb,R->Iso.NextPacket,&Offset,&Length)) goto Invalid;
    if(!Input) {
      S=UsbIsoCopy(&R->Urb->UrbIsochronousTransfer,Offset,Packet,Length,FALSE);
      if(!NT_SUCCESS(S)) {
        if(!UsbIsoRecordPacket(R->Urb,&R->Iso,R->Iso.NextPacket,USBD_STATUS_INSUFFICIENT_RESOURCES,0))
          goto Invalid;
        D->PassProgress=TRUE;
        continue;
      }
    }
    // A mapping or FIFO setup can cross SOF. Do not arm a slot in a later frame.
    if(!UsbCurrentFrame(D,&Frame)) {
      UsbFinish(R,STATUS_DEVICE_NOT_CONNECTED,USBD_STATUS_DEVICE_GONE,R->Bytes);
      return;
    }
    if(Frame!=Due) continue;
    Engine=MusbHostIsoArm(&D->Core,&P->Pipe,Input?NULL:Packet,Input?0:(uint16_t)Length);
    if(Engine==MusbBusy) goto Retry;
    if(Engine==MusbOk) {
      P->ArmedId=R->IsoId;
      D->PassProgress=TRUE;
      goto Retry;
    }
    (void)UsbStatus(Engine,&Us);
    if(!UsbIsoRecordPacket(R->Urb,&R->Iso,R->Iso.NextPacket,Us,0)) goto Invalid;
    D->PassProgress=TRUE;
  }
  if(R->Iso.ErrorCount==R->Urb->UrbIsochronousTransfer.NumberOfPackets) {
    Us=R->Iso.LateCount==R->Urb->UrbIsochronousTransfer.NumberOfPackets?USBD_STATUS_ISO_NOT_ACCESSED_LATE:USBD_STATUS_ISOCH_REQUEST_FAILED;
    S=STATUS_UNSUCCESSFUL;
  } else { Us=USBD_STATUS_SUCCESS;S=STATUS_SUCCESS; }
  UsbFinish(R,S,Us,R->Bytes);
  return;

Retry:
  D->Active=NULL;D->ActiveEndpoint=NULL;
  R->Marked=FALSE;
  if(UsbUnmark(R) && !D->Stopping && !E->Stopped && !E->Dead) {
    KeClearEvent(&R->CancelDone);
    if(NT_SUCCESS(WdfRequestRequeue(R->Request))) return;
  }
  if(E->Pipe && D->IsoPipes[E->Pipe].ArmedId==R->IsoId)
    UsbReleaseIsoPipe(D,&D->IsoPipes[E->Pipe],TRUE);
  UsbFinish(R,STATUS_CANCELLED,USBD_STATUS_CANCELED,R->Bytes);
  return;

Invalid:
  if(E->Pipe && D->IsoPipes[E->Pipe].ArmedId==R->IsoId)
    UsbReleaseIsoPipe(D,&D->IsoPipes[E->Pipe],TRUE);
  UsbFinish(R,STATUS_INVALID_PARAMETER,USBD_STATUS_INVALID_PARAMETER,R->Bytes);
}

static void UsbServiceIso(USB_CONTROLLER *D,USB_ENDPOINT *E) {
  WDFREQUEST Request;
  if(E->IsoPacketsPerFrame>1) {
    UsbServiceFastIso(D,E);
    return;
  }
  if(NT_SUCCESS(WdfIoQueueRetrieveNextRequest(E->Pending,&Request)))
    UsbRunIso(D,E,UsbRequest(Request));
  else if(E->Pipe && !UsbWaiting(E)) UsbReleaseIsoPipe(D,&D->IsoPipes[E->Pipe],TRUE);
}

static BOOLEAN UsbBeginOperation(USB_CONTROLLER *D,USB_REQUEST *R) {
  NTSTATUS S=WdfRequestMarkCancelableEx(R->Request,UsbCancel);
  if(!NT_SUCCESS(S)) {UsbFinish(R,STATUS_CANCELLED,USBD_STATUS_CANCELED,0);return FALSE;}
  R->Marked=TRUE;D->Active=R;D->ActiveEndpoint=NULL;
  if(D->Stopping || R->Cancelled) {UsbFinish(R,STATUS_CANCELLED,USBD_STATUS_CANCELED,0);return FALSE;}
  return TRUE;
}
// The worker is the only consumer while D0 is published. Until the
// retained controller has VBUS again, serve the hub's software port view.
static MUSB_STATUS UsbGetRootPortStatus(USB_CONTROLLER *D,uint16_t *Status,uint16_t *Change) {
  if(!D->WaitingForVbus) return MusbHostGetPortStatus(&D->Core,0,Status,Change);
  *Status=D->Core.PortStatus;
  *Change=D->Core.PortChangeStatus;
  return MusbOk;
}
static MUSB_STATUS UsbRootPortFeature(USB_CONTROLLER *D,BOOLEAN Set,UCHAR Feature) {
  USHORT Change=0;
  MUSB_STATUS Status;

  if(!Set && Feature>=MUSB_PORT_FEATURE_CHANGE_CONNECTION &&
      Feature<=MUSB_PORT_FEATURE_CHANGE_RESET)
    Change=(USHORT)(1U<<(Feature-MUSB_PORT_FEATURE_CHANGE_CONNECTION));

  if(!D->WaitingForVbus) {
    if(Set && Feature==MUSB_PORT_FEATURE_RESET) {
      UsbReleasePipes(D,TRUE);
      if(D->IsoFifoMask) return MusbBusy;
      D->PipeGeneration++;
    }
    Status=Set?MusbHostSetPortFeature(&D->Core,0,Feature):
        MusbHostClearPortFeature(&D->Core,0,Feature);
  } else if(Set) {
    Status=Feature==MUSB_PORT_FEATURE_POWER?MusbOk:MusbNotReady;
  } else if(Change) {
    // The worker owns the disconnected port view, even before Core is initialized.
    D->Core.PortChangeStatus&=~Change;
    Status=MusbOk;
  } else {
    switch(Feature) {
      case MUSB_PORT_FEATURE_ENABLE:
      case MUSB_PORT_FEATURE_RESET: Status=MusbOk;break;
      case MUSB_PORT_FEATURE_SUSPEND: Status=MusbNotReady;break;
      case MUSB_PORT_FEATURE_POWER: Status=MusbUnsupported;break;
      default: Status=MusbInvalid;break;
    }
  }
  // A new edge can set the same change bit before the worker next polls.
  if(Status==MusbOk) D->LastPortChange&=~(ULONG)Change;
  // Like stock virthub after a reset, a working port earns new session retries.
  if(Status==MusbOk && !D->WaitingForVbus &&
      ((Set && Feature==MUSB_PORT_FEATURE_RESET) || Feature==MUSB_PORT_FEATURE_SUSPEND)) {
    if(Set && Feature==MUSB_PORT_FEATURE_RESET) D->SessionRetries=USB_SESSION_RETRIES;
    WdfSpinLockAcquire(D->EndpointLock);
    D->FrameClock.Valid=FALSE;
    WdfSpinLockRelease(D->EndpointLock);
  }
  return Status;
}
static void UsbRunRoot(USB_CONTROLLER *D,USB_REQUEST *R) {
  PURB U=R->Urb; PUCHAR Data=NULL; PMDL Mdl=NULL; UCHAR *Setup=NULL,Result[4]={0};
  ULONG N=0,Done=0; uint16_t Status,Change;
  MUSB_STATUS Core; USBD_STATUS Us=USBD_STATUS_INVALID_PARAMETER; NTSTATUS S=STATUS_INVALID_PARAMETER;
  if(!UsbBeginOperation(D,R)) return;
  if(!U || U->UrbHeader.Length<sizeof(struct _URB_HEADER)) goto Exit;
  if(R->Job==JobRootInterrupt) {
    if(U->UrbHeader.Function!=URB_FUNCTION_BULK_OR_INTERRUPT_TRANSFER ||
       U->UrbHeader.Length<sizeof(struct _URB_BULK_OR_INTERRUPT_TRANSFER)) goto Exit;
    N=U->UrbBulkOrInterruptTransfer.TransferBufferLength;Data=U->UrbBulkOrInterruptTransfer.TransferBuffer;
    Mdl=U->UrbBulkOrInterruptTransfer.TransferBufferMDL;
    // The UCX root hub interrupt callback always writes the port-change bitmap.
    if(!N || (!Data && !Mdl)) goto Exit;
    if(Mdl) {S=UsbMdlProbe(Mdl,1);if(!NT_SUCCESS(S)) goto Exit;}
    Core=UsbGetRootPortStatus(D,&Status,&Change); S=UsbStatus(Core,&Us);
    if(NT_SUCCESS(S)) { Result[0]=Change?2:0;Done=1; }
    goto Copy;
  }
  if(U->UrbHeader.Function==URB_FUNCTION_CONTROL_TRANSFER_EX &&
      U->UrbHeader.Length>=sizeof(struct _URB_CONTROL_TRANSFER_EX)) {
    Setup=U->UrbControlTransferEx.SetupPacket;N=U->UrbControlTransferEx.TransferBufferLength;
    Data=U->UrbControlTransferEx.TransferBuffer;Mdl=U->UrbControlTransferEx.TransferBufferMDL;
  } else if(U->UrbHeader.Function==URB_FUNCTION_CONTROL_TRANSFER &&
      U->UrbHeader.Length>=sizeof(struct _URB_CONTROL_TRANSFER)) {
    Setup=U->UrbControlTransfer.SetupPacket;N=U->UrbControlTransfer.TransferBufferLength;
    Data=U->UrbControlTransfer.TransferBuffer;Mdl=U->UrbControlTransfer.TransferBufferMDL;
  } else goto Exit;
  if(Setup[5] || Setup[7] || (ULONG)Setup[6]>N || (Setup[6] && !Data && !Mdl)) goto Exit;
  if(Mdl && Setup[6]) {S=UsbMdlProbe(Mdl,Setup[6]);if(!NT_SUCCESS(S)) goto Exit;}
  if(Setup[0]==0xa3 && Setup[1]==0 && !Setup[2] && !Setup[3] && Setup[4]==1 && Setup[6]==4) {
    Core=UsbGetRootPortStatus(D,&Status,&Change); S=UsbStatus(Core,&Us);
    if(NT_SUCCESS(S)) { Result[0]=(UCHAR)Status;Result[1]=(UCHAR)(Status>>8);Result[2]=(UCHAR)Change;Result[3]=(UCHAR)(Change>>8);Done=4; }
  } else if(Setup[0]==0xa0 && Setup[1]==0 && !Setup[2] && !Setup[3] && !Setup[4] && Setup[6]==4) {
    Done=4;S=STATUS_SUCCESS;Us=USBD_STATUS_SUCCESS;
  } else if(Setup[0]==0x23 && (Setup[1]==1 || Setup[1]==3) && Setup[4]==1 && !Setup[3] && !Setup[6]) {
    Core=UsbRootPortFeature(D,Setup[1]==3,Setup[2]);
    S=UsbStatus(Core,&Us);
  } else if(Setup[0]==0x20 && Setup[1]==1 && !Setup[3] && !Setup[4] && !Setup[6] && Setup[2]<=1) {
    S=STATUS_SUCCESS;Us=USBD_STATUS_SUCCESS;
  } else { S=STATUS_NOT_SUPPORTED;Us=USBD_STATUS_STALL_PID; }
Copy:
  if(Done) {
    if(Mdl) S=UsbMdlCopy(Mdl,Result,Done,TRUE);else RtlCopyMemory(Data,Result,Done);
    if(!NT_SUCCESS(S)) {Done=0;Us=USBD_STATUS_INSUFFICIENT_RESOURCES;}
  }
Exit:
  UsbFinish(R,S,Us,Done);
}
static UCHAR UsbReserveAddress(USB_DEVICE *U) {
  USB_CONTROLLER *D=U->Controller;
  UCHAR Address;
  WdfSpinLockAcquire(D->EndpointLock);
  if(!U->ReservedAddress) {
    for(ULONG Slot=1;Slot<ARRAYSIZE(D->AddressInUse);Slot++) {
      if(!D->AddressInUse[Slot]) {
        D->AddressInUse[Slot]=TRUE;
        U->ReservedAddress=(UCHAR)Slot;
        break;
      }
    }
  }
  Address=U->ReservedAddress;
  WdfSpinLockRelease(D->EndpointLock);
  return Address;
}
/* One step. AddressWaiting: the request went back to the management queue. */
static void UsbRunAddress(USB_CONTROLLER *D,USB_REQUEST *R) {
  USB_CONTROL *C=&D->Control; PUSBDEVICE_ADDRESS P=UsbArgument(R->Request); USB_DEVICE *U;
  UCHAR Setup[8]={0,5,0,0,0,0,0,0}; MUSB_STATUS Engine=MusbOk; USBD_STATUS Us; NTSTATUS S=STATUS_INVALID_PARAMETER;
  if(!P || P->Size<sizeof(*P) || !P->UsbDevice) goto Finish;
  U=UsbDeviceContext(P->UsbDevice);
  if(U->Controller!=D) goto Finish;
  if(!C->Request) {
    P->Address=0;
    if(R->Started || D->WaitingForVbus || D->Core.PortPowerLost || !U->Enabled || !U->DefaultEndpoint) {
      S=STATUS_DEVICE_NOT_READY;goto Finish;
    }
    // UCX supplies the device. The host selects and returns its address.
    Setup[2]=UsbReserveAddress(U);
    if(!Setup[2]) {S=STATUS_INSUFFICIENT_RESOURCES;goto Finish;}
    // Stock hub_set_address: USB_CTRL_SET_TIMEOUT.
    Engine=UsbStartControl(D,U->DefaultEndpoint,R,0,Setup,NULL,0,5000);
  } else if(C->Request!=R) Engine=MusbBusy;
  if(Engine==MusbOk) Engine=UsbStepControl(D);
  if(Engine==MusbBusy) {
    if(NT_SUCCESS(WdfRequestRequeue(R->Request))) {D->AddressWaiting=TRUE;return;}
    Engine=MusbCancelled;
  }
  if(C->Request==R) UsbReleaseControl(D,Engine==MusbCancelled);
  S=UsbStatus(Engine,&Us);
  if(NT_SUCCESS(S)) {
    UsbDelay(NULL,2000); // USB 2.0 9.2.6.3: SetAddress() recovery interval
    WdfSpinLockAcquire(D->EndpointLock);
    if(D->Stopping || !U->Enabled) S=STATUS_DEVICE_NOT_READY;
    else P->Address=U->Address=U->ReservedAddress;
    WdfSpinLockRelease(D->EndpointLock);
  }
Finish:
  UsbFinish(R,S,NT_SUCCESS(S)?USBD_STATUS_SUCCESS:USBD_STATUS_XACT_ERROR,0);
}
static void UsbRunConfigure(USB_CONTROLLER *D,USB_REQUEST *R) {
  PENDPOINTS_CONFIGURE P=UsbArgument(R->Request);ULONG I;NTSTATUS S=STATUS_INVALID_PARAMETER;
  uint8_t IsoRequired=0,IsoCaps=0;
  if(!UsbBeginOperation(D,R)) return;
  if(!P || P->Size<sizeof(*P) || !P->UsbDevice || P->EndpointsToEnableCount>256 || P->EndpointsToDisableCount>256 ||
      (P->EndpointsToEnableCount && !P->EndpointsToEnable) ||
      (P->EndpointsToDisableCount && !P->EndpointsToDisable)) goto Done;
  P->FailureFlags=(ENDPOINTS_CONFIGURE_FAILURE_FLAGS){0};
  for(I=0;I<P->EndpointsToDisableCount;I++) {
    USB_ENDPOINT *E=UsbEndpoint(P->EndpointsToDisable[I]);
    if(E->Device->Handle!=P->UsbDevice) goto Done;
  }
  for(I=0;I<P->EndpointsToEnableCount;I++) {
    USB_ENDPOINT *E=UsbEndpoint(P->EndpointsToEnable[I]);
    if(E->Device->Handle!=P->UsbDevice || E->Dead) goto Done;
    if(E->Type!=USB_ENDPOINT_TYPE_ISOCHRONOUS) continue;
    if(E->IsoIntervalBytes>MUSB_HOST_DATA_FIFO_BYTES) IsoRequired|=MUSB_HOST_ISO_CAP_DYNAMIC_FIFO;
    if(E->IsoTransactions>1) IsoRequired|=(E->Address&USB_ENDPOINT_DIRECTION_MASK)?
        MUSB_HOST_ISO_CAP_HB_IN:MUSB_HOST_ISO_CAP_HB_OUT;
  }
  if(IsoRequired) {
    S=UsbStatus(MusbHostIsoCapabilities(&D->Core,&IsoCaps),&(USBD_STATUS){0});
    if(!NT_SUCCESS(S)) goto Done;
    if((IsoCaps&IsoRequired)!=IsoRequired) {
      P->FailureFlags.InsufficientHardwareResourcesForEndpoints=1;
      S=STATUS_INSUFFICIENT_RESOURCES;
      goto Done;
    }
  }
  for(I=0;I<P->EndpointsToDisableCount;I++) {
    USB_ENDPOINT *E=UsbEndpoint(P->EndpointsToDisable[I]);
    WdfSpinLockAcquire(D->EndpointLock);E->Stopped=1;E->ConfigStopPending=1;WdfSpinLockRelease(D->EndpointLock);
    S=UsbWaitForQueueStarts(D);if(!NT_SUCCESS(S)) goto Done;
    WdfIoQueuePurgeSynchronously(E->Incoming);WdfIoQueuePurgeSynchronously(E->Pending);
    WdfSpinLockAcquire(D->EndpointLock);E->ConfigStopPending=0;WdfSpinLockRelease(D->EndpointLock);
  }
  for(I=0;I<P->EndpointsToEnableCount;I++) {
    USB_ENDPOINT *E=UsbEndpoint(P->EndpointsToEnable[I]);
    WdfSpinLockAcquire(D->EndpointLock);E->Toggle=0;E->PipeEpoch++;WdfSpinLockRelease(D->EndpointLock);
    UsbEndpointStart(D->Ucx,E->Handle);
  }
  S=STATUS_SUCCESS;
Done:UsbFinish(R,S,NT_SUCCESS(S)?USBD_STATUS_SUCCESS:USBD_STATUS_INVALID_PARAMETER,0);
}
static void UsbDiag(PCWSTR Name,ULONG Value);
static void UsbStage(USB_CONTROLLER *D,USB_STAGE Stage,ULONG Detail);
static void UsbDiagIsr(USB_CONTROLLER *D,ULONGLONG Now);
static void UsbRecord(PCWSTR CountName,ULONG *Count,PCWSTR Name,ULONG Value);
static void UsbRecordUcxFailed(USB_CONTROLLER *D,ULONG Where);
static ULONG UsbDiagClamp(ULONGLONG Value) { return Value>MAXULONG?MAXULONG:(ULONG)Value; }
/* Keep peaks and lifetime counters in RAM. Limit persistent evidence to
 * windows with a new pipe fault. No timer is armed to close a window. */
static void UsbDiagStats(USB_CONTROLLER *D,ULONGLONG Now) {
  USB_STATS *T=&D->Stats; ULONGLONG Window; ULONG Work,Spin;
  if(!T->WindowStart) {T->WindowStart=Now;return;}
  Window=Now-T->WindowStart;
  if(Window<USB_DIAG_WINDOW_US) return;
  Work=UsbDiagClamp((T->BusyUs-T->StartBusy)*1000U/Window);
  Spin=UsbDiagClamp((T->SpinUs-T->StartSpin)*1000U/Window);
  if(Work>T->PeakWork) T->PeakWork=Work;
  if(Spin>T->PeakSpin) T->PeakSpin=Spin;
  if(T->MaxWorkUs>T->PeakMaxWork) T->PeakMaxWork=UsbDiagClamp(T->MaxWorkUs);
  if(T->MaxGapUs>T->PeakGap) T->PeakGap=UsbDiagClamp(T->MaxGapUs);
  if(T->MaxXferUs>T->PeakMaxXfer) {T->PeakMaxXfer=UsbDiagClamp(T->MaxXferUs);T->PeakXferId=T->MaxXferId;}
  if(T->PipeFaults!=T->ReportedFaults) {
    T->ReportedFaults=T->PipeFaults;
    UsbDiag(L"WorkPermille",Work);UsbDiag(L"SpinPermille",Spin);
    UsbDiag(L"MaxWorkUs",UsbDiagClamp(T->MaxWorkUs));UsbDiag(L"MaxGapUs",UsbDiagClamp(T->MaxGapUs));
    UsbDiag(L"PeakWorkPermille",T->PeakWork);UsbDiag(L"PeakSpinPermille",T->PeakSpin);
    UsbDiag(L"PeakMaxWorkUs",T->PeakMaxWork);UsbDiag(L"PeakMaxGapUs",T->PeakGap);
    UsbDiag(L"Works",UsbDiagClamp(T->Works-T->StartWorks));UsbDiag(L"Passes",T->Passes);
    UsbDiag(L"Pipes",T->PipeMask);UsbDiag(L"PipeOpens",T->PipeOpens);
    UsbDiag(L"PipeRefusals",T->PipeRefusals);UsbDiag(L"PipeFaults",T->PipeFaults);
    UsbDiag(L"Packets",UsbDiagClamp(T->Packets));UsbDiag(L"InKiB",UsbDiagClamp(T->InBytes/1024U));
    UsbDiag(L"Processors",KeQueryActiveProcessorCountEx(ALL_PROCESSOR_GROUPS));
    UsbDiag(L"MaxXferUs",UsbDiagClamp(T->MaxXferUs));UsbDiag(L"MaxXferEp",T->MaxXferId);
    UsbDiag(L"PeakMaxXferUs",T->PeakMaxXfer);UsbDiag(L"PeakXferEp",T->PeakXferId);
    UsbDiag(L"LastPipeFault",T->LastPipeFault);
  }
  T->WindowStart=Now;T->StartBusy=T->BusyUs;T->StartSpin=T->SpinUs;T->StartWorks=T->Works;
  T->MaxWorkUs=T->MaxGapUs=T->MaxXferUs=0;T->Passes=0;
  T->MaxXferId=0;
}
/* The host has port interrupts but no reliable notification of lost VBUS
 * or DEVCTL session. Keep one health deadline. The permanent root interrupt
 * request is not a transfer. A bound interrupt IN pipe polls in hardware.
 * EndpointLock excludes arrivals between choosing a deadline and arming it. */
static ULONG UsbServiceDelayLocked(USB_CONTROLLER *D,ULONGLONG Now) {
  ULONGLONG Delay=USB_TYPEC_POLL_US;
  ULONG Scanned=0;
  PLIST_ENTRY Link;
  if(!D->Online || D->Stopping || D->LeavingD0 || D->HostRevoked) return 0;
  if(D->KickPending || D->AddressWaiting || D->ColdStartPending) return USB_SERVICE_US;
  if(D->IsrHoldoffUntil>Now) Delay=min(Delay,D->IsrHoldoffUntil-Now);
  if((D->TypecProbe || D->RouteProbe || D->WaitingForVbus) && D->NextVbusProbe>Now)
    Delay=min(Delay,D->NextVbusProbe-Now);
  if(D->SessionRestart && D->SessionDeadline>Now) Delay=min(Delay,D->SessionDeadline-Now);
  if(!(D->Core.PortStatus&MUSB_PORT_SUSPEND)) {
    if(D->Control.Request || D->IsoPipeCount) return USB_SERVICE_US;
    for(Link=D->Endpoints.Flink;Link!=&D->Endpoints;Link=Link->Flink) {
      USB_ENDPOINT *E=CONTAINING_RECORD(Link,USB_ENDPOINT,Link);
      ULONGLONG Interval;
      ++Scanned;
      if(E->Dead || E->Stopped || !UsbWaiting(E) || !E->Device->Enabled) continue;
      // Only actual work beyond the next pass needs an early wake.
      if(Scanned>USB_EP_BUDGET) return USB_SERVICE_US;
      if(E->Type!=USB_ENDPOINT_TYPE_INTERRUPT) return USB_SERVICE_US;
      if(E->Pipe) Interval=E->PollUs;
      else Interval=E->NextPoll>Now?E->NextPoll-Now:0;
      if(Interval<=USB_SERVICE_US) return USB_SERVICE_US;
      Delay=min(Delay,Interval);
    }
  }
  return (ULONG)max(Delay,USB_SERVICE_US);
}

static void UsbWork(WDFWORKITEM Work) {
  USB_CONTROLLER *D=UsbObject(Work)->Controller; WDFREQUEST Request;
  ULONG I,Count,Pass; USB_ENDPOINT *E; uint16_t Status,Change; ULONGLONG Started,Ended;
  BOOLEAN Again=FALSE,ManagementFull=FALSE;
  WdfSpinLockAcquire(D->EndpointLock);
  if(D->WorkerThread) {
    WdfSpinLockRelease(D->EndpointLock);
    return;
  }
  if(!D->Online || D->Stopping || D->HostRevoked) {
    if(D->HostRevoked) UsbUpdatePortInterruptLocked(D,FALSE);
    D->WorkerScheduled=FALSE;
    WdfSpinLockRelease(D->EndpointLock);
    return;
  }
  D->WorkerThread=PsGetCurrentThread();
  D->WorkerScheduled=TRUE;
  D->KickPending=FALSE;
  WdfSpinLockRelease(D->EndpointLock);
  Started=UsbNow(NULL);
  if(D->Stats.LastEnd && D->Stats.PipeMask && Started-D->Stats.LastEnd>D->Stats.MaxGapUs)
    D->Stats.MaxGapUs=Started-D->Stats.LastEnd;
  D->PassProgress=FALSE;
  // Stop pipes the last pass left on a port or controller that changed,
  // before the VBUS and session paths below check the controller is idle.
  UsbAuditPipes(D);
  UsbPollVbus(D);
  if(D->Stopping) goto Done;
  if(!D->WaitingForVbus && (D->Core.PortStatus&MUSB_PORT_SUSPEND)) {
    (void)MusbHostServiceRemoteWake(&D->Core);
    if(D->Stopping) goto Done;
  }
  D->AddressWaiting=FALSE;
  for(I=0;I<8 && !D->AddressWaiting &&
      NT_SUCCESS(WdfIoQueueRetrieveNextRequest(D->Management,&Request));I++) {
    USB_REQUEST *R=UsbRequest(Request);
    if(R->Job==JobAddress) UsbRunAddress(D,R);
    else if(R->Job==JobConfigure) UsbRunConfigure(D,R);
    else UsbRunRoot(D,R);
    if(D->Stopping) goto Done;
  }
  ManagementFull=I==8;
  if(UsbGetRootPortStatus(D,&Status,&Change)==MusbOk) {
    ULONG Pending=Change&~D->LastPortChange;
    D->LastPortChange=Change;
    if(Pending) UcxRootHubPortChanged(D->RootHub);
    if(Change && NT_SUCCESS(WdfIoQueueRetrieveNextRequest(D->RootInterrupt,&Request)))
      UsbRunRoot(D,UsbRequest(Request));
  }
  // Keep URBs queued while root-hub control can still resume the port.
  // Armed pipes stay armed; a suspended bus carries no token.
  if(D->Core.PortStatus&MUSB_PORT_SUSPEND) goto Done;
  /* Passes repeat while transfers move: the next phase of a transfer (a
   * client resubmitting from its completion, the rest of a bulk transfer)
   * is served at once instead of on the next 1 ms timer tick. */
  for(Pass=0;;) {
    D->PassProgress=D->PassData=FALSE;
    InterlockedExchange(&D->WorkAgain,0);
    D->Stats.Passes++;
    UsbAuditPipes(D);
    WdfSpinLockAcquire(D->EndpointLock); Count=D->EndpointCount; WdfSpinLockRelease(D->EndpointLock);
    if(Count>USB_EP_BUDGET) Count=USB_EP_BUDGET;
    for(I=0;I<Count && !D->Stopping;I++) {
      USB_PIPE *P;
      /* Out of budget within a pass: the endpoints not yet served are at
       * the head of the list now, so the next work item starts with them. */
      if(I && UsbNow(NULL)-Started>=USB_WORK_BUDGET_US) break;
      WdfSpinLockAcquire(D->EndpointLock);
      if(IsListEmpty(&D->Endpoints)) {WdfSpinLockRelease(D->EndpointLock);break;}
      E=CONTAINING_RECORD(RemoveHeadList(&D->Endpoints),USB_ENDPOINT,Link);
      InsertTailList(&D->Endpoints,&E->Link);
      // Keep round-robin order. Admission schedules work under this lock.
      // Inflight includes completions, so a draining request cannot hide a new one.
      if(!E->Inflight && !E->Pipe &&
          (E->Type==USB_ENDPOINT_TYPE_BULK || E->Type==USB_ENDPOINT_TYPE_INTERRUPT)) {
        WdfSpinLockRelease(D->EndpointLock);
        continue;
      }
      WdfObjectReference(E->Handle);
      WdfSpinLockRelease(D->EndpointLock);
      if(!E->Dead && !E->Stopped) {
        if(E->Type==USB_ENDPOINT_TYPE_ISOCHRONOUS) UsbServiceIso(D,E);
        else if(E->Type==USB_ENDPOINT_TYPE_CONTROL) UsbServiceControl(D,E);
        else {
          P=UsbPipeFor(D,E);
          if(P) UsbServicePipe(D,E,P);
          else if(UsbNow(NULL)>=E->NextPoll &&
              NT_SUCCESS(WdfIoQueueRetrieveNextRequest(E->Pending,&Request)))
            UsbRunTransfer(D,E,UsbRequest(Request));
        }
      }
      WdfObjectDereference(E->Handle);
    }
    if(D->Stopping || ++Pass>=USB_WORK_PASSES || UsbNow(NULL)-Started>=USB_WORK_BUDGET_US ||
        (!D->PassProgress && !D->WorkAgain)) break;
  }
  // Out of passes or time with data still moving: queue the work item again
  // so other system work runs in between, without waiting for the timer.
  // Other requests wait until their deadline, so a client resubmitting a
  // failing URB at once cannot keep the worker busy.
  Again=D->PassData;
Done:
  Ended=UsbNow(NULL);
  D->Stats.Works++;D->Stats.BusyUs+=Ended-Started;D->Stats.LastEnd=Ended;
  if(Ended-Started>D->Stats.MaxWorkUs) D->Stats.MaxWorkUs=Ended-Started;
  UsbDiagStats(D,Ended);
  UsbDiagIsr(D,Ended);
  if(!D->StageRunning && D->InterruptUnmasked && !D->Stopping) {
    D->StageRunning=TRUE;
    UsbStage(D,UsbStageRunning,D->Core.PortStatus);
  }
  WdfSpinLockAcquire(D->EndpointLock);
  UsbUpdatePortInterruptLocked(D,TRUE);
  D->Published.Works=D->Stats.Works;
  D->Published.BusyUs=D->Stats.BusyUs;
  D->Published.SpinUs=D->Stats.SpinUs;
  D->Published.Packets=D->Stats.Packets;
  D->Published.PipeFaults=D->Stats.PipeFaults;
  D->WorkerThread=NULL;
  D->WorkerScheduled=FALSE;
  InterlockedExchange(&D->WorkAgain,0);
  if(Again) UsbScheduleLocked(D);
  else {
    ULONG Delay;
    if(ManagementFull) D->KickPending=TRUE;
    Delay=UsbServiceDelayLocked(D,UsbNow(NULL));
    if(Delay) WdfTimerStart(D->Timer,-(LONGLONG)Delay*10);
  }
  WdfSpinLockRelease(D->EndpointLock);
}
static void UsbTimer(WDFTIMER Timer) {
  USB_CONTROLLER *D=UsbObject(Timer)->Controller;
  WdfSpinLockAcquire(D->EndpointLock);
  if(!D->WorkerThread) UsbScheduleLocked(D);
  WdfSpinLockRelease(D->EndpointLock);
}
static void UsbSubmit(WDFQUEUE Q,WDFREQUEST R,size_t Out,size_t In,ULONG Code) {
  USB_ENDPOINT *E=UsbQueue(Q)->Endpoint; PURB U=UsbArgument(R);
  UNREFERENCED_PARAMETER(Out);UNREFERENCED_PARAMETER(In);
  if(Code!=IOCTL_INTERNAL_USB_SUBMIT_URB || !U) {UsbCompleteNow(R,STATUS_NOT_SUPPORTED);return;}
  UsbEnqueue(E->Controller,E,R,JobTransfer,U,E->Pending);
}
static void UsbIoControl(WDFQUEUE Q,WDFREQUEST R,size_t Out,size_t In,ULONG Code) {
  WDFDEVICE Device=WdfIoQueueGetDevice(Q);
  if(Code==IOCTL_MTK_USB_READ_STATS) {
    USB_CONTROLLER *D=UsbControllerContext(Device);
    MTK_USB_STATS *Stats;
    NTSTATUS S;
    if(In) {UsbCompleteNow(R,STATUS_INVALID_PARAMETER);return;}
    if(Out<sizeof(*Stats)) {UsbCompleteNow(R,STATUS_BUFFER_TOO_SMALL);return;}
    S=WdfRequestRetrieveOutputBuffer(R,sizeof(*Stats),(PVOID *)&Stats,NULL);
    if(!NT_SUCCESS(S)) {UsbCompleteNow(R,S);return;}
    // No register reads, power transition, persistent writes or packet data.
    WdfSpinLockAcquire(D->EndpointLock);
    *Stats=D->Published;
    Stats->Version=MTK_USB_STATS_VERSION;
    Stats->Size=sizeof(*Stats);
    Stats->SampleUs=UsbNow(NULL);
    Stats->Interrupts=D->IsrClaims;
    Stats->DpcRuns=D->DpcRuns;
    Stats->Reserved=0;
    WdfSpinLockRelease(D->EndpointLock);
    WdfRequestCompleteWithInformation(R,STATUS_SUCCESS,sizeof(*Stats));
    return;
  }
  if(!UcxIoDeviceControl(Device,R,Out,In,Code)) UsbCompleteNow(R,STATUS_NOT_SUPPORTED);
}
static NTSTATUS UsbManualQueue(USB_CONTROLLER *D,WDFOBJECT Parent,WDFQUEUE *Q) {
  WDF_IO_QUEUE_CONFIG C;WDF_OBJECT_ATTRIBUTES A;NTSTATUS S;
  WDF_IO_QUEUE_CONFIG_INIT(&C,WdfIoQueueDispatchManual);
  C.PowerManaged=WdfFalse;C.EvtIoCanceledOnQueue=UsbQueuedCancel;
  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&A,USB_QUEUE);A.ParentObject=Parent;
  S=WdfIoQueueCreate(D->Device,&C,&A,Q);
  if(NT_SUCCESS(S)) UsbQueue(*Q)->Controller=D;
  return S;
}
static NTSTATUS UsbCreateEndpoint(USB_DEVICE *U,PUCXENDPOINT_INIT Init,UCHAR Address,UCHAR Type,
                                  USHORT Packet,UCHAR Interval,UCHAR Transactions) {
  USB_CONTROLLER *D=U->Controller; USB_ENDPOINT *E; UCXENDPOINT Handle;NTSTATUS S;
  UCX_ENDPOINT_EVENT_CALLBACKS Events; UCX_DEFAULT_ENDPOINT_EVENT_CALLBACKS Default;
  WDF_OBJECT_ATTRIBUTES A;WDF_IO_QUEUE_CONFIG Q;
  if(Type==USB_ENDPOINT_TYPE_CONTROL) {
    UCX_DEFAULT_ENDPOINT_EVENT_CALLBACKS_INIT(&Default,UsbEndpointPurge,UsbEndpointStart,UsbEndpointAbort,UsbOkToCancel,UsbDefaultUpdate);
    UcxDefaultEndpointInitSetEventCallbacks(Init,&Default);
  } else {
    UCX_ENDPOINT_EVENT_CALLBACKS_INIT(&Events,UsbEndpointPurge,UsbEndpointStart,UsbEndpointAbort,UsbEndpointReset,UsbOkToCancel,NULL,NULL,NULL);
    UcxEndpointInitSetEventCallbacks(Init,&Events);
  }
  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&A,USB_ENDPOINT);A.EvtCleanupCallback=UsbEndpointCleanup;
  S=UcxEndpointCreate(U->Handle,&Init,&A,&Handle);if(!NT_SUCCESS(S)) return S;
  E=UsbEndpoint(Handle);E->Controller=D;E->Device=U;E->Handle=Handle;
  E->Address=Address;E->Type=Type;E->MaximumPacket=Packet;E->Interval=Interval;E->Stopped=1;
  if(Type==USB_ENDPOINT_TYPE_ISOCHRONOUS) {
    E->IsoPacketsPerFrame=UsbIsoPacketsPerFrame(U->Speed,Interval);
    E->IsoTransactions=Transactions;
    E->IsoIntervalBytes=(USHORT)(Packet*Transactions);
  }
  InitializeListHead(&E->StartLink);
  if(Type==USB_ENDPOINT_TYPE_INTERRUPT) {
    E->PollUs=U->Speed==UsbHighSpeed?(125ULL<<(Interval-1)):(ULONGLONG)Interval*1000;
    /* A Windows timer has millisecond granularity; shorter HS periods are
     * polled at 1ms. The MUSB packet transaction itself uses the descriptor. */
  }
  WDF_IO_QUEUE_CONFIG_INIT(&Q,WdfIoQueueDispatchParallel);Q.PowerManaged=WdfFalse;
  Q.EvtIoInternalDeviceControl=UsbSubmit;
  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&A,USB_QUEUE);A.ParentObject=Handle;
  S=WdfIoQueueCreate(D->Device,&Q,&A,&E->Incoming);if(!NT_SUCCESS(S)) return S;
  UsbQueue(E->Incoming)->Controller=D;UsbQueue(E->Incoming)->Endpoint=E;
  S=UsbManualQueue(D,Handle,&E->Pending);if(!NT_SUCCESS(S)) return S;
  UsbQueue(E->Pending)->Endpoint=E;
  WdfSpinLockAcquire(D->EndpointLock);
  if(D->Stopping) {WdfSpinLockRelease(D->EndpointLock);return STATUS_DEVICE_NOT_READY;}
  InsertTailList(&D->Endpoints,&E->Link);E->Listed=TRUE;D->EndpointCount++;WdfSpinLockRelease(D->EndpointLock);
  if(Type==USB_ENDPOINT_TYPE_CONTROL) U->DefaultEndpoint=E;
  UcxEndpointSetWdfIoQueue(Handle,E->Incoming);return STATUS_SUCCESS;
}
static NTSTATUS UsbDefaultEndpointAdd(UCXCONTROLLER C,UCXUSBDEVICE Device,ULONG Packet,PUCXENDPOINT_INIT Init) {
  USB_DEVICE *U=UsbDeviceContext(Device);UNREFERENCED_PARAMETER(C);
  if((Packet!=8 && Packet!=16 && Packet!=32 && Packet!=64) || (U->Speed==UsbLowSpeed && Packet!=8) ||
      (U->Speed==UsbHighSpeed && Packet!=64)) return STATUS_INVALID_PARAMETER;
  return UsbCreateEndpoint(U,Init,0,USB_ENDPOINT_TYPE_CONTROL,(USHORT)Packet,0,0);
}
static NTSTATUS UsbEndpointAdd(UCXCONTROLLER C,UCXUSBDEVICE Device,PUSB_ENDPOINT_DESCRIPTOR Desc,ULONG Bytes,
    PUSB_SUPERSPEED_ENDPOINT_COMPANION_DESCRIPTOR Super,PUCXENDPOINT_INIT Init) {
  USB_DEVICE *U=UsbDeviceContext(Device);UCHAR Type;USHORT Packet;UNREFERENCED_PARAMETER(C);
  if(!Desc || Super || Bytes<sizeof(*Desc) || Desc->bLength<sizeof(*Desc) ||
      Desc->bDescriptorType!=USB_ENDPOINT_DESCRIPTOR_TYPE || !(Desc->bEndpointAddress&15) || (Desc->bEndpointAddress&0x70)) return STATUS_INVALID_PARAMETER;
  Type=Desc->bmAttributes&USB_ENDPOINT_TYPE_MASK;Packet=Desc->wMaxPacketSize;
  if(Type==USB_ENDPOINT_TYPE_ISOCHRONOUS) {
    USHORT Payload,IntervalBytes;
    UCHAR Transactions;
    if(!UsbIsoPacketsPerFrame(U->Speed,Desc->bInterval) ||
        !UsbIsoDecodePayload(U->Speed,Desc->bInterval,Packet,&Payload,&Transactions,&IntervalBytes))
      return STATUS_NOT_SUPPORTED;
    return UsbCreateEndpoint(U,Init,Desc->bEndpointAddress,Type,Payload,Desc->bInterval,Transactions);
  }
  if((Type!=USB_ENDPOINT_TYPE_BULK && Type!=USB_ENDPOINT_TYPE_INTERRUPT) || !Packet || Packet>512 ||
      (U->Speed==UsbLowSpeed && (Type!=USB_ENDPOINT_TYPE_INTERRUPT || Packet>8)) ||
      (U->Speed==UsbFullSpeed && Packet>64) ||
      (Type==USB_ENDPOINT_TYPE_INTERRUPT && (!Desc->bInterval || (U->Speed==UsbHighSpeed && Desc->bInterval>16))))
    return STATUS_NOT_SUPPORTED;
  return UsbCreateEndpoint(U,Init,Desc->bEndpointAddress,Type,Packet,Desc->bInterval,0);
}
static void UsbEndpointCleanup(WDFOBJECT Object) {
  USB_ENDPOINT *E=UsbEndpoint(Object);USB_CONTROLLER *D=E->Controller;
  if(!D) return;
  WdfSpinLockAcquire(D->EndpointLock);
  E->Dead=1;E->Stopped=1;
  if(E->Listed) {RemoveEntryList(&E->Link);E->Listed=FALSE;D->EndpointCount--;}
  if(E->Device && E->Device->DefaultEndpoint==E) E->Device->DefaultEndpoint=NULL;
  WdfSpinLockRelease(D->EndpointLock);
}
static void UsbMaybeStopComplete(USB_ENDPOINT *E) {
  USB_CONTROLLER *D=E->Controller;LONG Kind=0;WDFREQUEST DisableRequest=NULL;
  WdfSpinLockAcquire(D->EndpointLock);
  if(!E->Purges && !E->Inflight && E->StopKind && E->QueueStopIssued && !E->QueueStartActive &&
      (E->Type!=USB_ENDPOINT_TYPE_ISOCHRONOUS || !E->Pipe)) {
    Kind=E->StopKind;E->StopKind=0;E->QueueStopIssued=0;E->QueueStopPending=0;
    if((Kind&USB_STOP_DEVICE_DISABLE) && E->Device) {
      DisableRequest=E->Device->DisableRequest;
      E->Device->DisableRequest=NULL;
    }
  }
  WdfSpinLockRelease(D->EndpointLock);
  if(Kind) {
    if(Kind&USB_STOP_PURGE) UcxEndpointPurgeComplete(E->Handle);
    if(Kind&USB_STOP_ABORT) UcxEndpointAbortComplete(E->Handle);
    if(DisableRequest) {
      UsbCompleteNow(DisableRequest,STATUS_SUCCESS);
      WdfObjectDereference((WDFOBJECT)DisableRequest);
    }
    WdfObjectDereference(E->Handle);
  }
}
static void UsbPurgeDone(WDFQUEUE Q,WDFCONTEXT Context) {
  USB_ENDPOINT *E=Context;UNREFERENCED_PARAMETER(Q);
  InterlockedDecrement(&E->Purges);UsbMaybeStopComplete(E);
}
static BOOLEAN UsbPrepareEndpointStopLocked(USB_ENDPOINT *E) {
  if(!E->StopKind || E->QueueStartDispatching || E->QueueStopIssued)return FALSE;
  E->QueueStopPending=0;E->QueueStopIssued=1;E->Purges=2;WdfObjectReference(E->Handle);return TRUE;
}
static VOID UsbIssueEndpointStop(USB_ENDPOINT *E) {
  WdfIoQueueStopAndPurge(E->Incoming,UsbPurgeDone,E);
  WdfIoQueueStopAndPurge(E->Pending,UsbPurgeDone,E);
}
static void UsbStopEndpoint(USB_ENDPOINT *E,LONG Kind) {
  USB_CONTROLLER *D=E->Controller;BOOLEAN Start,CheckComplete;
  WdfSpinLockAcquire(D->EndpointLock);
  E->Stopped=1;
  E->StopKind|=Kind;
  if(E->Pipe) UsbScheduleLocked(D); // disarm a polled pipe without waiting for bInterval
  Start=UsbPrepareEndpointStopLocked(E);CheckComplete=E->QueueStopIssued;
  if(!Start && !CheckComplete)E->QueueStopPending=1;
  WdfSpinLockRelease(D->EndpointLock);
  if(Start)UsbIssueEndpointStop(E);
  else if(CheckComplete)UsbMaybeStopComplete(E);
}
static void UsbEndpointPurge(UCXCONTROLLER C,UCXENDPOINT E) {UNREFERENCED_PARAMETER(C);UsbStopEndpoint(UsbEndpoint(E),USB_STOP_PURGE);}
static void UsbEndpointAbort(UCXCONTROLLER C,UCXENDPOINT E) {UNREFERENCED_PARAMETER(C);UsbStopEndpoint(UsbEndpoint(E),USB_STOP_ABORT);}
static BOOLEAN UsbEndpointStartBeginLocked(USB_ENDPOINT *E,BOOLEAN EnableDevice,BOOLEAN RequireEnabled,BOOLEAN RequireNotStopped) {
  USB_CONTROLLER *D=E->Controller;
  if(!D->Online || D->Stopping || E->Dead || E->StopKind || E->QueueStartActive ||
      E->StartListed || E->QueueStopPending || E->QueueStopIssued || E->ConfigStopPending ||
      (RequireEnabled && !E->Device->Enabled) || (RequireNotStopped && E->Stopped))return FALSE;
  if(EnableDevice)E->Device->Enabled=1;
  E->Stopped=0;E->QueueStartActive=1;E->QueueStartDispatching=1;E->QueueStartThread=PsGetCurrentThread();
  InsertTailList(&D->QueueStartingEndpoints,&E->StartLink);E->StartListed=TRUE;
  if(D->QueueStartsActive++==0)KeClearEvent(&D->QueueStartsDrained);
  WdfObjectReference(E->Handle);WdfObjectReference(D->Device);return TRUE;
}
static BOOLEAN UsbEndpointStartFinish(USB_ENDPOINT *E) {
  USB_CONTROLLER *D=E->Controller;BOOLEAN Stop,Started;
  /* WdfIoQueueStart can synchronously dispatch EvtIo callbacks. No driver
   * lock is held here; QueueStartActive and object references protect state. */
  WdfIoQueueStart(E->Pending);WdfIoQueueStart(E->Incoming);WdfWorkItemEnqueue(D->Worker);
  WdfSpinLockAcquire(D->EndpointLock);
  E->QueueStartDispatching=0;
  Stop=UsbPrepareEndpointStopLocked(E);
  Started=D->Online && !D->Stopping && !E->Dead && !E->Stopped && !E->StopKind && E->Device->Enabled;
  WdfSpinLockRelease(D->EndpointLock);
  if(Stop)UsbIssueEndpointStop(E);
  WdfSpinLockAcquire(D->EndpointLock);
  if(E->StartListed) {RemoveEntryList(&E->StartLink);E->StartListed=FALSE;}
  E->QueueStartActive=0;E->QueueStartDispatching=0;E->QueueStartThread=NULL;
  D->QueueStartsActive--;if(D->QueueStartsActive==0)KeSetEvent(&D->QueueStartsDrained,IO_NO_INCREMENT,FALSE);
  WdfSpinLockRelease(D->EndpointLock);
  /* A synchronous WDF purge callback may have drained both queues while the
   * start pin still prevented stop completion. Recheck after dropping it. */
  UsbMaybeStopComplete(E);
  WdfObjectDereference(E->Handle);WdfObjectDereference(D->Device);return Started;
}
static BOOLEAN UsbQueueStartCurrentThreadLocked(USB_CONTROLLER *D) {
  PLIST_ENTRY Link;
  for(Link=D->QueueStartingEndpoints.Flink;Link!=&D->QueueStartingEndpoints;Link=Link->Flink) {
    USB_ENDPOINT *E=CONTAINING_RECORD(Link,USB_ENDPOINT,StartLink);
    if(E->QueueStartThread==PsGetCurrentThread())return TRUE;
  }
  return FALSE;
}
static BOOLEAN UsbOnRequestThreadLocked(USB_CONTROLLER *D) {
  return D->WorkerThread==PsGetCurrentThread() ||
      (D->QueueStartsActive && UsbQueueStartCurrentThreadLocked(D));
}
static NTSTATUS UsbWaitForQueueStarts(USB_CONTROLLER *D) {
  BOOLEAN Wait;
  WdfSpinLockAcquire(D->EndpointLock);Wait=D->QueueStartsActive!=0;WdfSpinLockRelease(D->EndpointLock);
  if(!Wait)return STATUS_SUCCESS;
  return KeWaitForSingleObject(&D->QueueStartsDrained,Executive,KernelMode,FALSE,NULL);
}
static void UsbEndpointStart(UCXCONTROLLER C,UCXENDPOINT Endpoint) {
  USB_ENDPOINT *E=UsbEndpoint(Endpoint);USB_CONTROLLER *D=E->Controller;BOOLEAN Start;UNREFERENCED_PARAMETER(C);
  WdfSpinLockAcquire(D->EndpointLock);Start=UsbEndpointStartBeginLocked(E,FALSE,TRUE,FALSE);WdfSpinLockRelease(D->EndpointLock);
  if(Start)(void)UsbEndpointStartFinish(E);
}
static void UsbOkToCancel(UCXENDPOINT E) {UNREFERENCED_PARAMETER(E);}
static void UsbEndpointReset(UCXCONTROLLER C,UCXENDPOINT Endpoint,WDFREQUEST R) {
  USB_ENDPOINT *E=UsbEndpoint(Endpoint);PENDPOINT_RESET P=UsbArgument(R);UNREFERENCED_PARAMETER(C);
  if(!P || P->Size<sizeof(*P) || P->Endpoint!=Endpoint) {UsbCompleteNow(R,STATUS_INVALID_PARAMETER);return;}
  /* UCX forwards a pipe reset for a running endpoint as well: USBHUB3 sends it
   * after its CLEAR_FEATURE(ENDPOINT_HALT), with no abort before. Like Linux
   * usb_hcd_reset_endpoint (hcd.c; musb has no endpoint_reset), the reset is
   * the data toggle: the next transaction starts with DATA0. */
  if(!(P->Flags&FlagEndpointResetPreserveTransferState)) {
    // The worker reprograms a pipe whose epoch changed, with this toggle.
    WdfSpinLockAcquire(E->Controller->EndpointLock);
    E->Toggle=0;E->PipeEpoch++;
    WdfSpinLockRelease(E->Controller->EndpointLock);
  }
  UsbCompleteNow(R,STATUS_SUCCESS);
}
static void UsbDefaultUpdate(UCXCONTROLLER C,WDFREQUEST R) {
  PDEFAULT_ENDPOINT_UPDATE P=UsbArgument(R);USB_ENDPOINT *E;UNREFERENCED_PARAMETER(C);
  if(!P || P->Size<sizeof(*P) || !P->DefaultEndpoint) {UsbCompleteNow(R,STATUS_INVALID_PARAMETER);return;}
  E=UsbEndpoint(P->DefaultEndpoint);
  if(
      (P->MaxPacketSize!=8 && P->MaxPacketSize!=16 && P->MaxPacketSize!=32 && P->MaxPacketSize!=64) ||
      (E->Device->Speed==UsbLowSpeed && P->MaxPacketSize!=8) ||
      (E->Device->Speed==UsbHighSpeed && P->MaxPacketSize!=64)) {UsbCompleteNow(R,STATUS_INVALID_PARAMETER);return;}
  E->MaximumPacket=(USHORT)P->MaxPacketSize;UsbCompleteNow(R,STATUS_SUCCESS);
}
static void UsbDeviceCleanup(WDFOBJECT Object) {
  USB_DEVICE *U=UsbDeviceContext(Object);USB_CONTROLLER *D=U->Controller;
  if(!D) return;
  // Keep the address reserved across a reset or a failed SET_ADDRESS.
  WdfSpinLockAcquire(D->EndpointLock);
  if(U->ReservedAddress) {
    D->AddressInUse[U->ReservedAddress]=FALSE;
    U->ReservedAddress=0;
  }
  WdfSpinLockRelease(D->EndpointLock);
}
static NTSTATUS UsbDeviceAdd(UCXCONTROLLER C,PUCXUSBDEVICE_INFO Info,PUCXUSBDEVICE_INIT Init) {
    T70_TRACE_ENTRY();
  USB_CONTROLLER *D=UsbObject(C)->Controller;USB_DEVICE *U;UCXUSBDEVICE Device;NTSTATUS S;
  UCX_USBDEVICE_EVENT_CALLBACKS Events;WDF_OBJECT_ATTRIBUTES A;
  if(!Init || !Info || Info->Size<sizeof(*Info) || (Info->DeviceSpeed!=UsbLowSpeed && Info->DeviceSpeed!=UsbFullSpeed && Info->DeviceSpeed!=UsbHighSpeed) ||
      Info->PortPath.PortPathDepth<1 || Info->PortPath.PortPathDepth>MAX_USB_DEVICE_DEPTH ||
      Info->PortPath.PortPath[0]!=1) return (NTSTATUS)T70_TRACE_RESULT(STATUS_NOT_SUPPORTED);
  UCX_USBDEVICE_EVENT_CALLBACKS_INIT(&Events,UsbConfigure,UsbEnable,UsbDisable,UsbResetDevice,UsbAddressDevice,
      UsbUpdateDevice,UsbHubInfo,UsbDefaultEndpointAdd,UsbEndpointAdd);
  UcxUsbDeviceInitSetEventCallbacks(Init,&Events);
  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&A,USB_DEVICE);A.EvtCleanupCallback=UsbDeviceCleanup;
  S=UcxUsbDeviceCreate(C,&Init,&A,&Device);if(!NT_SUCCESS(S)) return (NTSTATUS)T70_TRACE_RESULT(S);
  U=UsbDeviceContext(Device);U->Handle=Device;U->Controller=D;U->Speed=Info->DeviceSpeed;
  U->TtHub=Info->TtHub;U->Path=Info->PortPath;return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}
static void UsbEnable(UCXCONTROLLER C,WDFREQUEST R) {
  PUSBDEVICE_ENABLE P=UsbArgument(R);USB_DEVICE *U;USB_ENDPOINT *E;USB_CONTROLLER *D;NTSTATUS S=STATUS_SUCCESS;BOOLEAN Start=FALSE,Started=FALSE;
  if(!P || P->Size<sizeof(*P) || !P->UsbDevice || !P->DefaultEndpoint) {UsbCompleteNow(R,STATUS_INVALID_PARAMETER);return;}
  U=UsbDeviceContext(P->UsbDevice);E=UsbEndpoint(P->DefaultEndpoint);D=U->Controller;
  if(!D || D->Ucx!=C || U->Handle!=P->UsbDevice || E->Handle!=P->DefaultEndpoint || E->Controller!=D || E->Device!=U) {
    UsbCompleteNow(R,STATUS_INVALID_PARAMETER);return;
  }
  WdfSpinLockAcquire(D->EndpointLock);
  if(D->Stopping || !D->Online) S=STATUS_DEVICE_NOT_READY;
  else if(U->DefaultEndpoint!=E) S=STATUS_INVALID_PARAMETER;
  else if(E->Dead) S=STATUS_DEVICE_NOT_READY;
  else if(U->DisableRequest || E->StopKind || E->QueueStartActive || E->ConfigStopPending) S=STATUS_DEVICE_BUSY;
  else Start=UsbEndpointStartBeginLocked(E,TRUE,FALSE,FALSE);
  if(!Start && S==STATUS_SUCCESS)S=STATUS_DEVICE_NOT_READY;
  WdfSpinLockRelease(D->EndpointLock);
  if(Start) {Started=UsbEndpointStartFinish(E);if(!Started)S=STATUS_DEVICE_BUSY;}
  UsbCompleteNow(R,S);
}
static void UsbDisable(UCXCONTROLLER C,WDFREQUEST R) {
  PUSBDEVICE_DISABLE P=UsbArgument(R);USB_DEVICE *U;USB_ENDPOINT *E;USB_CONTROLLER *D;NTSTATUS S=STATUS_SUCCESS;
  if(!P || P->Size<sizeof(*P) || !P->UsbDevice || !P->DefaultEndpoint) {UsbCompleteNow(R,STATUS_INVALID_PARAMETER);return;}
  U=UsbDeviceContext(P->UsbDevice);E=UsbEndpoint(P->DefaultEndpoint);D=U->Controller;
  if(!D || D->Ucx!=C || U->Handle!=P->UsbDevice || E->Handle!=P->DefaultEndpoint ||
      E->Controller!=D || E->Device!=U || !E->Incoming || !E->Pending) {
    UsbCompleteNow(R,STATUS_INVALID_PARAMETER);return;
  }
  WdfSpinLockAcquire(D->EndpointLock);
  if(U->DefaultEndpoint!=E) S=STATUS_INVALID_PARAMETER;
  else if(U->DisableRequest) S=STATUS_DEVICE_BUSY;
  else {
    U->Enabled=0;U->Address=0;
    if(E->Stopped && !E->StopKind && !E->Inflight) {
      WdfSpinLockRelease(D->EndpointLock);UsbCompleteNow(R,STATUS_SUCCESS);return;
    }
    E->Stopped=1;
    WdfObjectReference((WDFOBJECT)R);
    U->DisableRequest=R;
  }
  WdfSpinLockRelease(D->EndpointLock);
  if(!NT_SUCCESS(S)) {UsbCompleteNow(R,S);return;}
  UsbStopEndpoint(E,USB_STOP_DEVICE_DISABLE);
}
static void UsbResetDevice(UCXCONTROLLER C,WDFREQUEST R) {
  PUSBDEVICE_RESET P=UsbArgument(R);USB_DEVICE *U;USB_CONTROLLER *D;PLIST_ENTRY Link;NTSTATUS S=STATUS_SUCCESS;
  if(!P || P->Size<sizeof(*P) || !P->UsbDevice) {UsbCompleteNow(R,STATUS_INVALID_PARAMETER);return;}
  U=UsbDeviceContext(P->UsbDevice);D=U->Controller;
  if(!D || D->Ucx!=C || U->Handle!=P->UsbDevice) {UsbCompleteNow(R,STATUS_INVALID_PARAMETER);return;}
  WdfSpinLockAcquire(D->EndpointLock);
  if(D->Stopping || !D->Online) S=STATUS_DEVICE_NOT_READY;
  else if(U->DisableRequest) S=STATUS_DEVICE_BUSY;
  else {
    for(Link=D->Endpoints.Flink;Link!=&D->Endpoints;Link=Link->Flink) {
      USB_ENDPOINT *E=CONTAINING_RECORD(Link,USB_ENDPOINT,Link);
      if(E->Device==U && (E->Inflight || E->QueueStartActive || E->StopKind || E->ConfigStopPending)) {
        S=STATUS_DEVICE_BUSY;break;
      }
    }
    if(S==STATUS_SUCCESS) {
      /* UCX reports that the bus reset already happened. Mirror its default
       * address/toggle state; do not claim a hardware reset or re-enable. */
      U->Address=0;
      for(Link=D->Endpoints.Flink;Link!=&D->Endpoints;Link=Link->Flink) {
        USB_ENDPOINT *E=CONTAINING_RECORD(Link,USB_ENDPOINT,Link);
        if(E->Device==U) {E->Toggle=0;E->PipeEpoch++;}
      }
    }
  }
  WdfSpinLockRelease(D->EndpointLock);UsbCompleteNow(R,S);
}
static void UsbAddressDevice(UCXCONTROLLER C,WDFREQUEST R) {
  USB_CONTROLLER *D=UsbObject(C)->Controller;UsbEnqueue(D,NULL,R,JobAddress,NULL,D->Management);
}
static void UsbUpdateDevice(UCXCONTROLLER C,WDFREQUEST R) {
  PUSBDEVICE_UPDATE P=UsbArgument(R);UNREFERENCED_PARAMETER(C);
  if(!P || P->Size<sizeof(*P) || !P->UsbDevice) {UsbCompleteNow(R,STATUS_INVALID_PARAMETER);return;}
  UsbCompleteNow(R,STATUS_SUCCESS);
}
static void UsbHubInfo(UCXCONTROLLER C,WDFREQUEST R) {
  PUSBDEVICE_HUB_INFO P=UsbArgument(R);UNREFERENCED_PARAMETER(C);
  if(!P || P->Size<sizeof(*P) || !P->UsbDevice || P->NumberOfPorts>127 || P->NumberOfTTs>127) {UsbCompleteNow(R,STATUS_INVALID_PARAMETER);return;}
  UsbDeviceContext(P->UsbDevice)->MultiTt=P->NumberOfTTs>1;UsbCompleteNow(R,STATUS_SUCCESS);
}
static void UsbConfigure(UCXCONTROLLER C,WDFREQUEST R) {
  USB_CONTROLLER *D=UsbObject(C)->Controller;
  UsbEnqueue(D,NULL,R,JobConfigure,NULL,D->Management);
}
static NTSTATUS UsbCapability(UCXCONTROLLER C,PGUID G,ULONG Bytes,PVOID Out,PULONG Result) {
  UNREFERENCED_PARAMETER(C);UNREFERENCED_PARAMETER(G);UNREFERENCED_PARAMETER(Bytes);UNREFERENCED_PARAMETER(Out);
  if(Result) *Result=0;
  /* No USB3, streams, offload, DMA or asynchronous TT cancel capability. */
  return STATUS_NOT_SUPPORTED;
}
static NTSTATUS UsbFrame(UCXCONTROLLER C,PULONG Frame) {
  USB_CONTROLLER *D=UsbObject(C)->Controller;
  if(!Frame) return STATUS_DEVICE_NOT_READY;
  return UsbCurrentFrame(D,Frame)?STATUS_SUCCESS:STATUS_DEVICE_NOT_READY;
}
static void UsbRootControl(UCXROOTHUB Hub,WDFREQUEST R) {
  USB_CONTROLLER *D=UsbObject(Hub)->Controller;UsbEnqueue(D,NULL,R,JobRootControl,UsbArgument(R),D->Management);
}
static void UsbRootInterrupt(UCXROOTHUB Hub,WDFREQUEST R) {
  USB_CONTROLLER *D=UsbObject(Hub)->Controller;
  UsbEnqueue(D,NULL,R,JobRootInterrupt,UsbArgument(R),D->RootInterrupt);
}
static void UsbRootInfo(UCXROOTHUB H,WDFREQUEST R) {
  PROOTHUB_INFO P=UsbArgument(R);UNREFERENCED_PARAMETER(H);
  if(!P || P->Size<sizeof(*P)) {UsbCompleteNow(R,STATUS_INVALID_PARAMETER);return;}
  P->ControllerType=ControllerTypeSoftXhci;P->NumberOf20Ports=1;P->NumberOf30Ports=0;
  P->MaxU1ExitLatency=0;P->MaxU2ExitLatency=0;UsbCompleteNow(R,STATUS_SUCCESS);
}
static void UsbRoot20Info(UCXROOTHUB H,WDFREQUEST R) {
  PROOTHUB_20PORTS_INFO P=UsbArgument(R);PROOTHUB_20PORT_INFO Port;UNREFERENCED_PARAMETER(H);
  if(!P || P->Size<sizeof(*P) || P->NumberOfPorts!=1 || P->PortInfoSize<sizeof(*Port) || !P->PortInfoArray || !P->PortInfoArray[0]) {UsbCompleteNow(R,STATUS_INVALID_PARAMETER);return;}
  Port=P->PortInfoArray[0];Port->PortNumber=1;Port->MinorRevision=0;Port->HubDepth=0;
  Port->Removable=TriStateTrue;Port->IntegratedHubImplemented=TriStateUnknown;Port->DebugCapable=TriStateFalse;
  RtlZeroMemory(&Port->ControllerUsb20HardwareLpmFlags,sizeof(Port->ControllerUsb20HardwareLpmFlags));UsbCompleteNow(R,STATUS_SUCCESS);
}
static void UsbRoot30Info(UCXROOTHUB H,WDFREQUEST R) {
  PROOTHUB_30PORTS_INFO P=UsbArgument(R);UNREFERENCED_PARAMETER(H);
  UsbCompleteNow(R,P && P->Size>=sizeof(*P) && !P->NumberOfPorts?STATUS_SUCCESS:STATUS_INVALID_PARAMETER);
}
static BOOLEAN UsbValidHandoffPowerPath(ULONG Revision,ULONG Flags,ULONG Path) {
  if(Revision==USB_HANDOFF_REVISION_LEGACY)
    return Flags==MUSB_READY_REQUIRED && Path==USB_HANDOFF_PATH_LEGACY;
  if(Revision==USB_HANDOFF_REVISION_POWER_PATH)
    return (Flags==USB_HANDOFF_FLAGS_TYPEC_SOURCE &&
        (Path==USB_HANDOFF_PATH_TYPEC_SOURCE || Path==USB_HANDOFF_PATH_TYPEC_ONLY)) ||
        (Flags==USB_HANDOFF_FLAGS_ID_LOW_HUB_POWER && Path==USB_HANDOFF_PATH_ID_LOW_HUB_POWER);
  return FALSE;
}
typedef struct {
  ULONG Flags,PowerPath;
  USHORT PortStatus;
  USHORT PortChange;
} USB_HANDOFF_STATE;

static BOOLEAN UsbValidHandoff(USB_CONTROLLER *D,USB_HANDOFF_STATE *State) {
  ULONG V[16],I;
  if(!D->Handoff || !State) return FALSE;
  *State=(USB_HANDOFF_STATE){0};
  for(I=0;I<16;I++) V[I]=READ_REGISTER_ULONG(D->Handoff+I);
  KeMemoryBarrier();
  if(READ_REGISTER_ULONG(D->Handoff)!=1 || V[0]!=1 ||
      !UsbValidHandoffPowerPath(V[1],V[2],V[15]) || V[3]!=USB_BASE || V[4]!=USB_BYTES ||
      V[5]!=MTK_MUSB_PLATFORM_PHY_BASE || V[6]!=MTK_MUSB_PLATFORM_PHY_BYTES || V[7]!=USB_GSIV || V[8]!=16 || V[9]!=1 ||
      V[10]!=MUSB_HOST_FIFO_PROFILE || V[11]!=MUSB_HOST_CONNECT_DISCONNECT_MASK ||
      V[14]!=1 || (V[12]&~0x0703U)!=0 || !(V[12]&MUSB_PORT_POWER) ||
      (V[12]&0x600)==0x600 || (V[13]&~0x1fU)!=0 ||
      (!(V[12]&MUSB_PORT_CONNECTION) && V[12]!=MUSB_PORT_POWER)) {
    return FALSE;
  }
  *State=(USB_HANDOFF_STATE){V[2],V[15],(USHORT)V[12],(USHORT)V[13]};
  return TRUE;
}
static BOOLEAN UsbHostDevctlReady(USB_CONTROLLER *D) {
  return (READ_REGISTER_UCHAR(D->Registers+USB_DEVCTL_REGISTER)&USB_DEVCTL_HOST_READY_MASK)==USB_DEVCTL_HOST_READY_VALUE;
}
static BOOLEAN UsbHostPhyReady(USB_CONTROLLER *D) {
  ULONG Acr1,Acr6,Dtm0,Dtm1;
  if(!D->Phy) return TRUE;  // Older DSDTs supply only the controller and handoff record.
  Acr1=READ_REGISTER_ULONG((PULONG)(D->Phy+MTK_MUSB_PLATFORM_PHY_ACR1));
  Acr6=READ_REGISTER_ULONG((PULONG)(D->Phy+MTK_MUSB_PLATFORM_PHY_ACR6));
  Dtm0=READ_REGISTER_ULONG((PULONG)(D->Phy+MTK_MUSB_PLATFORM_PHY_DTM0));
  Dtm1=READ_REGISTER_ULONG((PULONG)(D->Phy+MTK_MUSB_PLATFORM_PHY_DTM1));
  return MtkMusbPlatformHostPhyConfigured(Acr1,Acr6,Dtm0,Dtm1)!=0;
}
static void UsbPowerQueues(USB_CONTROLLER *D,BOOLEAN Start);
static VOID CopyAcpiIntegerBytes(PVOID Destination,const __unaligned UCHAR *Source,ULONG Bytes) {
  UCHAR *Output=(UCHAR *)Destination;
  ULONG Index;
  for (Index=0;Index<Bytes;Index++) Output[Index]=Source[Index];
}
static BOOLEAN UsbFirmwareInteger32(PACPI_METHOD_ARGUMENT Argument,PULONG Value) {
  ULONGLONG Wide;
  if(!Argument||!Value||Argument->Type!=ACPI_METHOD_ARGUMENT_INTEGER) return FALSE;
  if(Argument->DataLength==sizeof(ULONG)) { CopyAcpiIntegerBytes(Value,Argument->Data,sizeof(*Value)); return TRUE; }
  if(Argument->DataLength!=sizeof(ULONGLONG)) return FALSE;
  CopyAcpiIntegerBytes(&Wide,Argument->Data,sizeof(Wide));
  if(Wide>MAXULONG) return FALSE;
  *Value=(ULONG)Wide; return TRUE;
}
static NTSTATUS UsbEvaluateAcpiInteger(USB_CONTROLLER *D,PVOID Input,ULONG InputSize,PULONG Value) {
  UCHAR Buffer[sizeof(ACPI_EVAL_OUTPUT_BUFFER)+8]={0};
  PACPI_EVAL_OUTPUT_BUFFER Out=(PACPI_EVAL_OUTPUT_BUFFER)Buffer;WDF_MEMORY_DESCRIPTOR A,B;
  WDF_REQUEST_SEND_OPTIONS O;ULONG_PTR Returned=0;NTSTATUS S;
  WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&A,Input,InputSize);WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&B,Buffer,sizeof(Buffer));
  WDF_REQUEST_SEND_OPTIONS_INIT(&O,WDF_REQUEST_SEND_OPTION_TIMEOUT);WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&O,WDF_REL_TIMEOUT_IN_SEC(1));
  S=WdfIoTargetSendIoctlSynchronously(WdfDeviceGetIoTarget(D->Device),NULL,IOCTL_ACPI_EVAL_METHOD,&A,&B,&O,&Returned);
  if(!NT_SUCCESS(S)) return S;
  if(Returned<sizeof(ACPI_EVAL_OUTPUT_BUFFER) || Returned>sizeof(Buffer) ||
      Out->Signature!=ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE || Out->Count!=1 || Out->Length>Returned ||
      Out->Length<sizeof(ACPI_EVAL_OUTPUT_BUFFER) ||
      Out->Length<FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER,Argument[0].Data)+Out->Argument[0].DataLength ||
      Returned<FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER,Argument[0].Data)+Out->Argument[0].DataLength ||
      !UsbFirmwareInteger32(&Out->Argument[0],Value))
    return STATUS_DEVICE_NOT_READY;
  return STATUS_SUCCESS;
}
static NTSTATUS UsbAcpiInteger(USB_CONTROLLER *D,const char Name[4],PULONG Value) {
  ACPI_EVAL_INPUT_BUFFER In={0};
  In.Signature=ACPI_EVAL_INPUT_BUFFER_SIGNATURE;RtlCopyMemory(In.MethodName,Name,4);
  return UsbEvaluateAcpiInteger(D,&In,sizeof(In),Value);
}

static void UsbCloseTarget(WDFIOTARGET *Slot) {
  WDFIOTARGET Target=*Slot;
  *Slot=NULL;
  if(Target) {
    WdfIoTargetClose(Target);
    WdfObjectDelete(Target);
  }
}
static void UsbCloseTcpc(USB_CONTROLLER *D) {
  UsbCloseTarget(&D->TcpcTarget);
}

static NTSTATUS UsbOpenConnection(USB_CONTROLLER *D,ULONGLONG Connection,ACCESS_MASK Access,ULONG Share,
    WDFIOTARGET *Out) {
  static const WCHAR Prefix[]=RESOURCE_HUB_DEVICE_NAME_PREFIX;
  static const WCHAR Hex[]=L"0123456789abcdef";
  WCHAR NameBuffer[RESOURCE_HUB_PATH_CHARS];
  UNICODE_STRING Name={sizeof(NameBuffer)-sizeof(WCHAR),sizeof(NameBuffer),NameBuffer};
  WDF_IO_TARGET_OPEN_PARAMS Open;
  WDFIOTARGET Target;
  // The Resource Hub file name is the full, zero-padded hexadecimal connection ID.
  RtlCopyMemory(NameBuffer,Prefix,sizeof(Prefix)-sizeof(WCHAR));
  for(ULONG Digit=0;Digit<RESOURCE_HUB_FILE_CHARS-1;Digit++) {
    ULONG Shift=(ULONG)(RESOURCE_HUB_FILE_CHARS-2-Digit)*4;
    NameBuffer[ARRAYSIZE(Prefix)-1+Digit]=Hex[(Connection>>Shift)&0xf];
  }
  NameBuffer[ARRAYSIZE(NameBuffer)-1]=UNICODE_NULL;
  NTSTATUS Status=WdfIoTargetCreate(D->Device,WDF_NO_OBJECT_ATTRIBUTES,&Target);
  if(Status!=STATUS_SUCCESS) return Status;
  WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&Open,&Name,Access);
  Open.ShareAccess=Share;
  Open.CreateDisposition=FILE_OPEN;
  Open.FileAttributes=FILE_ATTRIBUTE_NORMAL;
  Status=WdfIoTargetOpen(Target,&Open);
  if(Status==STATUS_SUCCESS) *Out=Target;
  else WdfObjectDelete(Target);
  return Status;
}
static NTSTATUS UsbOpenTcpc(USB_CONTROLLER *D) {
  return UsbOpenConnection(D,D->TcpcConnection,GENERIC_READ|GENERIC_WRITE,
      FILE_SHARE_READ|FILE_SHARE_WRITE,&D->TcpcTarget);
}

static NTSTATUS UsbTcpcIoctl(WDFIOTARGET Target,ULONG Code,PWDF_MEMORY_DESCRIPTOR Input,PULONG_PTR Bytes) {
  WDF_REQUEST_SEND_OPTIONS Options;
  WDF_REQUEST_SEND_OPTIONS_INIT(&Options,WDF_REQUEST_SEND_OPTION_TIMEOUT);
  WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&Options,WDF_REL_TIMEOUT_IN_MS(50));
  return WdfIoTargetSendIoctlSynchronously(Target,NULL,Code,Input,NULL,&Options,Bytes);
}

/* Stock husb311_read_device and husb311_write_device: five attempts, 100 us
 * apart. The stock SC8989x driver sends each transfer once. */
#define USB_TC_I2C_ATTEMPTS 5U
static NTSTATUS UsbTcpcTransfer(USB_CONTROLLER *D,WDFIOTARGET Target,PVOID Sequence,ULONG Size,ULONG_PTR Length) {
  ULONG Attempts=Target==D->TcTargets[USB_TC_CHARGER]?1:USB_TC_I2C_ATTEMPTS;
  WDF_MEMORY_DESCRIPTOR Input;
  NTSTATUS Status;
  WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&Input,Sequence,Size);
  for(ULONG Attempt=1;;Attempt++) {
    ULONG_PTR Bytes=0;
    Status=UsbTcpcIoctl(Target,IOCTL_SPB_EXECUTE_SEQUENCE,&Input,&Bytes);
    if(Status==STATUS_SUCCESS) {
      if(Bytes==Length) return Status;
      Status=STATUS_DEVICE_DATA_ERROR;
    }
    D->TcI2cStatus=Status;
    if(Attempt==Attempts) return Status;
    D->TcI2cRetries++;
    UsbDelay(NULL,100);
  }
}

static NTSTATUS UsbReadTcpcRegisters(USB_CONTROLLER *D,WDFIOTARGET Target,UCHAR Register,PUCHAR Data,ULONG Length) {
  SPB_TRANSFER_LIST_AND_ENTRIES(2) Sequence;
  SPB_TRANSFER_LIST_INIT(&Sequence.List,2);
  Sequence.List.Transfers[0]=SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(SpbTransferDirectionToDevice,0,&Register,1);
  Sequence.List.Transfers[1]=SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(SpbTransferDirectionFromDevice,0,Data,Length);
  return UsbTcpcTransfer(D,Target,&Sequence,sizeof(Sequence),(ULONG_PTR)Length+1);
}

static NTSTATUS UsbSampleTcpc(USB_CONTROLLER *D,PULONG Value) {
  static const UCHAR HusbId[]={0x99,0x2e,0x11,0x03};
  ULONG Samples[2]={0};
  UCHAR Identity[sizeof(HusbId)];
  NTSTATUS Status,Unlock;
  *Value=0;
  // Only D0 entry or the passive worker samples the bus. D0 exit and
  // release drain that worker before closing its connection.
  if(KeGetCurrentIrql()!=PASSIVE_LEVEL) return STATUS_INVALID_DEVICE_STATE;
  if(!D->TcpcTarget) {
    Status=UsbOpenTcpc(D);
    if(Status!=STATUS_SUCCESS) return Status;
  }
  Status=UsbTcpcIoctl(D->TcpcTarget,IOCTL_SPB_LOCK_CONNECTION,NULL,NULL);
  if(Status!=STATUS_SUCCESS) {
    UsbCloseTcpc(D);
    return Status;
  }
  Status=UsbReadTcpcRegisters(D,D->TcpcTarget,MTK_HUSB311_TYPEC_REG_VENDOR_ID,Identity,sizeof(Identity));
  if(Status==STATUS_SUCCESS && !RtlEqualMemory(Identity,HusbId,sizeof(HusbId))) Status=STATUS_NO_SUCH_DEVICE;
  for(ULONG I=0;I<ARRAYSIZE(Samples) && Status==STATUS_SUCCESS;I++) {
    // TCPC_CONTROL through POWER_STATUS are contiguous and have no read-to-clear bits.
    UCHAR State[6],Vendor;
    Status=UsbReadTcpcRegisters(D,D->TcpcTarget,MTK_HUSB311_TYPEC_REG_TCPC_CONTROL,State,sizeof(State));
    if(Status!=STATUS_SUCCESS) break;
    Status=UsbReadTcpcRegisters(D,D->TcpcTarget,MTK_HUSB311_TYPEC_REG_VENDOR_STATUS,&Vendor,1);
    if(Status==STATUS_SUCCESS && (!(Vendor&MTK_HUSB311_TYPEC_ALERT_VBUS_80_MASK) ||
        !(State[5]&MTK_MUSB_PLATFORM_HUSB311_VBUS_PRESENT))) {
      Samples[I]=USB_TYPEC_POWER_SAMPLE|((ULONG)State[1]<<16)|((ULONG)State[4]<<8)|State[5];
      if(State[3]&MTK_HUSB311_TYPEC_POWER_VCONN_MASK)
        Samples[I]|=USB_TYPEC_SAMPLE_VCONN|
            ((State[0]&MTK_MUSB_PLATFORM_HUSB311_TCPC_ORIENT)?USB_TYPEC_SAMPLE_ORIENT:0U)|
            ((State[0]&MTK_MUSB_PLATFORM_HUSB311_TCPC_BIST)?USB_TYPEC_SAMPLE_BIST:0U);
    }
  }
  Unlock=UsbTcpcIoctl(D->TcpcTarget,IOCTL_SPB_UNLOCK_CONNECTION,NULL,NULL);
  if(Status==STATUS_SUCCESS) Status=Unlock;
  if(Status!=STATUS_SUCCESS) {
    // Close also drops the connection lock if the unlock did not reach SpbCx.
    UsbCloseTcpc(D);
    return Status;
  }
  if(Samples[0]==Samples[1]) *Value=Samples[0];
  return STATUS_SUCCESS;
}

/* USB-C source glue: the board callbacks of TypecSource.c. Each I2C client
 * opens its own shared connection, so it never races the D0 sample above. */
static NTSTATUS UsbWriteSpbBlock(USB_CONTROLLER *D,WDFIOTARGET Target,UCHAR Register,UCHAR Length,const UCHAR *Bytes) {
  SPB_TRANSFER_LIST Sequence;
  UCHAR Buffer[1+32];
  if(Length==0||Length>32) return STATUS_INVALID_PARAMETER;
  Buffer[0]=Register;RtlCopyMemory(Buffer+1,Bytes,Length);
  SPB_TRANSFER_LIST_INIT(&Sequence,1);
  Sequence.Transfers[0]=SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(SpbTransferDirectionToDevice,0,Buffer,(ULONG)Length+1);
  return UsbTcpcTransfer(D,Target,&Sequence,sizeof(Sequence),(ULONG_PTR)Length+1);
}
/* Opening a GPIO output can itself cause a write before ConnectIoPins.
 * The board has one GPIO provider. Its enabled interface advertises support
 * for that ordering. A first open can also come from a power callback,
 * outside the USB-C system worker. Check both enumeration preconditions. */
static BOOLEAN UsbTcOutputReady(void) {
  PZZWSTR Paths=NULL;
  BOOLEAN Ready=FALSE;
  if(KeGetCurrentIrql()!=PASSIVE_LEVEL || !PsIsSystemThread(PsGetCurrentThread())) return FALSE;
  if(IoGetDeviceInterfaces(&GUID_DEVINTERFACE_MTK_GPIO_OUTPUT_READY,NULL,0,&Paths)!=STATUS_SUCCESS ||
      !Paths) return FALSE;
  if(*Paths) {
    UNICODE_STRING First;
    RtlInitUnicodeString(&First,Paths);
    ULONG End=First.Length/sizeof(WCHAR);
    Ready=(BOOLEAN)(Paths[End]==UNICODE_NULL && Paths[End+1]==UNICODE_NULL);
  }
  ExFreePool(Paths);
  return Ready;
}

static WDFIOTARGET UsbTcTarget(USB_CONTROLLER *D,ULONG Index) {
  // The I2C devices are shared with Acpi.sys. GPIO write access selects an
  // exclusive output connection.
  BOOLEAN Pin=(BOOLEAN)(Index>=USB_TC_PIN48);
  if(KeGetCurrentIrql()!=PASSIVE_LEVEL) return NULL;
  // A first low write when releasing a firmware source also opens a pin.
  if(!D->TcConnections[Index] || (D->Tc.Supply && Index!=USB_TC_TCPC)) return NULL;
  if(!D->TcTargets[Index]) {
    if((Pin && !UsbTcOutputReady()) ||
        UsbOpenConnection(D,D->TcConnections[Index],Pin?GENERIC_WRITE:GENERIC_READ|GENERIC_WRITE,
            Pin?0:FILE_SHARE_READ|FILE_SHARE_WRITE,&D->TcTargets[Index])!=STATUS_SUCCESS) {
      if(Pin) D->TcPinBlocked=TRUE;
      return NULL;
    }
  }
  return D->TcTargets[Index];
}
static void UsbTcTargetLost(USB_CONTROLLER *D,ULONG Index) {
  // A fault can conceal a CC change before the worker reopens the target.
  if(Index==USB_TC_TCPC && D->Tc.Supply) ++D->Charger.PortEpoch;
  UsbCloseTarget(&D->TcTargets[Index]);
}
static int UsbTcRead(USB_CONTROLLER *D,ULONG Index,UCHAR Register,UCHAR Length,PUCHAR Bytes) {
  WDFIOTARGET Target=UsbTcTarget(D,Index);
  if(!Target) return 1;
  if(UsbReadTcpcRegisters(D,Target,Register,Bytes,Length)==STATUS_SUCCESS) return 0;
  // A fresh open recovers from an I2C controller restart.
  UsbTcTargetLost(D,Index);
  return 1;
}
static int UsbTcWriteBlock(USB_CONTROLLER *D,ULONG Index,UCHAR Register,UCHAR Length,const UCHAR *Bytes) {
  WDFIOTARGET Target=UsbTcTarget(D,Index);
  if(!Target) return 1;
  if(UsbWriteSpbBlock(D,Target,Register,Length,Bytes)==STATUS_SUCCESS) return 0;
  UsbTcTargetLost(D,Index);
  return 1;
}
static int UsbTcWrite(USB_CONTROLLER *D,ULONG Index,UCHAR Register,UCHAR Value) {
  return UsbTcWriteBlock(D,Index,Register,1,&Value);
}
static int UsbTcReadTcpc(void *Context,uint8_t Register,uint8_t Length,uint8_t *Bytes) {
  return UsbTcRead(Context,USB_TC_TCPC,Register,Length,Bytes);
}
static int UsbTcWriteTcpc(void *Context,uint8_t Register,uint8_t Value) {
  // VCONN can turn on at the end of a probe, before any charger write.
  if(Register==MTK_HUSB311_TYPEC_REG_POWER_CONTROL &&
      (Value&MTK_HUSB311_TYPEC_POWER_VCONN_MASK) && !UsbTcOutputReady()) return 1;
  return UsbTcWrite(Context,USB_TC_TCPC,Register,Value);
}
static int UsbTcWriteTcpcBlock(void *Context,uint8_t Register,uint8_t Length,const uint8_t *Bytes) {
  return UsbTcWriteBlock(Context,USB_TC_TCPC,Register,Length,Bytes);
}
static uint32_t UsbTcNowMs(void *Context) {
  UNREFERENCED_PARAMETER(Context);
  return (uint32_t)(UsbNow(NULL)/1000U);
}
static int UsbTcReadCharger(void *Context,uint8_t Register,uint8_t *Value) {
  return UsbTcRead(Context,USB_TC_CHARGER,Register,1,Value);
}
static int UsbTcWriteCharger(void *Context,uint8_t Register,uint8_t Value) {
  USB_CONTROLLER *D=Context;
  // The provider can change during CC debounce. Always allow boost shutdown.
  if(!D->Tc.OtgCleaning && !UsbTcOutputReady()) return 1;
  return UsbTcWrite(D,USB_TC_CHARGER,Register,Value);
}
static int UsbTcReadPins(void *Context,uint32_t *Sample) {
  ULONG Value=0;
  if(UsbAcpiInteger(Context,"MOTP",&Value)!=STATUS_SUCCESS) return 1;
  *Sample=Value;
  return 0;
}
static int UsbTcWritePin(void *Context,uint8_t Pin,uint8_t Value) {
  USB_CONTROLLER *D=Context;
  WDF_REQUEST_SEND_OPTIONS Options;
  WDF_MEMORY_DESCRIPTOR Input,Output;
  UCHAR Data=Value?1:0;
  WDFIOTARGET Target;
  ULONG Index;
  if(Pin!=MTK_SC8989X_OTG_GPIO_ENABLE_PIN && Pin!=MTK_SC8989X_OTG_GPIO_OTG_PIN) return 1;
  Index=Pin==MTK_SC8989X_OTG_GPIO_ENABLE_PIN?USB_TC_PIN48:USB_TC_PIN86;
  // Recheck a retained target before driving high. An already open pin
  // can still be driven low during shutdown.
  if(Value && D->TcTargets[Index] && !UsbTcOutputReady()) return 1;
  Target=UsbTcTarget(D,Index);
  if(!Target) return 1;
  WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&Input,&Data,sizeof(Data));
  WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&Output,&Data,sizeof(Data));
  WDF_REQUEST_SEND_OPTIONS_INIT(&Options,WDF_REQUEST_SEND_OPTION_TIMEOUT);
  WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&Options,WDF_REL_TIMEOUT_IN_MS(50));
  return NT_SUCCESS(WdfIoTargetSendIoctlSynchronously(Target,NULL,IOCTL_GPIO_WRITE_PINS,
      &Input,&Output,&Options,NULL))?0:1;
}
static int UsbTcDelay(void *Context,uint32_t Milliseconds) {
  USB_CONTROLLER *D=Context;
  LARGE_INTEGER Interval;
  if(KeGetCurrentIrql()!=PASSIVE_LEVEL) return 1;
  // Do not poll a refused GPIO open inside a power IRP. Leave the failed
  // cleanup owned for the next D0 worker.
  if(D->Tc.Stopping && D->Tc.State==UsbTcFaulted && D->TcPinBlocked) return 1;
  Interval.QuadPart=-(LONGLONG)Milliseconds*10000;
  return T70DelayThread(KernelMode,FALSE,&Interval)==STATUS_SUCCESS?0:1;
}
/* Written when the state, the last error, an event or a start-up changes;
 * throttle bus faults and retries, ignore probe counts and timing peaks. */
static void UsbTcDiag(USB_CONTROLLER *D) {
  USB_TC *T=&D->Tc;
  // A probe that found nothing is routine; report it as idle.
  ULONG State=T->State==UsbTcProbing?UsbTcIdle:T->State;
  const USB_PD *P=&T->Pd;
  ULONG Events=T->Attaches+T->Detaches+T->Faults+T->VconnOns+T->VconnOffs+T->Accessories+
               D->AccState.Sequence+D->AccOverruns+(T->RaTimeouts!=0U)+P->Starts+P->Contracts+P->HardResetsSent+
               P->HardResetsReceived+P->SoftResets+P->Swaps+T->PdRecoveries+P->Svids+
               (ULONG)P->IdentityDone+(ULONG)P->CableDone+((ULONG)P->State<<20)+
               T->Sinks+T->SinkInputs+((ULONG)T->SinkRp<<28);
  ULONG Index,Count,BusFaults=T->Husb.Faults+D->TcI2cRetries;
  ULONGLONG Now=UsbNow(NULL);
  if(State==D->TcDiagState && T->LastError==D->TcDiagError && Events==D->TcDiagEvents &&
      T->PowerUps==D->TcDiagPowerUps &&
      (BusFaults==D->TcDiagBusFaults || Now-D->TcDiagAt<USB_DIAG_WINDOW_US)) return;
  D->TcDiagState=State;D->TcDiagError=T->LastError;D->TcDiagEvents=Events;
  D->TcDiagPowerUps=T->PowerUps;D->TcDiagBusFaults=BusFaults;D->TcDiagAt=Now;
  UsbDiag(L"TcStepPeakUs",D->TcStepPeakUs);UsbDiag(L"TcQueryPeakUs",D->TcQueryPeakUs);
  UsbDiag(L"TcOwnerDefers",D->TcOwnerDefers);
  UsbDiag(L"TcOwnerBusy",D->TcOwnerBusy);UsbDiag(L"TcOwnerErrors",D->TcOwnerErrors);
  UsbDiag(L"TcState",State);UsbDiag(L"TcLast",T->LastError);UsbDiag(L"TcValue",T->LastValue);
  UsbDiag(L"TcAttach",T->Attaches);UsbDiag(L"TcDetach",T->Detaches);
  UsbDiag(L"TcFault",T->Faults);UsbDiag(L"TcProbes",T->Probes);UsbDiag(L"TcPins",T->Pins);
  UsbDiag(L"TcPowerUps",T->PowerUps);
  UsbDiag(L"TcI2cRetry",D->TcI2cRetries);UsbDiag(L"TcI2cStatus",(ULONG)D->TcI2cStatus);
  UsbDiag(L"TcChipFault",(T->Husb.Faults<<8)|T->Husb.FaultBits);
  UsbDiag(L"TcRaWait",T->RaWaits);UsbDiag(L"TcRaTimeout",T->RaTimeouts);
  UsbDiag(L"TcRaAttach",T->RaAttaches);
  UsbDiag(L"TcPort",T->Port);UsbDiag(L"TcPartner",UsbTcPartner(T));
  UsbDiag(L"TcVconn",(T->VconnOns<<16)|(T->VconnOffs&0xffffU));
  UsbDiag(L"TcAccessory",((ULONG)D->AccState.Kind<<24)|((ULONG)D->AccState.Orientation<<16)|
                         ((ULONG)D->AccState.Flags<<8)|D->AccState.CcStatus);
  UsbDiag(L"TcAccessories",(T->Accessories<<16)|(D->AccState.Sequence&0xffffU));
  UsbDiag(L"TcAccessoryCalls",(D->AccCalls<<16)|(D->AccOverruns&0xffffU));
  UsbDiag(L"TcSink",((ULONG)T->SinkRp<<24)|((T->Sinks&0xfffU)<<12)|(T->SinkInputs&0xfffU));
  UsbDiag(L"TcSinkInput",((T->SinkMv&0xffffU)<<16)|(T->SinkMa&0xffffU));
  /* USB Power Delivery: the engine state and roles, the contract, what
   * discovery found, the reset and error counters and the last messages. */
  UsbDiag(L"TcPd",((ULONG)P->State<<24)|((ULONG)P->Revision<<16)|((ULONG)P->Contract.Valid<<15)|
                  ((ULONG)P->VconnOn<<14)|((ULONG)P->PowerRole<<13)|((ULONG)P->DataRole<<12)|
                  (P->Starts&0xfffU));
  UsbDiag(L"TcPdPdo",P->Contract.Pdo);UsbDiag(L"TcPdRdo",P->Contract.Rdo);
  UsbDiag(L"TcPdError",P->LastError);
  UsbDiag(L"TcPdResets",((P->HardResetsSent&0xffU)<<24)|((P->HardResetsReceived&0xffU)<<16)|
                        ((P->SoftResets&0xffU)<<8)|(T->PdRecoveries&0xffU));
  UsbDiag(L"TcPdRecoveryRun",T->PdRecoveryRun);
  UsbDiag(L"TcPdCounts",((P->CapsSent&0xffffU)<<16)|((P->Contracts&0xffU)<<8)|(P->Swaps&0xffU));
  UsbDiag(L"TcPdTx",((P->TxFailed&0xffU)<<24)|((P->TxDiscarded&0xffU)<<16)|
                    ((P->ProtocolErrors&0xffU)<<8)|(P->IoErrors&0xffU));
  UsbDiag(L"TcPdId",P->PartnerId[0]);UsbDiag(L"TcPdProduct",P->PartnerId[2]);
  UsbDiag(L"TcPdCable",P->CableId[0]);UsbDiag(L"TcPdCableVdo",P->CableId[2]);
  UsbDiag(L"TcPdSvids",((ULONG)P->Svid[0]<<16)|P->Svid[1]);
  UsbDiag(L"TcPdSvids2",((ULONG)P->Svid[2]<<16)|P->Svid[3]);
  /* Oldest first: TcPdLog0 is the earliest of the last USB_PD_HISTORY. */
  Count=P->HistoryCount<USB_PD_HISTORY?P->HistoryCount:USB_PD_HISTORY;
  for(Index=0;Index<USB_PD_HISTORY;Index++) {
    static const PCWSTR Names[USB_PD_HISTORY]={L"TcPdLog0",L"TcPdLog1",L"TcPdLog2",L"TcPdLog3",
                                               L"TcPdLog4",L"TcPdLog5",L"TcPdLog6",L"TcPdLog7"};
    UsbDiag(Names[Index],Index<Count?P->History[(P->HistoryCount-Count+Index)%USB_PD_HISTORY]:0U);
  }
  /* What led to the last run of Hard Resets (USB_PD.HardResetAt). */
  UsbDiag(L"TcPdHrAt",P->HardResetAt);UsbDiag(L"TcPdHrError",P->HardResetError);
  for(Index=0;Index<USB_PD_HISTORY;Index++) {
    static const PCWSTR Names[USB_PD_HISTORY]={L"TcPdHrLog0",L"TcPdHrLog1",L"TcPdHrLog2",L"TcPdHrLog3",
                                               L"TcPdHrLog4",L"TcPdHrLog5",L"TcPdHrLog6",L"TcPdHrLog7"};
    UsbDiag(Names[Index],P->HardResetHistory[Index]);
  }
}
/* A PD message sequence is in flight: the partner expects the next message
 * within tSenderResponse (24-30 ms). Ready, Disabled and Off wait for it. */
static BOOLEAN UsbTcPdBusy(const USB_CONTROLLER *D) {
  switch(D->Tc.Pd.State) {
  case UsbPdOff: case UsbPdErrorRecovery: case UsbPdSrcReady: case UsbPdSrcDisabled:
  case UsbPdSnkReady: case UsbPdSnkDisabled:
    return FALSE;
  default:
    return TRUE;
  }
}
/* TcStage = USB_TC_MARK << 24 | USB_TC_STATE << 16 | TCPC start-ups, written
 * before the step it names (the boost is switched on after Enable). */
static void UsbTcMark(void *Context,uint32_t Mark) {
  USB_CONTROLLER *D=(USB_CONTROLLER *)Context;
  UsbDiag(L"TcStage",((ULONG)Mark<<24)|(((ULONG)D->Tc.State&0xffU)<<16)|(D->Tc.PowerUps&0xffffU));
}
/* Publish a changed accessory state and call the client, outside the lock,
 * from the Type-C worker or from D0 exit once the worker has stopped. */
static void UsbAccPublish(USB_CONTROLLER *D) {
  USB_TC_ACCESSORY Now;
  MTK_TYPEC_ACCESSORY_STATE Copy;
  MTK_TYPEC_ACCESSORY_CLIENT Client;
  KIRQL Old;BOOLEAN Call=FALSE;ULONGLONG Start;
  if(InterlockedCompareExchange(&D->TcRunning,0,0)) {
    UsbTcGetAccessory(&D->Tc,&Now);
  } else {
    /* STOPPED describes detection, not the success of bus cleanup. */
    RtlZeroMemory(&Now,sizeof(Now));
    Now.Kind=MtkTypecAccessoryNone;
    Now.Orientation=MtkTypecOrientationUnknown;
    Now.Flags=MTK_TYPEC_ACCESSORY_STOPPED;
  }
  KeAcquireSpinLock(&D->AccLock,&Old);
  if(Now.Kind!=D->AccState.Kind||Now.Orientation!=D->AccState.Orientation||Now.Flags!=D->AccState.Flags) {
    D->AccState.Kind=Now.Kind;D->AccState.Orientation=Now.Orientation;
    D->AccState.Flags=Now.Flags;D->AccState.CcStatus=Now.CcStatus;
    if(!++D->AccState.Sequence) D->AccState.Sequence=1;
    if(D->AccLive) {
      Call=TRUE;D->AccBusy=TRUE;KeClearEvent(&D->AccIdle);
      Client=D->AccClient;Copy=D->AccState;
    }
  }
  KeReleaseSpinLock(&D->AccLock,Old);
  if(!Call) return;
  Start=UsbNow(NULL);
  Client.StateChanged(Client.Context,&Copy);
  KeAcquireSpinLock(&D->AccLock,&Old);
  D->AccCalls++;
  if(UsbNow(NULL)-Start>(ULONGLONG)MTK_TYPEC_ACCESSORY_CALLBACK_MS*1000U) D->AccOverruns++;
  D->AccBusy=FALSE;KeSetEvent(&D->AccIdle,IO_NO_INCREMENT,FALSE);
  KeReleaseSpinLock(&D->AccLock,Old);
}
static NTSTATUS NTAPI UsbAccRegister(PVOID Context,const MTK_TYPEC_ACCESSORY_CLIENT *Client,
                                     PULONGLONG Token,MTK_TYPEC_ACCESSORY_STATE *State) {
  USB_CONTROLLER *D=(USB_CONTROLLER *)Context;KIRQL Old;NTSTATUS S=STATUS_SUCCESS;
  if(KeGetCurrentIrql()!=PASSIVE_LEVEL) return STATUS_INVALID_DEVICE_STATE;
  if(!D||!Client||!Token||!State||Client->Size<sizeof(*Client)||!Client->StateChanged||
      State->Size<sizeof(*State)) return STATUS_INVALID_PARAMETER;
  KeAcquireSpinLock(&D->AccLock,&Old);
  if(D->AccToken) S=STATUS_DEVICE_BUSY;
  else {
    D->AccClient=*Client;D->AccClient.Size=sizeof(D->AccClient);
    if(!++D->AccTokens) D->AccTokens=1;
    D->AccToken=D->AccTokens;D->AccLive=TRUE;
    *Token=D->AccToken;*State=D->AccState;
  }
  KeReleaseSpinLock(&D->AccLock,Old);
  return S;
}
static NTSTATUS NTAPI UsbAccUnregister(PVOID Context,ULONGLONG Token,ULONG BudgetMs) {
  USB_CONTROLLER *D=(USB_CONTROLLER *)Context;KIRQL Old;LARGE_INTEGER Timeout;NTSTATUS S;
  if(KeGetCurrentIrql()!=PASSIVE_LEVEL) return STATUS_INVALID_DEVICE_STATE;
  if(!D||!Token) return STATUS_INVALID_PARAMETER;
  KeAcquireSpinLock(&D->AccLock,&Old);
  S=D->AccToken==Token?STATUS_SUCCESS:STATUS_INVALID_PARAMETER;
  // No callback starts after this; one already running is waited for.
  if(S==STATUS_SUCCESS) D->AccLive=FALSE;
  KeReleaseSpinLock(&D->AccLock,Old);
  if(S!=STATUS_SUCCESS) return S;
  Timeout.QuadPart=-(LONGLONG)BudgetMs*10000;
  if(KeWaitForSingleObject(&D->AccIdle,Executive,KernelMode,FALSE,&Timeout)!=STATUS_SUCCESS)
    return STATUS_TIMEOUT;
  KeAcquireSpinLock(&D->AccLock,&Old);
  if(D->AccToken==Token&&!D->AccBusy) {D->AccToken=0;RtlZeroMemory(&D->AccClient,sizeof(D->AccClient));}
  else S=STATUS_TIMEOUT;
  KeReleaseSpinLock(&D->AccLock,Old);
  return S;
}
static NTSTATUS NTAPI UsbAccQuery(PVOID Context,MTK_TYPEC_ACCESSORY_STATE *State) {
  USB_CONTROLLER *D=(USB_CONTROLLER *)Context;KIRQL Old;
  if(!D||!State||State->Size<sizeof(*State)) return STATUS_INVALID_PARAMETER;
  KeAcquireSpinLock(&D->AccLock,&Old);*State=D->AccState;KeReleaseSpinLock(&D->AccLock,Old);
  return STATUS_SUCCESS;
}
static VOID UsbInterfaceReference(PVOID Context) { WdfObjectReference(((USB_CONTROLLER *)Context)->Device); }
static VOID UsbInterfaceDereference(PVOID Context) { WdfObjectDereference(((USB_CONTROLLER *)Context)->Device); }
static NTSTATUS UsbAccExpose(USB_CONTROLLER *D) {
  MTK_TYPEC_ACCESSORY_INTERFACE I;WDF_QUERY_INTERFACE_CONFIG Q;NTSTATUS S;
  KeInitializeSpinLock(&D->AccLock);KeInitializeEvent(&D->AccIdle,NotificationEvent,TRUE);
  RtlZeroMemory(&D->AccState,sizeof(D->AccState));
  D->AccState.Size=sizeof(D->AccState);D->AccState.Sequence=1;
  D->AccState.Flags=MTK_TYPEC_ACCESSORY_STOPPED;
  RtlZeroMemory(&I,sizeof(I));
  I.Header.Size=sizeof(I);I.Header.Version=MTK_TYPEC_ACCESSORY_INTERFACE_VERSION;I.Header.Context=D;
  I.Header.InterfaceReference=UsbInterfaceReference;I.Header.InterfaceDereference=UsbInterfaceDereference;
  I.Register=UsbAccRegister;I.Unregister=UsbAccUnregister;I.QueryState=UsbAccQuery;
  WDF_QUERY_INTERFACE_CONFIG_INIT(&Q,(PINTERFACE)&I,&GUID_MTK_TYPEC_ACCESSORY_INTERFACE,NULL);
  S=WdfDeviceAddQueryInterface(D->Device,&Q);if(!NT_SUCCESS(S)) return S;
  return WdfDeviceCreateDeviceInterface(D->Device,&GUID_DEVINTERFACE_MTK_TYPEC_ACCESSORY,NULL);
}
static VOID UsbTcTimer(WDFTIMER Timer) {
  WdfWorkItemEnqueue(UsbObject(Timer)->Controller->TcWorker);
}
/* Only the Type-C worker discovers the owner, at the normal idle cadence.
 * Serialize provider calls with target removal. Never wait for PnP discovery,
 * query-interface, target close or worker rundown with the gate held. */
static void UsbChargerLock(USB_CHARGER *C) {
  (void)KeWaitForSingleObject(&C->Gate,Executive,KernelMode,FALSE,NULL);
}
static void UsbChargerUnlock(USB_CHARGER *C) {
  KeSetEvent(&C->Gate,IO_NO_INCREMENT,FALSE);
}

static void UsbChargerDropLocked(USB_CHARGER *C) {
  if(C->Token) {
    C->UnboundOff=(BOOLEAN)(C->Api.Unbind(C->Api.Header.Context,C->Token,
        MTK_CHARGER_DEFAULT_BUDGET_MS)==STATUS_SUCCESS);
    C->Token=0;
    if(C->UnboundOff) {
      // Only a confirmed stop permits TCPC discharge and sink restoration
      // without the provider. A failed stop still belongs to BAT0.
      RtlZeroMemory(&C->Supply.Sample,sizeof(C->Supply.Sample));
    }
  }
  if(C->Api.Header.InterfaceDereference)
    C->Api.Header.InterfaceDereference(C->Api.Header.Context);
  RtlZeroMemory(&C->Api,sizeof(C->Api));
  C->Target=NULL;
  C->Reported=FALSE;
  RtlZeroMemory(&C->Supply.Sink,sizeof(C->Supply.Sink));
  C->Supply.SinkSuspended=0;
}

#ifdef USB_CONNECTOR_CODE
static void UsbConnectorRoleReset(USB_CONTROLLER *D);
#endif

static void UsbChargerRemoving(WDFIOTARGET Target) {
  USB_CHARGER_TARGET *T=UsbChargerTarget(Target);
  USB_CHARGER *C=&T->Controller->Charger;
  UsbChargerLock(C);
  T->Gone=TRUE;
  if(C->Target==Target) {
    T->Controller->Tc.Stopping=1;
#ifdef USB_CONNECTOR_CODE
    UsbConnectorRoleReset(T->Controller);
#endif
    UsbTcStopPd(&T->Controller->Tc);
    UsbChargerDropLocked(C);
    T->Dispose=TRUE;
  }
  UsbChargerUnlock(C);
}
static NTSTATUS UsbChargerQueryRemove(WDFIOTARGET Target) {
  UsbChargerRemoving(Target);
  WdfIoTargetCloseForQueryRemove(Target);
  return STATUS_SUCCESS;
}
/* Re-discover on the next idle poll even after a cancelled removal. */
static VOID UsbChargerRemoved(WDFIOTARGET Target) {
  UsbChargerRemoving(Target);
  WdfIoTargetClose(Target);
  if(UsbChargerTarget(Target)->Dispose) WdfObjectDelete(Target);
}
static void UsbChargerClose(USB_CONTROLLER *D) {
  USB_CHARGER *C=&D->Charger;
  WDFIOTARGET Target;
  UsbChargerLock(C);
  Target=C->Target;
  UsbChargerDropLocked(C);
  UsbChargerUnlock(C);
  UsbCloseTarget(&Target);
}
static BOOLEAN UsbChargerConnect(USB_CONTROLLER *D) {
  USB_CHARGER *C=&D->Charger;
  WDFIOTARGET Target=NULL;
  WDF_IO_TARGET_OPEN_PARAMS Open;
  WDF_OBJECT_ATTRIBUTES Attributes;
  UNICODE_STRING Name;
  MTK_CHARGER_INTERFACE Api={0};
  MTK_CHARGER_CLIENT Client={sizeof(Client),&D->Tc,UsbTcEvidence,UsbTcConfirm,NULL};
  PZZWSTR Paths=NULL;
  NTSTATUS S;
  BOOLEAN Connected;
  UsbChargerLock(C);
  Connected=C->Target!=NULL;
  UsbChargerUnlock(C);
  if(Connected) return TRUE;
  if(KeGetCurrentIrql()!=PASSIVE_LEVEL || !PsIsSystemThread(PsGetCurrentThread())) return FALSE;
  S=IoGetDeviceInterfaces(&GUID_DEVINTERFACE_MTK_CHARGER,NULL,0,&Paths);
  if(S!=STATUS_SUCCESS || !Paths) return FALSE;
  RtlInitUnicodeString(&Name,Paths);
  if(!Name.Length || Paths[Name.Length/sizeof(WCHAR)+1]) {
    ExFreePool(Paths);
    return FALSE;
  }
  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attributes,USB_CHARGER_TARGET);
  S=WdfIoTargetCreate(D->Device,&Attributes,&Target);
  if(S!=STATUS_SUCCESS) {ExFreePool(Paths);return FALSE;}
  UsbChargerTarget(Target)->Controller=D;
  WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&Open,&Name,FILE_READ_ATTRIBUTES);
  Open.ShareAccess=FILE_SHARE_READ|FILE_SHARE_WRITE;
  Open.EvtIoTargetQueryRemove=UsbChargerQueryRemove;
  Open.EvtIoTargetRemoveComplete=UsbChargerRemoved;
  Open.EvtIoTargetRemoveCanceled=UsbChargerRemoved;
  S=WdfIoTargetOpen(Target,&Open);
  ExFreePool(Paths);
  if(S!=STATUS_SUCCESS) {WdfObjectDelete(Target);return FALSE;}
  S=WdfIoTargetQueryForInterface(Target,&GUID_MTK_CHARGER_INTERFACE,&Api.Header,
                                 sizeof(Api),MTK_CHARGER_INTERFACE_VERSION,NULL);
  if(S==STATUS_SUCCESS) {
    UsbChargerLock(C);
    if(!UsbChargerTarget(Target)->Gone && Api.Header.Size==sizeof(Api) &&
       Api.Header.Version==MTK_CHARGER_INTERFACE_VERSION && Api.Header.Context &&
       Api.Header.InterfaceReference && Api.Header.InterfaceDereference &&
       Api.Bind && Api.Unbind && Api.ReportInput && Api.SetVbusSource && Api.QueryVbusSource) {
      ULONGLONG Token=0;
      if(Api.Bind(Api.Header.Context,&Client,&Token)==STATUS_SUCCESS && Token) {
        MTK_CHARGER_SINK_POLICY Policy={sizeof(Policy)};
        C->Target=Target;C->Api=Api;C->Token=Token;C->Reported=FALSE;C->UnboundOff=FALSE;
        ++C->PortEpoch;
        if(Api.QuerySinkPolicy && Api.QuerySinkPolicy(Api.Header.Context,&Policy)==STATUS_SUCCESS &&
           Policy.Size==sizeof(Policy) && Policy.MinVoltageMv>=5000 &&
           Policy.MaxVoltageMv>=Policy.MinVoltageMv && Policy.MaxVoltageMv<=9000 &&
           Policy.MaxCurrentMa && Policy.MaxCurrentMa<=2000 && Policy.MaxPowerMw && Policy.MaxPowerMw<=18000) {
          C->Supply.Sink=Policy;
        }
        Connected=TRUE;
      }
    }
    if(!Connected && Api.Header.Context && Api.Header.InterfaceDereference)
      Api.Header.InterfaceDereference(Api.Header.Context);
    UsbChargerUnlock(C);
  }
  if(!Connected) UsbCloseTarget(&Target);
  return Connected;
}

/* Called inside the serialized Type-C step. The two callbacks from BAT0
 * read only the TCPC, never an interface method or this gate. */
static int UsbChargerSet(void *Context,int Enable) {
  USB_CONTROLLER *D=Context;
  USB_CHARGER *C=&D->Charger;
  MTK_CHARGER_VBUS_RESULT R={0};
  NTSTATUS S;
  if(!C->Token) return (Enable || !C->UnboundOff) ? 1 : 0;
  if(Enable && !UsbTcOutputReady()) return 1;
  R.Size=sizeof(R);
  S=C->Api.SetVbusSource(C->Api.Header.Context,C->Token,(BOOLEAN)Enable,
                        MTK_CHARGER_DEFAULT_BUDGET_MS,&R);
  if(S!=STATUS_SUCCESS || R.Size!=sizeof(R) || R.Status!=STATUS_SUCCESS ||
     R.State!=(Enable?MtkChargerVbusOn:MtkChargerVbusOff) ||
     !!(R.ScReg03&MTK_SC8989X_OTG_REG03_BOOST_MASK)!=!!Enable ||
     (Enable && (R.Gpio86&0xf3U)!=3U) || (!Enable && (R.Gpio86&1U))) {
    if(!Enable) {
      C->OffStatus=(ULONG)(S!=STATUS_SUCCESS?S:R.Status);
      C->OffAnswer=((ULONG)R.State<<8)|R.Reason;
    }
    return 1;
  }
  C->Supply.Sample=R;
  return 0;
}
static NTSTATUS UsbChargerSendReport(USB_CHARGER *C,MTK_CHARGER_INPUT *Input,BOOLEAN Confirm) {
  NTSTATUS Status;
  Input->Sequence=C->Last.Sequence;
  if(!Confirm && C->Reported && RtlEqualMemory(Input,&C->Last,sizeof(*Input))) return STATUS_SUCCESS;
  Input->Sequence++;
  // Only the synchronous charger operations wait for a BAT0 charger poll.
  if(Confirm) Input->Flags|=MTK_CHARGER_INPUT_CONFIRM_DATA_LINES;
  else if(!(Input->Flags&MTK_CHARGER_INPUT_SUSPEND_SINK)) Input->Flags|=MTK_CHARGER_INPUT_NO_WAIT;
  Status=C->Api.ReportInput(C->Api.Header.Context,C->Token,Input);
  Input->Flags&=(uint8_t)~(MTK_CHARGER_INPUT_CONFIRM_DATA_LINES|MTK_CHARGER_INPUT_NO_WAIT);
  if(Status==STATUS_SUCCESS) {
    C->Last=*Input;C->Reported=TRUE;
    C->Supply.SinkSuspended=(uint8_t)((Input->Flags&MTK_CHARGER_INPUT_SUSPEND_SINK)!=0);
  }
  return Status;
}
static BOOLEAN UsbChargerReport(USB_CONTROLLER *D) {
  MTK_CHARGER_INPUT Input;
  // The last report stands while the TCPC cannot be read.
  if(UsbTcInput(&D->Tc,&Input)) return TRUE;
  return UsbChargerSendReport(&D->Charger,&Input,FALSE)==STATUS_SUCCESS;
}

/* USB communications capable is in the first Fixed Source PDO. For a
 * Type-C-only connection, require an SDP or CDP measured by the charger. */
#define USB_CHG_POWER_GOOD 0x04U
#define USB_CHG_STATUS_TYPE_SHIFT 5U
#define USB_CHG_STATUS_SDP 1U
#define USB_CHG_STATUS_CDP 2U
#define USB_CHG_STATUS_DCP 3U
#define USB_CHG_STATUS_HVDCP 4U
#define USB_CHG_STATUS_OTG 7U

/* BAT0 asked for a new input after a resume or a lost source sample. A
 * snapshot from before that request cannot authorize the data pull-up. */
static void UsbChargerInputRequired(USB_CHARGER *C) {
  if(C->Reported) ++C->PortEpoch;
  C->Reported=FALSE;
}

/* The charger gate protects the Type-C engine and its BAT0 binding. */
static NTSTATUS UsbSinkPortPrerequisites(USB_CONTROLLER *D) {
  USB_CHARGER *C=&D->Charger;
  USB_TC *Tc=&D->Tc;
  const USB_PD *Pd=&Tc->Pd;
  if(!InterlockedCompareExchange(&D->TcRunning,1,1) || Tc->Supply!=&C->Supply ||
     !D->TcTargets[USB_TC_TCPC] || !C->Token || !C->Reported || Tc->Stopping ||
     Tc->State!=UsbTcSinking || !Tc->Husb.Sink || !Tc->Token || !Tc->PdOn ||
     Tc->PdRecover || (Tc->Husb.AttachedCcPin!=MTK_HUSB311_TYPEC_CC_PIN_1 &&
                      Tc->Husb.AttachedCcPin!=MTK_HUSB311_TYPEC_CC_PIN_2) ||
     Pd->PowerRole!=USB_PD_ROLE_SINK ||
     Pd->Reply>=UsbPdReplyDrSwap || C->Supply.Sample.State!=MtkChargerVbusOff)
    return STATUS_DEVICE_NOT_READY;
  return C->Supply.Sink.Features&MTK_CHARGER_SINK_POLICY_CONFIRM_DATA_LINES?
      STATUS_SUCCESS:STATUS_NOT_SUPPORTED;
}

static NTSTATUS UsbDevicePortPrerequisites(USB_CONTROLLER *D) {
  if(D->Tc.Pd.DataRole!=USB_PD_ROLE_UFP) return STATUS_DEVICE_NOT_READY;
  return UsbSinkPortPrerequisites(D);
}

static NTSTATUS UsbSinkPortIdentify(USB_CONTROLLER *D,const MTK_CHARGER_VBUS_RESULT *Result,
                                       const MTK_CHARGER_INPUT *Input,MTK_TYPEC_DEVICE_PORT_STATE *State) {
  USB_TC *Tc=&D->Tc;
  const USB_PD *Pd=&Tc->Pd;
  UCHAR PortType,Partner;
  if(Result->State!=MtkChargerVbusOff || (Result->ScReg03&MTK_SC8989X_OTG_REG03_BOOST_MASK) ||
     Result->Gpio86!=2U || !(Result->ScReg0B&USB_CHG_POWER_GOOD))
    return STATUS_DEVICE_NOT_READY;
  PortType=(UCHAR)(Result->ScReg0B>>USB_CHG_STATUS_TYPE_SHIFT);
  if(PortType==USB_CHG_STATUS_DCP || PortType==USB_CHG_STATUS_HVDCP || PortType==USB_CHG_STATUS_OTG)
    return STATUS_DEVICE_NOT_READY;
  if(Input->Flags&(MTK_CHARGER_INPUT_SOURCING|MTK_CHARGER_INPUT_SUSPEND_SINK|
                   MTK_CHARGER_INPUT_HARD_RESET|MTK_CHARGER_INPUT_REQUESTING))
    return STATUS_DEVICE_NOT_READY;
  if(Input->Kind==MtkChargerInputPdFixed && UsbPdSinkHasData(Pd) &&
     (Pd->State==UsbPdSnkReady || (Pd->DataRole==USB_PD_ROLE_DFP &&
      (Pd->State==UsbPdDiscoverId || Pd->State==UsbPdDiscoverSvids)))) {
    Partner=MtkTypecDevicePartnerPd;
  } else if(Pd->State==UsbPdSnkDisabled && Input->Kind==MtkChargerInputTypec &&
            (PortType==USB_CHG_STATUS_SDP || PortType==USB_CHG_STATUS_CDP)) {
    Partner=PortType==USB_CHG_STATUS_SDP?MtkTypecDevicePartnerSdp:MtkTypecDevicePartnerCdp;
  } else {
    return STATUS_DEVICE_NOT_READY;
  }
  if(!InterlockedCompareExchange(&D->TcRunning,1,1)) return STATUS_DEVICE_NOT_READY;
  RtlZeroMemory(State,sizeof(*State));
  State->Size=sizeof(*State);
  State->Orientation=Tc->Husb.AttachedCcPin==MTK_HUSB311_TYPEC_CC_PIN_1?1:2;
  State->Partner=Partner;
  State->ChargerEpoch=D->Charger.PortEpoch;
  State->Attachment=Tc->Token;
  State->Contracts=Pd->Contracts;
  State->RoleChanges=Pd->Swaps;
  State->HardResetsSent=Pd->HardResetsSent;
  State->HardResetsReceived=Pd->HardResetsReceived;
  return STATUS_SUCCESS;
}

/* Re-read BAT0 and both TCPC samples. The role notification can use the
 * worker snapshot for scheduling, but it never authorizes the pull-up. */
static NTSTATUS UsbDevicePortSample(USB_CONTROLLER *D,MTK_TYPEC_DEVICE_PORT_STATE *State,
                                    MTK_CHARGER_INPUT *Input) {
  USB_CHARGER *C=&D->Charger;
  MTK_CHARGER_VBUS_RESULT Result={sizeof(Result)};
  NTSTATUS Status=UsbDevicePortPrerequisites(D);
  if(Status!=STATUS_SUCCESS) return Status;
  Status=C->Api.QueryVbusSource(C->Api.Header.Context,C->Token,&Result);
  if(Status!=STATUS_SUCCESS || Result.Size!=sizeof(Result) || Result.Status!=STATUS_SUCCESS) {
    UsbChargerInputRequired(C);
    return Status!=STATUS_SUCCESS?Status:STATUS_DEVICE_PROTOCOL_ERROR;
  }
  if(Result.InputRequired) {
    UsbChargerInputRequired(C);
    return STATUS_DEVICE_NOT_READY;
  }
  if(UsbTcInput(&D->Tc,Input)) return STATUS_IO_DEVICE_ERROR;
  return UsbSinkPortIdentify(D,&Result,Input,State);
}

static NTSTATUS NTAPI UsbDevicePortQuery(PVOID Context,MTK_TYPEC_DEVICE_PORT_STATE *State) {
  USB_CONTROLLER *D=Context;
  MTK_CHARGER_INPUT Input;
  NTSTATUS Status;
  if(!State || State->Size!=sizeof(*State) || KeGetCurrentIrql()!=PASSIVE_LEVEL)
    return STATUS_INVALID_PARAMETER;
  RtlZeroMemory(State,sizeof(*State));
  State->Size=sizeof(*State);
  UsbChargerLock(&D->Charger);
  Status=UsbDevicePortSample(D,State,&Input);
  UsbChargerUnlock(&D->Charger);
  return Status;
}

static NTSTATUS NTAPI UsbDevicePortConfirm(PVOID Context,const MTK_TYPEC_DEVICE_PORT_STATE *Expected) {
  USB_CONTROLLER *D=Context;
  MTK_TYPEC_DEVICE_PORT_STATE Current;
  MTK_CHARGER_INPUT Input;
  NTSTATUS Status;
  if(!Expected || Expected->Size!=sizeof(*Expected) || Expected->Reserved ||
     KeGetCurrentIrql()!=PASSIVE_LEVEL)
    return STATUS_INVALID_PARAMETER;
  UsbChargerLock(&D->Charger);
  Status=UsbDevicePortSample(D,&Current,&Input);
  if(Status==STATUS_SUCCESS && !RtlEqualMemory(&Current,Expected,sizeof(Current)))
    Status=STATUS_DEVICE_NOT_READY;
  if(Status==STATUS_SUCCESS) Status=UsbChargerSendReport(&D->Charger,&Input,TRUE);
  if(Status==STATUS_SUCCESS) {
    Status=UsbDevicePortSample(D,&Current,&Input);
    if(Status==STATUS_SUCCESS && !RtlEqualMemory(&Current,Expected,sizeof(Current)))
      Status=STATUS_DEVICE_NOT_READY;
    if(Status!=STATUS_SUCCESS) ++D->Charger.PortEpoch;
  }
  UsbChargerUnlock(&D->Charger);
  return Status;
}

static NTSTATUS UsbDevicePortExpose(USB_CONTROLLER *D) {
  MTK_TYPEC_DEVICE_PORT_INTERFACE I={0};
  WDF_QUERY_INTERFACE_CONFIG Q;
  NTSTATUS Status;
  I.Header.Size=sizeof(I);
  I.Header.Version=MTK_TYPEC_DEVICE_PORT_INTERFACE_VERSION;
  I.Header.Context=D;
  I.Header.InterfaceReference=UsbInterfaceReference;
  I.Header.InterfaceDereference=UsbInterfaceDereference;
  I.Query=UsbDevicePortQuery;
  I.Confirm=UsbDevicePortConfirm;
  WDF_QUERY_INTERFACE_CONFIG_INIT(&Q,(PINTERFACE)&I,&GUID_MTK_TYPEC_DEVICE_PORT_INTERFACE,NULL);
  Status=WdfDeviceAddQueryInterface(D->Device,&Q);
  if(!NT_SUCCESS(Status)) return Status;
  return WdfDeviceCreateDeviceInterface(D->Device,&GUID_DEVINTERFACE_MTK_TYPEC_DEVICE_PORT,NULL);
}
#ifdef USB_CONNECTOR_CODE
static void UsbConnectorRolePublish(USB_CONTROLLER *D,MTK_TYPEC_ROLE_PORT_STATE *Now) {
  KIRQL Old;
  if(!D->RoleState.Size) return; /* the legacy host has no role publisher */
  KeAcquireSpinLock(&D->RoleLock,&Old);
  if(!InterlockedCompareExchange(&D->TcRunning,1,1)) RtlZeroMemory(Now,sizeof(*Now));
  Now->Size=sizeof(*Now);
  Now->Generation=D->RoleState.Generation;
  if(!RtlEqualMemory(Now,&D->RoleState,sizeof(*Now))) {
    if(!++Now->Generation) Now->Generation=1;
    D->RoleState=*Now;
    if(D->RoleChanged) D->RoleChanged(D->RoleClient,&D->RoleState);
  }
  KeReleaseSpinLock(&D->RoleLock,Old);
}

static void UsbConnectorRoleReset(USB_CONTROLLER *D) {
  MTK_TYPEC_ROLE_PORT_STATE Now={0};
  UsbConnectorRolePublish(D,&Now);
}

static ULONG UsbConnectorHostSample(USB_CONTROLLER *D) {
  MTK_CHARGER_TCPC_EVIDENCE Evidence;
  const UCHAR PowerMask=MTK_MUSB_PLATFORM_HUSB311_TCPC_INITIALIZING|
                       MTK_MUSB_PLATFORM_HUSB311_VBUS_DETECTION_ENABLED|
                       MTK_MUSB_PLATFORM_HUSB311_VBUS_PRESENT;
  const MTK_CHARGER_VBUS_RESULT *Sample=&D->Charger.Supply.Sample;
  const USB_TC *Tc=&D->Tc;
  ULONG Value;
  if(Tc->State!=UsbTcSourcing || Tc->Husb.Sink || !Tc->Token ||
     Sample->State!=MtkChargerVbusOn || !(Sample->ScReg03&MTK_SC8989X_OTG_REG03_BOOST_MASK) ||
     (Sample->Gpio86&0xf3U)!=3U || !(D->Charger.Last.Flags&MTK_CHARGER_INPUT_SOURCING) ||
     (Tc->PdOn && (Tc->PdRecover || Tc->Pd.DataRole!=USB_PD_ROLE_DFP ||
       Tc->Pd.PowerRole!=USB_PD_ROLE_SOURCE || Tc->Pd.Reply>=UsbPdReplyDrSwap ||
       UsbPdHoldsVbus(&Tc->Pd))))
    return 0;
  if(UsbTcEvidence(&D->Tc,&Evidence)!=STATUS_SUCCESS ||
     Evidence.VendorId!=0x2e99U || Evidence.DeviceId!=0x0311U ||
     (Evidence.PowerStatus&PowerMask)!=(PowerMask&~MTK_MUSB_PLATFORM_HUSB311_TCPC_INITIALIZING) ||
     (Evidence.VendorStatus97&MTK_HUSB311_TYPEC_ALERT_VBUS_80_MASK) ||
     !MtkMusbPlatformHusb311VconnSourceAttached(Evidence.CcStatus,Evidence.RoleControl,
                                              Evidence.TcpcControl,Evidence.PowerControl))
    return 0;
  Value=USB_TYPEC_POWER_SAMPLE|((ULONG)Evidence.RoleControl<<16)|
       ((ULONG)Evidence.CcStatus<<8)|Evidence.PowerStatus;
  if(Evidence.PowerControl&MTK_MUSB_PLATFORM_HUSB311_POWER_VCONN) {
    Value|=USB_TYPEC_SAMPLE_VCONN;
    if(Evidence.TcpcControl&MTK_MUSB_PLATFORM_HUSB311_TCPC_ORIENT) Value|=USB_TYPEC_SAMPLE_ORIENT;
    if(Evidence.TcpcControl&MTK_MUSB_PLATFORM_HUSB311_TCPC_BIST) Value|=USB_TYPEC_SAMPLE_BIST;
  }
  return Value;
}

/* We keep the charger in sink mode while the port is a USB host. A fresh
 * contract and stable CC are required, and BAT0 releases its DP/DM detection
 * before the connector can publish a host lease. */
static ULONG UsbConnectorSinkHostSample(USB_CONTROLLER *D) {
  USB_CHARGER *C=&D->Charger;
  MTK_TYPEC_DEVICE_PORT_STATE Proof,Confirmed;
  MTK_CHARGER_INPUT Input;
  if(D->Tc.Pd.DataRole!=USB_PD_ROLE_DFP || UsbSinkPortPrerequisites(D)!=STATUS_SUCCESS ||
     UsbSinkPortIdentify(D,&C->Supply.Sample,&C->Last,&Proof)!=STATUS_SUCCESS ||
     Proof.Partner!=MtkTypecDevicePartnerPd) return 0;
  if(!RtlEqualMemory(&Proof,&D->HostSinkProof,sizeof(Proof))) {
    Input=C->Last;
    if(UsbChargerSendReport(C,&Input,TRUE)!=STATUS_SUCCESS) return 0;
    if(UsbTcInput(&D->Tc,&Input) || UsbSinkPortIdentify(D,&C->Supply.Sample,&Input,&Confirmed)!=STATUS_SUCCESS ||
       !RtlEqualMemory(&Proof,&Confirmed,sizeof(Proof))) return 0;
    D->HostSinkProof=Confirmed;
  }
  return Proof.Orientation==1?MTK_USB_HOST_EXTERNAL_CC1:MTK_USB_HOST_EXTERNAL_CC2;
}

/* Called under the charger gate after a successful worker observation and
 * input report. The cached function state schedules URS; only ConfirmFunction
 * can authorize a new pull-up. Publish loss of evidence on any failed pass. */
static void UsbConnectorRoleUpdate(USB_CONTROLLER *D,BOOLEAN Valid) {
  MTK_TYPEC_ROLE_PORT_STATE Now={0};
  USB_CHARGER *C=&D->Charger;
  USB_TC *Tc=&D->Tc;
  if(!D->RoleState.Size) return;
  if(Valid && C->Token && C->Reported && !Tc->Stopping) {
    if(UsbDevicePortPrerequisites(D)==STATUS_SUCCESS &&
       UsbSinkPortIdentify(D,&C->Supply.Sample,&C->Last,&Now.Device)==STATUS_SUCCESS) {
      Now.Role=MtkTypecRoleFunction;
      Now.Attachment=Now.Device.Attachment;
    } else if((Now.HostPowerSample=Tc->State==UsbTcSinking?
               UsbConnectorSinkHostSample(D):UsbConnectorHostSample(D))!=0) {
      Now.Role=MtkTypecRoleHost;
      Now.Attachment=Tc->Token;
    } else if(Tc->State==UsbTcIdle && C->Last.Kind==MtkChargerInputNone &&
       !(C->Last.Flags&(MTK_CHARGER_INPUT_SOURCING|MTK_CHARGER_INPUT_HARD_RESET|
                        MTK_CHARGER_INPUT_SUSPEND_SINK)) && C->Supply.Sample.State==MtkChargerVbusOff) {
      Now.Role=MtkTypecRoleDetached;
    }
  }
  if(Now.Role!=MtkTypecRoleHost || Tc->State!=UsbTcSinking)
    RtlZeroMemory(&D->HostSinkProof,sizeof(D->HostSinkProof));
  UsbConnectorRolePublish(D,&Now);
}

static NTSTATUS NTAPI UsbRolePortGetState(PVOID Context,MTK_TYPEC_ROLE_PORT_STATE *State) {
  USB_CONTROLLER *D=Context;
  KIRQL Old;
  if(!State || State->Size!=sizeof(*State)) return STATUS_INVALID_PARAMETER;
  KeAcquireSpinLock(&D->RoleLock,&Old);
  *State=D->RoleState;
  KeReleaseSpinLock(&D->RoleLock,Old);
  return STATUS_SUCCESS;
}

static NTSTATUS NTAPI UsbRolePortSubscribe(PVOID Context,MTK_TYPEC_ROLE_PORT_CHANGED *Changed,
                                           PVOID Client,PULONGLONG Token,
                                           MTK_TYPEC_ROLE_PORT_STATE *State) {
  USB_CONTROLLER *D=Context;
  NTSTATUS Status=STATUS_DEVICE_BUSY;
  KIRQL Old;
  if(!Changed || !Token || !State || State->Size!=sizeof(*State) ||
     KeGetCurrentIrql()!=PASSIVE_LEVEL) return STATUS_INVALID_PARAMETER;
  *Token=0;
  KeAcquireSpinLock(&D->RoleLock,&Old);
  if(!D->RoleChanged) {
    if(!++D->RoleTokens) D->RoleTokens=1;
    D->RoleToken=D->RoleTokens;
    D->RoleClient=Client;
    D->RoleChanged=Changed;
    *Token=D->RoleToken;
    *State=D->RoleState;
    Status=STATUS_SUCCESS;
  }
  KeReleaseSpinLock(&D->RoleLock,Old);
  return Status;
}

static NTSTATUS NTAPI UsbRolePortUnsubscribe(PVOID Context,ULONGLONG Token) {
  USB_CONTROLLER *D=Context;
  NTSTATUS Status=STATUS_INVALID_PARAMETER;
  KIRQL Old;
  if(!Token || KeGetCurrentIrql()!=PASSIVE_LEVEL) return Status;
  KeAcquireSpinLock(&D->RoleLock,&Old);
  if(D->RoleToken==Token) {
    D->RoleChanged=NULL;
    D->RoleClient=NULL;
    D->RoleToken=0;
    Status=STATUS_SUCCESS;
  }
  KeReleaseSpinLock(&D->RoleLock,Old);
  return Status;
}

static NTSTATUS NTAPI UsbRolePortConfirmFunction(PVOID Context,
                                                const MTK_TYPEC_ROLE_PORT_STATE *Expected) {
  MTK_TYPEC_ROLE_PORT_STATE Current={sizeof(Current)};
  NTSTATUS Status;
  if(!Expected || Expected->Size!=sizeof(*Expected) || Expected->Role!=MtkTypecRoleFunction ||
     KeGetCurrentIrql()!=PASSIVE_LEVEL) return STATUS_INVALID_PARAMETER;
  Status=UsbRolePortGetState(Context,&Current);
  if(Status!=STATUS_SUCCESS || !RtlEqualMemory(&Current,Expected,sizeof(Current)))
    return STATUS_DEVICE_NOT_READY;
  Status=UsbDevicePortConfirm(Context,&Expected->Device);
  if(Status!=STATUS_SUCCESS) {
    UsbConnectorRoleReset(Context);
    return Status;
  }
  Status=UsbRolePortGetState(Context,&Current);
  return Status==STATUS_SUCCESS && RtlEqualMemory(&Current,Expected,sizeof(Current))?
      STATUS_SUCCESS:STATUS_DEVICE_NOT_READY;
}

static NTSTATUS UsbRolePortExpose(USB_CONTROLLER *D) {
  MTK_TYPEC_ROLE_PORT_INTERFACE Interface={0};
  WDF_QUERY_INTERFACE_CONFIG Query;
  NTSTATUS Status;
  KeInitializeSpinLock(&D->RoleLock);
  D->RoleState.Size=sizeof(D->RoleState);
  D->RoleState.Generation=1;
  Interface.Header.Size=sizeof(Interface);
  Interface.Header.Version=MTK_TYPEC_ROLE_PORT_VERSION;
  Interface.Header.Context=D;
  Interface.Header.InterfaceReference=UsbInterfaceReference;
  Interface.Header.InterfaceDereference=UsbInterfaceDereference;
  Interface.Subscribe=UsbRolePortSubscribe;
  Interface.Unsubscribe=UsbRolePortUnsubscribe;
  Interface.GetState=UsbRolePortGetState;
  Interface.ConfirmFunction=UsbRolePortConfirmFunction;
  WDF_QUERY_INTERFACE_CONFIG_INIT(&Query,(PINTERFACE)&Interface,&GUID_MTK_TYPEC_ROLE_PORT_INTERFACE,NULL);
  Status=WdfDeviceAddQueryInterface(D->Device,&Query);
  if(!NT_SUCCESS(Status)) return Status;
  return WdfDeviceCreateDeviceInterface(D->Device,&GUID_DEVINTERFACE_MTK_TYPEC_ROLE_PORT,NULL);
}
#endif

static ULONG UsbTcPortStep(USB_CONTROLLER *D) {
  USB_TC *Tc=&D->Tc;
  D->TcPinBlocked=FALSE;
  // Adopting or probing a source requires the GPIO output provider.
  // BAT0 can take a verified external source as a sink while it starts.
  if(Tc->State==UsbTcInit || Tc->State==UsbTcIdle) {
    if(!UsbTcOutputReady()) return UsbTcTryEarlySink(Tc);
    if(Tc->Stopping) UsbTcStart(Tc);
  } else if(Tc->State==UsbTcSourcing && !UsbTcOutputReady()) {
    // Step the normal release asynchronously. Only D0 exit may wait for it.
    Tc->Stopping=1U;
  }
  return UsbTcStep(Tc);
}
/* PD answers within tSenderResponse (24-30 ms). BAT0 holds its charger lock
 * through a whole poll, and a query waited up to 101 ms on the tablet
 * (TcQueryPeakUs): the source then sent Hard Reset after Hard Reset, each a
 * VBUS cycle. So as a sink, while a PD message sequence can be in flight,
 * the worker steps the port without calling BAT0 and queries and reports
 * after the sequence: in Ready USB_TC_PD_QUIET_US after the last message,
 * at the latest USB_TC_PD_DEFER_MAX_US after the last query. A Hard Reset
 * and a power role swap move VBUS, so BAT0 stays in step with those. */
#define USB_TC_PD_QUIET_US 100000ULL
#define USB_TC_PD_DEFER_MAX_US 1000000ULL
static BOOLEAN UsbTcPdSink(const USB_CONTROLLER *D) {
  const USB_TC *Tc=&D->Tc;
  return (BOOLEAN)(D->Charger.Token && D->Charger.Reported && Tc->PdOn && !Tc->Stopping &&
                   Tc->State==UsbTcSinking && Tc->Husb.Sink && Tc->Pd.PowerRole==USB_PD_ROLE_SINK);
}
static BOOLEAN UsbTcPdTalking(const USB_CONTROLLER *D,ULONGLONG Now) {
  const USB_PD *Pd=&D->Tc.Pd;
  if(!UsbTcPdSink(D)) return FALSE;
  switch(Pd->State) {
  case UsbPdSnkStartup: case UsbPdSnkWaitCaps: case UsbPdSnkSelectCap: case UsbPdSnkTransition:
  case UsbPdSoftReset: case UsbPdDiscoverId: case UsbPdDiscoverSvids: case UsbPdSendRoleSwap:
  case UsbPdVconnSwap:
    return TRUE;
  case UsbPdSnkReady:
    return (BOOLEAN)(Pd->TxPending || Pd->Reply!=UsbPdReplyNone ||
                     (Now-D->Charger.PdActiveAt<USB_TC_PD_QUIET_US &&
                      Now-D->Charger.QueriedAt<USB_TC_PD_DEFER_MAX_US));
  default:
    return FALSE;
  }
}
/* A message in or out, or a Hard Reset, is PD activity. */
static ULONG UsbTcPortStepNoted(USB_CONTROLLER *D) {
  uint32_t History=D->Tc.Pd.HistoryCount;
  ULONG Delay=UsbTcPortStep(D);
  if(D->Tc.Pd.HistoryCount!=History) D->Charger.PdActiveAt=UsbNow(NULL);
  return Delay;
}
/* Step the port on the last owner sample. A step into a Hard Reset, a power
 * role swap or a detach reports at once (the report does not wait for a
 * charger poll either); otherwise the next full step does. Charger gate held. */
static ULONG UsbChargerStepAlone(USB_CONTROLLER *D) {
  USB_PD_STATE Previous=D->Tc.Pd.State;
  BOOLEAN WasSink=(BOOLEAN)D->Tc.Husb.Sink;
  ULONG Inputs=D->Tc.SinkInputs;
  ULONG Delay=UsbTcPortStepNoted(D);
  if((WasSink!=D->Tc.Husb.Sink || Inputs!=D->Tc.SinkInputs || Previous!=D->Tc.Pd.State) &&
     !UsbTcPdTalking(D,UsbNow(NULL)) && !UsbChargerReport(D)) {
    D->Tc.Stopping=1;
    Delay=0;
  }
  return Delay;
}
static ULONG UsbChargerStep(USB_CONTROLLER *D) {
  USB_CHARGER *C=&D->Charger;
  MTK_CHARGER_VBUS_RESULT R={0};
  ULONG Delay=USB_TC_IDLE_PROBE_MS;
  NTSTATUS S;
  (void)UsbChargerConnect(D);
  UsbChargerLock(C);
  if(UsbTcPdTalking(D,UsbNow(NULL))) {
    D->TcOwnerDefers++;
    Delay=UsbChargerStepAlone(D);
    UsbChargerUnlock(C);
    return Delay;
  }
  if(C->Token) {
    ULONGLONG Asked=UsbNow(NULL);
    C->QueriedAt=Asked;
    R.Size=sizeof(R);
    R.Request=MTK_CHARGER_QUERY_NO_WAIT;
    S=C->Api.QueryVbusSource(C->Api.Header.Context,C->Token,&R);
    Asked=UsbNow(NULL)-Asked;
    if(Asked>D->TcQueryPeakUs) D->TcQueryPeakUs=UsbDiagClamp(Asked);
    if(S==STATUS_DEVICE_BUSY || (S==STATUS_IO_DEVICE_ERROR && R.State==C->Supply.Sample.State)) {
      // A BAT0 charger poll holds the owner (about 100 ms, a BC1.2
      // detection up to 920 ms), or a charger register read failed: the port
      // goes on with the last sample.
      if(S==STATUS_DEVICE_BUSY) D->TcOwnerBusy++;
      else D->TcOwnerErrors++;
      Delay=UsbChargerStepAlone(D);
      UsbChargerUnlock(C);
      return Delay;
    }
    if(S==STATUS_SUCCESS && R.Status==STATUS_SUCCESS && R.Size==sizeof(R) &&
       R.State<=MtkChargerVbusAdopted &&
       (R.State!=MtkChargerVbusOff ||
        (!(R.ScReg03&MTK_SC8989X_OTG_REG03_BOOST_MASK) && !(R.Gpio86&1U)))) {
      C->Supply.Sample=R;
      /* The battery owner can resume without USB ever leaving D0.
       * Re-read the TCPC and publish once, even for an identical offer. */
      if(R.InputRequired) UsbChargerInputRequired(C);
      if(UsbChargerReport(D)) {
        USB_PD_STATE Previous=D->Tc.Pd.State;
        BOOLEAN WasSink=(BOOLEAN)D->Tc.Husb.Sink;
        ULONG Inputs=D->Tc.SinkInputs;
        Delay=UsbTcPortStepNoted(D);
        if(C->Supply.Sample.State!=R.State || WasSink!=D->Tc.Husb.Sink ||
           Inputs!=D->Tc.SinkInputs || Previous!=D->Tc.Pd.State) {
          // A message sequence this step began goes first; the report follows it.
          if(!UsbTcPdTalking(D,UsbNow(NULL)) && !UsbChargerReport(D)) {
            D->Tc.Stopping=1;
            Delay=0;
          }
        }
#ifdef USB_CONNECTOR_CODE
        UsbConnectorRoleUpdate(D,TRUE);
#endif
        UsbChargerUnlock(C);
        return Delay;
      }
    }
  }
  // Keep the controller alive. Only the independent Type-C state machine
  // may need to unwind if the owner went away during a probe or a boost.
  if((C->Token || C->UnboundOff) &&
     (D->Tc.State==UsbTcSourcing || D->Tc.State==UsbTcSinking || D->Tc.State==UsbTcProbing ||
      D->Tc.State==UsbTcAccessory || D->Tc.State==UsbTcReleasing ||
      D->Tc.State==UsbTcFaulted)) {
    D->Tc.Stopping=1;
    Delay=UsbTcStep(&D->Tc);
  }
#ifdef USB_CONNECTOR_CODE
  UsbConnectorRoleUpdate(D,FALSE);
#endif
  UsbChargerUnlock(C);
  return Delay;
}
#ifdef USB_CONNECTOR_CODE
/* Snapshot while the connector's workers own the port, then release the gate
 * before calling UcmCx. The connector survives both URS role child stacks. */
static void UsbConnectorSnapshotLocked(USB_CONTROLLER *D,USB_CONNECTOR_STATE *State) {
  USB_TC *Tc=&D->Tc;
  USB_PD *Pd=&Tc->Pd;
  UCHAR Rp=0;
  RtlZeroMemory(State,sizeof(*State));
  if(InterlockedCompareExchange(&D->TcRunning,1,1) && !Tc->Stopping) {
    switch(Tc->State) {
    case UsbTcSinking:
      State->Partner=UcmTypeCPartnerDfp;
      State->DataRole=UcmDataRoleUfp;
      State->PowerRole=UcmPowerRoleSink;
      // With a PD contract the Rp level can be SinkTxOK/NG, not a current offer.
      if(!Pd->Contract.Valid) Rp=D->Charger.Last.Rp;
      break;
    case UsbTcSourcing:
      State->Partner=Tc->Husb.Partner==MTK_HUSB311_TYPEC_PARTNER_DEBUG?
           UcmTypeCPartnerDebugAccessory:UcmTypeCPartnerUfp;
      State->DataRole=UcmDataRoleDfp;
      State->PowerRole=UcmPowerRoleSource;
      Rp=1; // the advertised Type-C source supplies default USB current
      break;
    case UsbTcAccessory:
      State->Partner=UcmTypeCPartnerAudioAccessory;
      if(Tc->AccessoryVbus) State->PowerRole=UcmPowerRoleSink;
      break;
    default:
      break;
    }
    if(State->Partner!=UcmTypeCPartnerInvalid) {
      State->Attachment=Tc->Token?Tc->Token:(1ULL<<63)|Tc->Attaches;
      State->Current=Rp==3?UcmTypeCCurrent3000mA:Rp==2?UcmTypeCCurrent1500mA:
          Rp==1?UcmTypeCCurrentDefaultUsb:UcmTypeCCurrentInvalid;
      if(Tc->PdOn) {
        State->DataRole=Pd->DataRole==USB_PD_ROLE_DFP?UcmDataRoleDfp:UcmDataRoleUfp;
        if(UsbPdPowerSwapInProgress(Pd)) {
          State->PowerRole=UcmPowerRoleInvalid;
          State->Current=UcmTypeCCurrentInvalid;
        } else {
          State->PowerRole=Pd->PowerRole==USB_PD_ROLE_SOURCE?UcmPowerRoleSource:UcmPowerRoleSink;
        }
        if(Pd->Contract.Valid && !UsbPdHoldsVbus(Pd)) {
          State->PdConnected=TRUE;
          State->Contracts=Pd->Contracts;
          State->Rdo=Pd->Contract.Rdo;
          if(Pd->Contract.PowerRole==USB_PD_ROLE_SINK && Pd->SourceCount<=USB_PD_MAX_OBJECTS) {
            State->SourceCount=Pd->SourceCount;
            for(UCHAR I=0;I<Pd->SourceCount;I++) State->SourcePdo[I].Ul=Pd->SourcePdos[I];
          } else if(Pd->Contract.PowerRole==USB_PD_ROLE_SOURCE) {
            State->SourceCount=1;
            State->SourcePdo[0].Ul=Pd->Contract.Pdo;
          }
        }
      }
    }
  }
}

static void UsbConnectorPublish(USB_CONTROLLER *D) {
  USB_CONNECTOR_STATE Now,*Last=&D->ConnectorPublished;
  UCMCONNECTOR Connector=D->Connector;
  USB_CONNECTOR_SWAP Swap={0};
  ULONG Completed=0;
  BOOLEAN Success=FALSE;
  NTSTATUS Status;
  if(!Connector) return;
  UsbChargerLock(&D->Charger);
  UsbConnectorSnapshotLocked(D,&Now);
  if(D->ConnectorSwap.Attachment && (D->ConnectorSwap.Attachment!=Now.Attachment ||
      D->Tc.Pd.SwapResult!=UsbPdSwapPending)) {
    Swap=D->ConnectorSwap;
    ULONG Current=Swap.Kind==UsbPdPowerRoleSwap?(ULONG)Now.PowerRole:(ULONG)Now.DataRole;
    if(Swap.Attachment==Now.Attachment && Current) {
      Completed=Current;
      Success=D->Tc.Pd.SwapResult==UsbPdSwapSucceeded && Current==Swap.Target;
    } else {
      Completed=Swap.From;
    }
    D->ConnectorSwap.Attachment=0;
  }
  UsbChargerUnlock(&D->Charger);
  if(Swap.Kind==UsbPdDataRoleSwap) {
    UcmConnectorDataDirectionChanged(Connector,Success,(UCM_DATA_ROLE)Completed);
    if(Success && Last->Attachment==Now.Attachment) Last->DataRole=(UCM_DATA_ROLE)Completed;
  } else if(Swap.Kind==UsbPdPowerRoleSwap) {
    UcmConnectorPowerDirectionChanged(Connector,Success,(UCM_POWER_ROLE)Completed);
    if(Success && Last->Attachment==Now.Attachment) {
      Last->PowerRole=(UCM_POWER_ROLE)Completed;
      Last->PdConnected=FALSE;
    }
  }
  if(Last->Attachment && Last->Attachment!=Now.Attachment) {
    Status=UcmConnectorTypeCDetach(Connector);
    if(!NT_SUCCESS(Status)) return;
    RtlZeroMemory(Last,sizeof(*Last));
  }
  if(!Now.Attachment) return;
  if(!Last->Attachment) {
    UCM_CONNECTOR_TYPEC_ATTACH_PARAMS Params;
    UCM_CONNECTOR_TYPEC_ATTACH_PARAMS_INIT(&Params,Now.Partner);
    Params.CurrentAdvertisement=Now.Current;
    if(Params.CurrentAdvertisement==UcmTypeCCurrentInvalid && Now.Partner==UcmTypeCPartnerDfp)
      Params.CurrentAdvertisement=UcmTypeCCurrentDefaultUsb;
    Status=UcmConnectorTypeCAttach(Connector,&Params);
    if(!NT_SUCCESS(Status)) return;
    Last->Attachment=Now.Attachment;
    Last->Current=Params.CurrentAdvertisement;
    /* Attach sets the data and power roles implied by the CC partner.
     * A contract formed before publication may already have swapped a role. */
    if(Now.Partner==UcmTypeCPartnerDfp) {
      Last->DataRole=UcmDataRoleUfp;
      Last->PowerRole=UcmPowerRoleSink;
    } else if(Now.Partner==UcmTypeCPartnerUfp || Now.Partner==UcmTypeCPartnerDebugAccessory) {
      Last->DataRole=UcmDataRoleDfp;
      Last->PowerRole=UcmPowerRoleSource;
    } else {
      Last->DataRole=Now.DataRole;
      Last->PowerRole=Now.PowerRole;
    }
  }
  if(Now.DataRole!=Last->DataRole && Now.DataRole!=UcmDataRoleInvalid) {
    UcmConnectorDataDirectionChanged(Connector,TRUE,Now.DataRole);
    Last->DataRole=Now.DataRole;
  }
  if(Now.PowerRole!=Last->PowerRole && Now.PowerRole!=UcmPowerRoleInvalid) {
    UcmConnectorPowerDirectionChanged(Connector,TRUE,Now.PowerRole);
    Last->PowerRole=Now.PowerRole;
    Last->PdConnected=FALSE;
  }
  if(Now.Current!=Last->Current && Now.Current!=UcmTypeCCurrentInvalid &&
     NT_SUCCESS(UcmConnectorTypeCCurrentAdChanged(Connector,Now.Current)))
    Last->Current=Now.Current;
  if(Now.PdConnected && (!Last->PdConnected || Now.Contracts!=Last->Contracts)) {
    UCM_CONNECTOR_PD_CONN_STATE_CHANGED_PARAMS PdParams;
    if(Now.SourceCount) {
      Status=Now.PowerRole==UcmPowerRoleSink?
          UcmConnectorPdPartnerSourceCaps(Connector,Now.SourcePdo,Now.SourceCount):
          UcmConnectorPdSourceCaps(Connector,Now.SourcePdo,Now.SourceCount);
      if(!NT_SUCCESS(Status)) return;
    }
    UCM_CONNECTOR_PD_CONN_STATE_CHANGED_PARAMS_INIT(&PdParams,UcmPdConnStateNegotiationSucceeded);
    PdParams.Rdo.Ul=Now.Rdo;
    if(NT_SUCCESS(UcmConnectorPdConnectionStateChanged(Connector,&PdParams))) {
      Last->PdConnected=TRUE;
      Last->Contracts=Now.Contracts;
    }
  }
}
#endif

static VOID UsbTcWork(WDFWORKITEM Work) {
  USB_CONTROLLER *D=UsbObject(Work)->Controller;
  ULONG Delay;ULONGLONG Started,Ended;
  if(!InterlockedCompareExchange(&D->TcRunning,1,1)) return;
  Started=UsbNow(NULL);
  Delay=D->Tc.Supply?UsbChargerStep(D):UsbTcPortStep(D);
  UsbAccPublish(D);
#ifdef USB_CONNECTOR_CODE
  UsbConnectorPublish(D);
#endif
  Ended=UsbNow(NULL);
  if(Ended-Started>D->TcStepPeakUs) D->TcStepPeakUs=UsbDiagClamp(Ended-Started);
  /* About 50 registry writes can outlast tSenderResponse: while a PD
   * sequence is in flight they wait for it to end, or for
   * USB_TC_DIAG_BUSY_US since the last record. */
  if(!UsbTcPdBusy(D) || Ended-D->TcDiagAt>=USB_TC_DIAG_BUSY_US) UsbTcDiag(D);
  if(InterlockedCompareExchange(&D->TcRunning,1,1))
    WdfTimerStart(D->TcTimer,WDF_REL_TIMEOUT_IN_MS(Delay?Delay:1));
}
static void UsbTcPowerUp(USB_CONTROLLER *D) {
  if(!D->TcEnabled) return;
  // Start records intent only. The PASSIVE worker checks GPIO before I/O.
  UsbTcStart(&D->Tc);
  InterlockedExchange(&D->TcRunning,1);
  WdfTimerStart(D->TcTimer,WDF_REL_TIMEOUT_IN_MS(1));
}
// Stop once per D0. ReleaseHardware may retry incomplete bus cleanup.
static void UsbTcPowerDown(USB_CONTROLLER *D) {
  ULONG Pass;
  if(!D->TcEnabled) return;
  BOOLEAN WasRunning=(BOOLEAN)InterlockedExchange(&D->TcRunning,0);
#ifdef USB_CONNECTOR_CODE
  UsbConnectorRoleReset(D);
#endif
  if(WasRunning) {
    // A worker that was already running may re-arm the timer once.
    for(Pass=0;Pass<2;Pass++) {
      WdfTimerStop(D->TcTimer,TRUE);
      WdfWorkItemFlush(D->TcWorker);
    }
  } else if(D->Tc.State==UsbTcStopped || D->TcPinBlocked) return;
  /* The worker has drained. Tell the accessory owner before changing
   * the port presentation, even if the subsequent stop times out. */
  UsbAccPublish(D);
  D->TcPinBlocked=FALSE;
  if(D->Tc.Supply) UsbChargerLock(&D->Charger);
  if(UsbTcStop(&D->Tc,USB_TC_STOP_BUDGET_MS)!=0) {
    UsbDiag(L"TcStopLate",D->Tc.State);
    UsbDiag(L"TcStopVbus",D->Charger.OffStatus);
    UsbDiag(L"TcStopVbusAnswer",D->Charger.OffAnswer);
  }
  if(D->Tc.Supply) {
    UsbChargerUnlock(&D->Charger);
    UsbChargerClose(D);
  }
  UsbTcDiag(D);
  UsbCloseTarget(&D->TcTargets[USB_TC_TCPC]);
  UsbCloseTarget(&D->TcTargets[USB_TC_CHARGER]);
}
static void UsbTcClose(USB_CONTROLLER *D) {
  ULONG Index;
  for(Index=0;Index<USB_TC_TARGETS;Index++) UsbCloseTarget(&D->TcTargets[Index]);
}
static int UsbTcSourcePowerReady(void *Context) {
  UNREFERENCED_PARAMETER(Context);
  return UsbTcOutputReady();
}
/* The Type-C receptacle is port 1 of the hub on the board, the pogo contacts
 * are port 2. UCX creates the endpoints of a device other than its default
 * one when the hub driver configures it. Those from before a hibernation
 * remain, on a device that is not enabled until it is enumerated again. */
#define USB_BOARD_HUB_TYPEC_PORT 1U
static int UsbTcSinkInUse(void *Context) {
  USB_CONTROLLER *D=Context;
  PLIST_ENTRY Link;
  int InUse=0;
  WdfSpinLockAcquire(D->EndpointLock);
  for(Link=D->Endpoints.Flink;Link!=&D->Endpoints && !InUse;Link=Link->Flink) {
    const USB_ENDPOINT *E=CONTAINING_RECORD(Link,USB_ENDPOINT,Link);
    InUse=E->Address && !E->Dead && E->Device->Enabled && E->Device->Address &&
        E->Device->Path.PortPathDepth>1U &&
        E->Device->Path.PortPath[1]==USB_BOARD_HUB_TYPEC_PORT;
  }
  WdfSpinLockRelease(D->EndpointLock);
  return InUse;
}
static NTSTATUS UsbTcBind(USB_CONTROLLER *D, BOOLEAN ChargerOwned) {
  USB_TC_IO Io;
  Io.Context=D;Io.ReadTcpc=UsbTcReadTcpc;Io.WriteTcpc=UsbTcWriteTcpc;
  Io.ReadCharger=UsbTcReadCharger;Io.WriteCharger=UsbTcWriteCharger;
  Io.ReadPins=UsbTcReadPins;Io.WritePin=UsbTcWritePin;Io.DelayMs=UsbTcDelay;Io.Mark=UsbTcMark;
  Io.WriteTcpcBlock=ChargerOwned?UsbTcWriteTcpcBlock:NULL;Io.NowMs=UsbTcNowMs;
  Io.SourcePowerReady=UsbTcSourcePowerReady;Io.SinkInUse=UsbTcSinkInUse;
  D->TcDiagState=MAXULONG;
  D->TcI2cStatus=STATUS_SUCCESS;
  return UsbTcInitialize(&D->Tc,&Io)==0?STATUS_SUCCESS:STATUS_DEVICE_CONFIGURATION_ERROR;
}
/* Firmware started the TCPC and the charger again during hibernation: begin
 * at UsbTcStopped, bound as PrepareHardware bound the engine, whatever state
 * a stop that ran out of time left behind. */
static void UsbTcRebind(USB_CONTROLLER *D) {
  USB_TC_SUPPLY *Supply=D->Tc.Supply;
  uint8_t UrsData=D->Tc.UrsData;
  if(!D->TcEnabled) return;
  (void)UsbTcBind(D,(BOOLEAN)(Supply!=NULL));
  D->Tc.Supply=Supply;D->Tc.UrsData=UrsData;
  D->TcPinBlocked=FALSE;
}

typedef enum { UsbSourceUnknown, UsbSourceAbsent, UsbSourceReady } USB_SOURCE_STATE;

static UCHAR UsbSampleTcpcControl(ULONG Sample) {
  return (UCHAR)(((Sample&USB_TYPEC_SAMPLE_ORIENT)?MTK_MUSB_PLATFORM_HUSB311_TCPC_ORIENT:0U)|
                 ((Sample&USB_TYPEC_SAMPLE_BIST)?MTK_MUSB_PLATFORM_HUSB311_TCPC_BIST:0U));
}
static UCHAR UsbSamplePowerControl(ULONG Sample) {
  return (Sample&USB_TYPEC_SAMPLE_VCONN)?MTK_MUSB_PLATFORM_HUSB311_POWER_VCONN:0U;
}
static BOOLEAN UsbSampleSourceAttached(ULONG Sample) {
  return MtkMusbPlatformHusb311VconnSourceAttached((UCHAR)(Sample>>8),(UCHAR)(Sample>>16),
      UsbSampleTcpcControl(Sample),UsbSamplePowerControl(Sample))?TRUE:FALSE;
}

static BOOLEAN UsbHostReadLease(USB_CONTROLLER *D,MTK_USB_ROLE_HOST_LEASE *Lease) {
  ULONGLONG Token=D->HostLease.Token;
  if(!Token || D->HostRevoked) return FALSE;
  if(D->HostPeer.Read(D->HostPeer.Header.Context,Token,Lease)!=STATUS_SUCCESS ||
      Lease->Token!=Token || Lease->PowerPath!=D->HostLease.PowerPath ||
      (Lease->PowerPath==MTK_MUSB_PLATFORM_POWER_PATH_ID_LOW_HUB && Lease->TypecSample!=0)) {
    UsbHostKick(D);
    return FALSE;
  }
  return !D->HostRevoked;
}

static USB_SOURCE_STATE UsbDecodeTypecSource(ULONG Sample,UCHAR *Cc,PULONG SampleOut) {
  UCHAR CcStatus,Role;
  const ULONG Detect=MTK_MUSB_PLATFORM_HUSB311_VBUS_DETECTION_ENABLED;
  if((Sample&USB_TYPEC_SAMPLE_MARKER_MASK)!=USB_TYPEC_POWER_SAMPLE ||
      ((Sample&(USB_TYPEC_SAMPLE_ORIENT|USB_TYPEC_SAMPLE_BIST)) && !(Sample&USB_TYPEC_SAMPLE_VCONN)) ||
      (Sample&(MTK_MUSB_PLATFORM_HUSB311_TCPC_INITIALIZING|Detect))!=Detect)
    return UsbSourceUnknown;
  if(!(Sample&MTK_MUSB_PLATFORM_HUSB311_VBUS_PRESENT)) return UsbSourceAbsent;
  CcStatus=(UCHAR)(Sample>>8);
  Role=(UCHAR)(Sample>>16);
  if((CcStatus&(MTK_MUSB_PLATFORM_HUSB311_CC_RESERVED_MASK |
                MTK_MUSB_PLATFORM_HUSB311_CC_LOOKING_FOR_CONNECTION)) ||
      (Role&MTK_MUSB_PLATFORM_HUSB311_ROLE_RESERVED_MASK))
    return UsbSourceUnknown;
  if(!UsbSampleSourceAttached(Sample)) return UsbSourceAbsent;
  // The validated source presentation has exactly one Rd termination; with
  // VCONN it is the pin that kept Rp.
  if(Sample&USB_TYPEC_SAMPLE_VCONN)
    *Cc=(Role&MTK_MUSB_PLATFORM_HUSB311_ROLE_CC1_MASK)==MTK_MUSB_PLATFORM_HUSB311_ROLE_RP?1:2;
  else
    *Cc=((CcStatus>>MTK_MUSB_PLATFORM_HUSB311_CC1_SHIFT)&
         MTK_MUSB_PLATFORM_HUSB311_CC_STATE_MASK)==MTK_MUSB_PLATFORM_HUSB311_SRC_RD?1:2;
  if(SampleOut) *SampleOut=Sample;
  return UsbSourceReady;
}

static USB_SOURCE_STATE UsbReadTypecSourceRaw(USB_CONTROLLER *D,BOOLEAN Discover,
                                               UCHAR *Cc,PULONG SampleOut) {
  ULONG Sample;
  NTSTATUS Status;
  *Cc=0;
  if(SampleOut) *SampleOut=0;
  if(!Discover && !D->TypecProbe) return UsbSourceReady;
  if(D->TcpcConnection) {
    Status=UsbSampleTcpc(D,&Sample);
  } else {
    Status=UsbAcpiInteger(D,"MTCV",&Sample);
    if(Status==STATUS_OBJECT_NAME_NOT_FOUND && !D->TypecProbe) return UsbSourceReady;
  }
  D->TypecProbe=TRUE;
  return Status==STATUS_SUCCESS?UsbDecodeTypecSource(Sample,Cc,SampleOut):UsbSourceUnknown;
}

static USB_SOURCE_STATE UsbReadBoardRoute(USB_CONTROLLER *D,ULONG Path,BOOLEAN Discover,
                                          BOOLEAN AllowLegacy) {
  ACPI_EVAL_INPUT_BUFFER_SIMPLE_INTEGER In={0};
  ULONG Ready=0;
  NTSTATUS Status;
  if(!Discover && !D->RouteProbe) return UsbSourceReady;
  In.Signature=ACPI_EVAL_INPUT_BUFFER_SIMPLE_INTEGER_SIGNATURE;
  RtlCopyMemory(In.MethodName,"MROU",4);
  In.IntegerArgument=Path;
  Status=UsbEvaluateAcpiInteger(D,&In,sizeof(In),&Ready);
  if(Status==STATUS_OBJECT_NAME_NOT_FOUND && !D->RouteProbe)
    return AllowLegacy?UsbSourceReady:UsbSourceAbsent;
  D->RouteProbe=TRUE;
  if(Status!=STATUS_SUCCESS || Ready>1) return UsbSourceUnknown;
  return Ready?UsbSourceReady:UsbSourceAbsent;
}

static USB_SOURCE_STATE UsbReadPortSourceEx(USB_CONTROLLER *D,BOOLEAN Discover,
                                             BOOLEAN AllowSwitch,UCHAR *Cc,PULONG SampleOut) {
  ULONG Path=D->PowerPath,AlternatePath;
  USB_SOURCE_STATE Source,Alternate;
  *Cc=0;
  if(SampleOut) *SampleOut=0;

  if(D->UrsHost) {
    MTK_USB_ROLE_HOST_LEASE Lease={0};
    if(!UsbHostReadLease(D,&Lease)) return UsbSourceAbsent;
    if(Lease.PowerPath==MTK_MUSB_PLATFORM_POWER_PATH_ID_LOW_HUB) return UsbSourceReady;
    if(Lease.TypecSample==MTK_USB_HOST_EXTERNAL_CC1 || Lease.TypecSample==MTK_USB_HOST_EXTERNAL_CC2) {
      *Cc=Lease.TypecSample==MTK_USB_HOST_EXTERNAL_CC1?1:2;
      if(SampleOut) *SampleOut=Lease.TypecSample;
      return UsbSourceReady;
    }
    return UsbDecodeTypecSource(Lease.TypecSample,Cc,SampleOut);
  }

  if(Path==USB_HANDOFF_PATH_ID_LOW_HUB_POWER) {
    Source=UsbReadBoardRoute(D,Path,Discover,TRUE);
    if(Source!=UsbSourceAbsent || !AllowSwitch) return Source;
    AlternatePath=USB_HANDOFF_PATH_TYPEC_SOURCE;
  } else {
    Source=UsbReadTypecSourceRaw(D,Discover,Cc,SampleOut);
    if(Source==UsbSourceReady) Source=UsbReadBoardRoute(D,Path,Discover,TRUE);
    if(Source==UsbSourceReady || !AllowSwitch || Path!=USB_HANDOFF_PATH_TYPEC_SOURCE)
      return Source;
    AlternatePath=USB_HANDOFF_PATH_ID_LOW_HUB_POWER;
  }

  // Pogo and the hub-backed Type-C route share the same root port.
  Alternate=UsbReadBoardRoute(D,AlternatePath,TRUE,FALSE);
  if(Alternate==UsbSourceReady && AlternatePath==USB_HANDOFF_PATH_TYPEC_SOURCE) {
    Alternate=UsbReadTypecSourceRaw(D,TRUE,Cc,SampleOut);
    if(Alternate==UsbSourceReady && !*Cc) Alternate=UsbSourceUnknown;
  }
  if(Alternate==UsbSourceReady) {
    D->PowerPath=AlternatePath;
    if(AlternatePath==USB_HANDOFF_PATH_ID_LOW_HUB_POWER) {
      *Cc=0;
      if(SampleOut) *SampleOut=0;
    }
    return UsbSourceReady;
  }
  return Source==UsbSourceUnknown || Alternate==UsbSourceUnknown?UsbSourceUnknown:UsbSourceAbsent;
}

static USB_SOURCE_STATE UsbReadPortSource(USB_CONTROLLER *D,BOOLEAN Discover,UCHAR *Cc,
                                           PULONG SampleOut) {
  return UsbReadPortSourceEx(D,Discover,TRUE,Cc,SampleOut);
}

static ULONG UsbClockIdentity(USB_CONTROLLER *D) {
  ULONG Clock=0;
  return NT_SUCCESS(UsbAcpiInteger(D,"MCLK",&Clock))?Clock:0;
}
static BOOLEAN UsbReadRetainedPower(USB_CONTROLLER *D,PUCHAR Power) {
  UCHAR Mask=USB_DEVCTL_HOST_SESSION_MASK;
  // A halted A-device can retain its PHY and tuning while restarting SESSION.
  if(D->SessionRestart) Mask&=(UCHAR)~USB_DEVCTL_SESSION;
  if(!D->Registers || !D->Phy ||
      (READ_REGISTER_UCHAR(D->Registers+USB_DEVCTL_REGISTER)&Mask)!=(USB_DEVCTL_HOST_SESSION&Mask))
    return FALSE;
  *Power=READ_REGISTER_UCHAR(D->Registers+USB_REG_POWER);
  return !(*Power&(USB_POWER_TRANSIENT_MASK|USB_POWER_SOFTCONN)) &&
      (!(*Power&USB_POWER_SUSPENDM) || D->WaitingForVbus || D->Core.PortPowerLost ||
       (D->Core.PortStatus&MUSB_PORT_SUSPEND));
}
static BOOLEAN UsbRetainedControllerReady(USB_CONTROLLER *D) {
  UCHAR Power;
  return UsbReadRetainedPower(D,&Power);
}
static BOOLEAN UsbRetainedHostReady(USB_CONTROLLER *D) {
  return UsbRetainedControllerReady(D) && UsbHostDevctlReady(D) && UsbHostPhyReady(D);
}

static BOOLEAN UsbPhyTuningOwned(USB_CONTROLLER *D) {
  return D->PhyBytes==MTK_MUSB_PLATFORM_PHY_REG_BYTES;
}
static BOOLEAN UsbPhyHostSignalsSafe(USB_CONTROLLER *D) {
  ULONG Dtm0,Dtm1,Acr6;
  Dtm0=READ_REGISTER_ULONG((PULONG)(D->Phy+MTK_MUSB_PLATFORM_PHY_DTM0));
  Dtm1=READ_REGISTER_ULONG((PULONG)(D->Phy+MTK_MUSB_PLATFORM_PHY_DTM1));
  Acr6=READ_REGISTER_ULONG((PULONG)(D->Phy+MTK_MUSB_PLATFORM_PHY_ACR6));
  /* The stock TPHY clears forced UART and UART enable in USB mode. */
  return !(Dtm0&0x04000000U) && !(Dtm1&0x00010000U) &&
      MtkMusbPlatformHostPhyLinkReady(Acr6,Dtm0,Dtm1) &&
      !(READ_REGISTER_ULONG((PULONG)(D->Phy+USB_PHY_ACR5))&USB_PHY_CALIBRATING);
}
static BOOLEAN UsbPhyTuningSafe(USB_CONTROLLER *D) {
  return UsbRetainedControllerReady(D) && UsbPhyHostSignalsSafe(D);
}
static BOOLEAN UsbRetainedSignalsReady(USB_CONTROLLER *D) {
  return UsbPhyTuningOwned(D)?UsbPhyTuningSafe(D):
      (UsbRetainedControllerReady(D) && UsbHostPhyReady(D));
}
static BOOLEAN UsbResumeSignalsReady(USB_CONTROLLER *D) {
  return UsbRetainedSignalsReady(D) && UsbHostDevctlReady(D);
}
static BOOLEAN UsbCapturePhyTuning(USB_CONTROLLER *D,USB_PHY_TUNING *Tuning) {
  if(!UsbPhyTuningSafe(D)) return FALSE;
  for(ULONG I=0;I<ARRAYSIZE(UsbPhyTuningFields);++I)
    Tuning->Values[I]=READ_REGISTER_ULONG((PULONG)(D->Phy+UsbPhyTuningFields[I].Offset))&
        UsbPhyTuningFields[I].Mask;
  return UsbPhyTuningSafe(D);
}
static BOOLEAN UsbRestoreRetainedRegisters(USB_CONTROLLER *D,UCHAR PowerMode,
                                            const USB_PHY_TUNING *Tuning) {
  BOOLEAN Valid=FALSE;
  UCHAR Power;
  UCHAR Mask=USB_POWER_MODE_MASK;
  if(D->WaitingForVbus) Mask|=USB_POWER_SUSPENDM;
  if(!UsbLock(D)) return FALSE;
  if(!UsbResumeSignalsReady(D) || !UsbReadRetainedPower(D,&Power)) goto Done;

  /* Stock musb_restore_context writes the saved POWER byte before the
   * endpoint context. After VBUS loss, a formerly suspended device must
   * enumerate again, so release its stale SUSPENDM without signaling RESUME.
   * RESET and the hardware-owned speed bit are never replayed. */
  if((Power&Mask)!=PowerMode) {
    WRITE_REGISTER_UCHAR(D->Registers+USB_REG_POWER,
                         (UCHAR)((Power&~Mask)|PowerMode));
    if(!UsbReadRetainedPower(D,&Power) || (Power&Mask)!=PowerMode) goto Done;
  }
  if(UsbPhyTuningOwned(D)) {
    for(ULONG I=0;I<ARRAYSIZE(UsbPhyTuningFields);++I) {
      ULONG Mask=UsbPhyTuningFields[I].Mask, Value;
      PULONG Address=(PULONG)(D->Phy+UsbPhyTuningFields[I].Offset);
      if(!UsbResumeSignalsReady(D)) goto Done;
      Value=READ_REGISTER_ULONG(Address);
      if((Value&Mask)==Tuning->Values[I]) continue;
      WRITE_REGISTER_ULONG(Address,(Value&~Mask)|Tuning->Values[I]);
      if((READ_REGISTER_ULONG(Address)&Mask)!=Tuning->Values[I]) goto Done;
    }
  }
  Valid=UsbResumeSignalsReady(D) && UsbRetainedHostReady(D);
Done:
  UsbUnlock(D);
  return Valid;
}
static MTK_MUSB_PLATFORM_IO UsbPlatformIo(USB_CONTROLLER *D) {
  return (MTK_MUSB_PLATFORM_IO){
    .Context=D,.ControllerLength=USB_BYTES,
    .Read8=UsbRead8,.Read16=UsbRead16,.Read32=UsbRead32,
    .Write8=UsbWrite8,.Write16=UsbWrite16,.Write32=UsbWrite32,
    .TryLock=UsbLock,.Unlock=UsbUnlock
  };
}
static MTK_USB_PHY_STATUS
UsbColdPhyRead32(void *Context,uint32_t Offset,uint32_t *Value)
{
  USB_CONTROLLER *D=(USB_CONTROLLER *)Context;
  if(!D||!Value||!D->Phy||!UsbPhyTuningOwned(D)||(Offset&3U)||
      (uint64_t)Offset+sizeof(*Value)>D->PhyBytes) return MtkUsbPhyInvalid;
  *Value=READ_REGISTER_ULONG((PULONG)(D->Phy+Offset));
  return MtkUsbPhySuccess;
}

static MTK_USB_PHY_STATUS
UsbColdPhyWrite32(void *Context,uint32_t Offset,uint32_t Value)
{
  USB_CONTROLLER *D=(USB_CONTROLLER *)Context;
  if(!D||!D->Phy||!UsbPhyTuningOwned(D)||(Offset&3U)||
      (uint64_t)Offset+sizeof(Value)>D->PhyBytes) return MtkUsbPhyInvalid;
  WRITE_REGISTER_ULONG((PULONG)(D->Phy+Offset),Value);
  return MtkUsbPhySuccess;
}

static MTK_USB_PHY_STATUS
UsbColdPhyNowNs(void *Context,uint64_t *Value)
{
  USB_CONTROLLER *D=(USB_CONTROLLER *)Context;
  if(!D||!Value) return MtkUsbPhyInvalid;
  *Value=UsbNow(NULL)*1000ULL;
  return MtkUsbPhySuccess;
}

static MTK_USB_PHY_STATUS
UsbColdPhyDelayUs(void *Context,uint32_t Microseconds)
{
  USB_CONTROLLER *D=(USB_CONTROLLER *)Context;
  if(!D||KeGetCurrentIrql()!=PASSIVE_LEVEL||Microseconds>10000U)
    return MtkUsbPhyDelayError;
  UsbDelay(NULL,Microseconds);
  return MtkUsbPhySuccess;
}

static MTK_USB_PHY_STATUS
UsbColdPhyResolveClock(void *Context,MTK_USB_PHY_CLOCK_SLOT Slot,uint8_t *Present)
{
  USB_CONTROLLER *D=(USB_CONTROLLER *)Context;
  if(!D||!Present||(uint32_t)Slot>=(uint32_t)MtkUsbPhyClockCount||
      !D->ResumeClock||UsbClockIdentity(D)!=D->ResumeClock)
    return MtkUsbPhyNotReady;
  /* MCLK/MGON owns the fixed board clock contract. The PHY core must not
   * acquire an independent clock reference through an absent Windows provider. */
  *Present=0U;
  return MtkUsbPhySuccess;
}

static MTK_USB_PHY_STATUS
UsbColdPhyClockAction(void *Context,MTK_USB_PHY_CLOCK_SLOT Slot)
{
  UNREFERENCED_PARAMETER(Context);
  UNREFERENCED_PARAMETER(Slot);
  return MtkUsbPhyUnsupported;
}

static MTK_USB_PHY_STATUS
UsbColdPhyReadCachedCalibration(void *Context,const char *Name,
                                uint32_t Mask,uint32_t *RawValue)
{
  USB_CONTROLLER *D=(USB_CONTROLLER *)Context;
  static const CHAR Cell[]="intr_cal";
  ULONG Index;
  if(!D||!Name||!RawValue||Mask!=MTK_USB_TPHY_NVMEM_MASK||
      !D->ResumeClock) return MtkUsbPhyInvalid;
  for(Index=0U;Index<sizeof(Cell);++Index)
    if(Name[Index]!=Cell[Index]) return MtkUsbPhyUnsupported;
  /* Reuse the validated ACR1 snapshot; do not access devinfo or raw NVMEM. */
  *RawValue=(D->ColdPhySnapshot.Acr1>>19)&Mask;
  return MtkUsbPhySuccess;
}

static NTSTATUS
UsbColdPhyStatusToNt(MTK_USB_PHY_STATUS Status)
{
  switch(Status) {
    case MtkUsbPhySuccess: return STATUS_SUCCESS;
    case MtkUsbPhyInvalid: return STATUS_INVALID_PARAMETER;
    case MtkUsbPhyUnsupported: return STATUS_NOT_SUPPORTED;
    case MtkUsbPhyNotReady: return STATUS_DEVICE_NOT_READY;
    case MtkUsbPhyBusy: return STATUS_DEVICE_BUSY;
    case MtkUsbPhyTimeout: return STATUS_IO_TIMEOUT;
    case MtkUsbPhyClockError: return STATUS_DEVICE_CONFIGURATION_ERROR;
    case MtkUsbPhyNvmemError: return STATUS_DATA_ERROR;
    default: return STATUS_IO_DEVICE_ERROR;
  }
}

static NTSTATUS
UsbColdPhyPrepare(USB_CONTROLLER *D)
{
  MTK_USB_PHY_IO Io={0};
  MTK_USB_PHY_STATUS Ps;
  if(!D||D->ColdPhyBound||!D->Phy||!UsbPhyTuningOwned(D)||
      !D->ResumeTuningValid||!D->ResumeClock||UsbClockIdentity(D)!=D->ResumeClock)
    return STATUS_DEVICE_NOT_READY;
  D->ColdPhySnapshot.Acr5=D->ResumeTuning.Values[0];
  D->ColdPhySnapshot.Acr1=D->ResumeTuning.Values[1];
  D->ColdPhySnapshot.Acr6=D->ResumeTuning.Values[2];
  Ps=MtkUsbPhyCoreBuildResumeProfile(&D->ColdPhySnapshot,
      &D->ColdPhyConfig,&D->ColdPhyHostTuning);
  if(Ps!=MtkUsbPhySuccess) return UsbColdPhyStatusToNt(Ps);
  Io.Context=D;
  Io.PhyBase=MTK_MUSB_PLATFORM_PHY_BASE;
  Io.PhyLength=D->PhyBytes;
  Io.Read32=UsbColdPhyRead32;
  Io.Write32=UsbColdPhyWrite32;
  Io.NowNs=UsbColdPhyNowNs;
  Io.DelayUs=UsbColdPhyDelayUs;
  Io.ResolveClock=UsbColdPhyResolveClock;
  Io.ClockPrepare=UsbColdPhyClockAction;
  Io.ClockEnable=UsbColdPhyClockAction;
  Io.ClockDisable=UsbColdPhyClockAction;
  Io.ClockUnprepare=UsbColdPhyClockAction;
  Io.ReadNvmemCell=UsbColdPhyReadCachedCalibration;
  Ps=MtkUsbPhyCoreInitialize(&D->ColdPhy,&Io,&D->ColdPhyConfig);
  if(Ps!=MtkUsbPhySuccess) {
    if(D->ColdPhy.Signature!=0U) D->ColdPhyBound=TRUE;
    return UsbColdPhyStatusToNt(Ps);
  }
  D->ColdPhyBound=TRUE;
  Ps=MtkUsbPhyCorePowerOn(&D->ColdPhy);
  if(Ps==MtkUsbPhySuccess)
    Ps=MtkUsbPhyCoreSetUsbMode(&D->ColdPhy,MtkUsbPhyModeOtg,NULL);
  if(Ps!=MtkUsbPhySuccess) return UsbColdPhyStatusToNt(Ps);
  D->ColdPhyMode=MTK_MUSB_PLATFORM_PHY_USB_MODE_OTG;
  RtlZeroMemory(&D->ColdPhySession,sizeof(D->ColdPhySession));
  return STATUS_SUCCESS;
}

static NTSTATUS
UsbColdPhyRelease(USB_CONTROLLER *D)
{
  MTK_USB_PHY_STATUS Ps;
  if(!D||!D->ColdPhyBound) return STATUS_SUCCESS;
  if(MtkUsbPhyCoreIsPowered(&D->ColdPhy)||
      D->ColdPhy.PowerCleanupPending) {
    Ps=MtkUsbPhyCorePowerOff(&D->ColdPhy);
    if(Ps!=MtkUsbPhySuccess) return UsbColdPhyStatusToNt(Ps);
  }
  Ps=MtkUsbPhyCoreExit(&D->ColdPhy);
  if(Ps!=MtkUsbPhySuccess) return UsbColdPhyStatusToNt(Ps);
  D->ColdPhyBound=FALSE;
  RtlZeroMemory(&D->ColdPhySession,sizeof(D->ColdPhySession));
  D->ColdPhyMode=MTK_MUSB_PLATFORM_PHY_USB_MODE_UNKNOWN;
  return STATUS_SUCCESS;
}

static int
UsbColdGetTimeUs(void *Context,uint64_t *Microseconds)
{
  if(!Context||!Microseconds) return 0;
  *Microseconds=UsbNow(NULL);
  return 1;
}

static int
UsbColdFreshGuard(void *Context,uint32_t Phase,
                  MTK_MUSB_PLATFORM_COLD_EVIDENCE *Evidence)
{
  USB_CONTROLLER *D=(USB_CONTROLLER *)Context;
  MTK_MUSB_PLATFORM_EVIDENCE *P;
  BOOLEAN StopPhase;
  UCHAR Cc=0,CcStatus=0,RoleControl=0,PowerStatus=0;
  ULONG Sample=0,Clock,Path;
  if(!D||!Evidence||!D->Prepared||!D->Registers||!D->Phy||
      !D->ColdStartOwned||!D->ResumeTuningValid||!D->ColdOwnerToken||
      D->ColdSampleSequence==MAXULONG) return 0;
  StopPhase=Phase==MtkMusbPlatformColdBeforeStop||
      Phase==MtkMusbPlatformColdAfterStop;
  Clock=UsbClockIdentity(D);
  if(!Clock||Clock!=D->ResumeClock) return 0;
  Path=D->PowerPath;
  if(Path!=USB_HANDOFF_PATH_TYPEC_SOURCE&&
      Path!=USB_HANDOFF_PATH_TYPEC_ONLY&&
      Path!=USB_HANDOFF_PATH_ID_LOW_HUB_POWER&&
      Path!=USB_HANDOFF_PATH_LEGACY) return 0;
  if(!StopPhase) {
    if(UsbReadPortSourceEx(D,TRUE,FALSE,&Cc,&Sample)!=UsbSourceReady || !D->RouteProbe) return 0;
    if(Path!=USB_HANDOFF_PATH_ID_LOW_HUB_POWER) {
      if(!D->TypecProbe||Sample==0U) return 0;
      if(D->ColdRoleToken==0U) {
        D->ColdTypecCc=Cc;
        D->ColdRoleToken=((uint64_t)D->ColdGeneration<<32)|
            ((uint64_t)Path<<8)|(uint64_t)Cc|1U;
      } else if(Cc!=D->ColdTypecCc) {
        return 0;
      }
    } else if(D->ColdIdLowToken==0U) {
      D->ColdIdLowToken=((uint64_t)D->ColdGeneration<<32)|
          ((uint64_t)Path<<8)|1U;
    }
  }

  RtlZeroMemory(Evidence,sizeof(*Evidence));
  Evidence->ExclusiveOwnerToken=D->ColdOwnerToken;
  Evidence->SampleSequence=++D->ColdSampleSequence;
  Evidence->DataRoleToken=D->ColdRoleToken;
  Evidence->UsbDataRole=Path==USB_HANDOFF_PATH_ID_LOW_HUB_POWER?
      MTK_MUSB_PLATFORM_USB_DATA_ROLE_HOST_ID_LOW:
      MTK_MUSB_PLATFORM_USB_DATA_ROLE_DFP;
  Evidence->PhyUsbMode=D->ColdPhyMode;
  P=&Evidence->Platform;
  P->ControllerBase=USB_BASE;
  P->ControllerLength=USB_BYTES;
  P->PhyBase=MTK_MUSB_PLATFORM_PHY_BASE;
  P->PhyLength=D->PhyBytes;
  P->ControllerMapped=P->PhyMapped=1U;
  P->AcpiColdFlags=MTK_MUSB_PLATFORM_ACPI_CLOCK_VALID;
  P->AcpiClockIdentity=Clock;
  if(Path==USB_HANDOFF_PATH_TYPEC_SOURCE||
      Path==USB_HANDOFF_PATH_TYPEC_ONLY)
    P->HostPowerPath=Path==USB_HANDOFF_PATH_TYPEC_ONLY?
        MTK_MUSB_PLATFORM_POWER_PATH_TYPEC_ONLY:
        MTK_MUSB_PLATFORM_POWER_PATH_TYPEC_SOURCE;
  else if(Path==USB_HANDOFF_PATH_ID_LOW_HUB_POWER) {
    P->HostPowerPath=MTK_MUSB_PLATFORM_POWER_PATH_ID_LOW_HUB;
    P->IdLowRoleToken=D->ColdIdLowToken;
  } else
    P->HostPowerPath=MTK_MUSB_PLATFORM_POWER_PATH_LEGACY_TYPEC;

  if(!StopPhase) {
    P->AcpiColdFlags|=MTK_MUSB_PLATFORM_ACPI_ROUTE_VALID;
    if(Path==USB_HANDOFF_PATH_ID_LOW_HUB_POWER) {
      if(!D->ColdIdLowToken) return 0;
      P->AcpiColdFlags|=MTK_MUSB_PLATFORM_ACPI_ID_LOW_ROUTE;
    } else {
      CcStatus=(UCHAR)(Sample>>8);
      RoleControl=(UCHAR)(Sample>>16);
      PowerStatus=(UCHAR)Sample;
      if((Sample&USB_TYPEC_SAMPLE_MARKER_MASK)!=USB_TYPEC_POWER_SAMPLE||
          !UsbSampleSourceAttached(Sample)||
          (PowerStatus&(MTK_MUSB_PLATFORM_HUSB311_TCPC_INITIALIZING|
            MTK_MUSB_PLATFORM_HUSB311_VBUS_DETECTION_ENABLED|
            MTK_MUSB_PLATFORM_HUSB311_VBUS_PRESENT))!=
            (MTK_MUSB_PLATFORM_HUSB311_VBUS_DETECTION_ENABLED|
             MTK_MUSB_PLATFORM_HUSB311_VBUS_PRESENT)) return 0;
      P->AcpiColdFlags|=MTK_MUSB_PLATFORM_ACPI_TYPEC_SOURCE;
      P->Husb311PowerStatusReadValid=1U;
      P->Husb311PowerStatus=PowerStatus;
      P->Husb311CcStatusReadValid=1U;
      P->Husb311CcStatus=CcStatus;
      P->Husb311RoleControl=RoleControl;
      P->Husb311TcpcControl=UsbSampleTcpcControl(Sample);
      P->Husb311PowerControl=UsbSamplePowerControl(Sample);
    }
  }

  P->PhyState=D->ColdPhy.State==MTK_USB_TPHY_STATE_FAULTED?
      MTK_MUSB_PLATFORM_PHY_STATE_FAULTED:
      MtkUsbPhyCoreIsPowered(&D->ColdPhy)?
        MTK_MUSB_PLATFORM_PHY_POWERED:MTK_MUSB_PLATFORM_PHY_STATE_UNOBSERVED;
  P->PhyPowerCleanupPending=D->ColdPhy.PowerCleanupPending?
      MTK_MUSB_PLATFORM_PHY_POWER_CLEANUP_PENDING:0U;
  P->PhyReadMask=0x0fU;
  P->PhyAcr1=READ_REGISTER_ULONG((PULONG)(D->Phy+MTK_MUSB_PLATFORM_PHY_ACR1));
  P->PhyAcr6=READ_REGISTER_ULONG((PULONG)(D->Phy+MTK_MUSB_PLATFORM_PHY_ACR6));
  P->PhyDtm0=READ_REGISTER_ULONG((PULONG)(D->Phy+MTK_MUSB_PLATFORM_PHY_DTM0));
  P->PhyDtm1=READ_REGISTER_ULONG((PULONG)(D->Phy+MTK_MUSB_PLATFORM_PHY_DTM1));
  return 1;
}

static int
UsbColdSetPhyMode(void *Context,uint32_t Mode)
{
  USB_CONTROLLER *D=(USB_CONTROLLER *)Context;
  MTK_USB_PHY_STATUS Ps;
  if(!D||!D->ColdPhyBound||!MtkUsbPhyCoreIsPowered(&D->ColdPhy))
    return 0;
  if(Mode==MTK_MUSB_PLATFORM_PHY_USB_MODE_HOST) {
    /* After the stock INVALID hold the session is already owned (it keeps
     * the original DTM1 for the restore); otherwise acquire it now. */
    if(D->ColdPhySession.Owned>1U) return 0;
    Ps=D->ColdPhySession.Owned?MtkUsbPhySuccess:
       MtkUsbPhyCoreSetMusbSession(&D->ColdPhy,&D->ColdPhySession,
        MtkUsbPhyMusbAcquire);
    if(Ps==MtkUsbPhySuccess)
      Ps=MtkUsbPhyCoreSetUsbMode(&D->ColdPhy,MtkUsbPhyModeHost,
          &D->ColdPhyHostTuning);
    if(Ps==MtkUsbPhySuccess)
      Ps=MtkUsbPhyCoreSetMusbSession(&D->ColdPhy,&D->ColdPhySession,
          MtkUsbPhyMusbHost);
  } else if(Mode==MTK_MUSB_PLATFORM_PHY_USB_MODE_OTG) {
    Ps=D->ColdPhySession.Owned?
      MtkUsbPhyCoreSetMusbSession(&D->ColdPhy,&D->ColdPhySession,
          MtkUsbPhyMusbRestore):MtkUsbPhySuccess;
    if(Ps==MtkUsbPhySuccess)
      Ps=MtkUsbPhyCoreSetUsbMode(&D->ColdPhy,MtkUsbPhyModeOtg,NULL);
  } else if(Mode==MTK_MUSB_PLATFORM_PHY_USB_MODE_INVALID) {
    if(D->ColdPhySession.Owned!=0U) return 0;
    Ps=MtkUsbPhyCoreSetMusbSession(&D->ColdPhy,&D->ColdPhySession,
        MtkUsbPhyMusbInvalid);
  } else {
    return 0;
  }
  if(Ps!=MtkUsbPhySuccess) return 0;
  D->ColdPhyMode=(UCHAR)Mode;
  return 1;
}

static MTK_MUSB_PLATFORM_COLD_HOST_CALLBACKS
UsbColdCallbacks(USB_CONTROLLER *D)
{
  MTK_MUSB_PLATFORM_COLD_HOST_CALLBACKS C={0};
  C.Context=D;
  C.FreshGuard=UsbColdFreshGuard;
  C.SetPhyMode=UsbColdSetPhyMode;
  C.GetTimeUs=UsbColdGetTimeUs;
  return C;
}

static NTSTATUS UsbHostQueryPeer(USB_CONTROLLER *D) {
  MTK_USB_ROLE_HOST_PEER *Peer=&D->HostPeer;
  NTSTATUS Status=WdfFdoQueryForInterface(D->Device,&GUID_MTK_USB_ROLE_HOST_PEER,
      &Peer->Header,sizeof(*Peer),MTK_USB_ROLE_HOST_PEER_VERSION,NULL);
  if(NT_SUCCESS(Status) &&
      (Peer->Header.Size<sizeof(*Peer) || Peer->Header.Version!=MTK_USB_ROLE_HOST_PEER_VERSION ||
       !Peer->Header.InterfaceReference || !Peer->Header.InterfaceDereference ||
       !Peer->Acquire || !Peer->Read || !Peer->Release)) {
    if(Peer->Header.InterfaceDereference) Peer->Header.InterfaceDereference(Peer->Header.Context);
    Status=STATUS_NOINTERFACE;
  }
  if(!NT_SUCCESS(Status)) RtlZeroMemory(Peer,sizeof(*Peer));
  return Status;
}

enum { UsbUrsMac=1, UsbUrsHandoff=2, UsbUrsPhy=4 };

static BOOLEAN UsbUrsMemory(PCM_PARTIAL_RESOURCE_DESCRIPTOR Raw,
                            PCM_PARTIAL_RESOURCE_DESCRIPTOR Translated,ULONG *Seen,ULONG *PhyBytes) {
  ULONGLONG Address=(ULONGLONG)Raw->u.Memory.Start.QuadPart;
  ULONG Bytes,Bit;
  USHORT Access=CM_RESOURCE_MEMORY_READ_WRITE;
  const USHORT Mask=CM_RESOURCE_MEMORY_READ_ONLY|CM_RESOURCE_MEMORY_WRITE_ONLY;

  switch(Address) {
  case USB_BASE: Bit=UsbUrsMac;Bytes=USB_BYTES;break;
  case USB_HANDOFF: Bit=UsbUrsHandoff;Bytes=USB_HANDOFF_BYTES;Access=CM_RESOURCE_MEMORY_READ_ONLY;break;
  case MTK_MUSB_PLATFORM_PHY_BASE: Bit=UsbUrsPhy;Bytes=MTK_MUSB_PLATFORM_PHY_REG_BYTES;break;
  default: return FALSE;
  }
  if((*Seen&Bit) || Address!=(ULONGLONG)Translated->u.Memory.Start.QuadPart ||
      Raw->u.Memory.Length!=Bytes || Translated->u.Memory.Length!=Bytes ||
      (Raw->Flags&Mask)!=Access || (Translated->Flags&Mask)!=Access)
    return FALSE;
  *Seen|=Bit;
  if(Bit==UsbUrsPhy) *PhyBytes=Bytes;
  return TRUE;
}

static void UsbUnmap(USB_CONTROLLER *D) {
  // KMDF disconnects the ISR before ReleaseHardware and disposes of the
  // interrupt created in PrepareHardware after this callback returns.
  D->Interrupt=NULL;D->InterruptReady=D->InterruptOwned=D->InterruptUnmasked=FALSE;
  D->InterruptMaskFault=FALSE;
  UsbCloseTcpc(D);
  if(D->Tc.Supply) {
    UsbChargerClose(D);
    D->Tc.Supply=NULL;
  }
  UsbTcClose(D);
  D->TcpcConnection=0;
  D->TcEnabled=FALSE;
  RtlZeroMemory(D->TcConnections,sizeof(D->TcConnections));
  if(D->Phy) MmUnmapIoSpace(D->Phy,D->PhyBytes);
  if(D->Handoff) MmUnmapIoSpace(D->Handoff,USB_HANDOFF_BYTES);
  if(D->Registers) MmUnmapIoSpace(D->Registers,USB_BYTES);
  D->Phy=NULL;
  D->PhyBytes=0;
  D->Handoff=NULL;
  D->Registers=NULL;
  if(D->HostPeer.Header.InterfaceDereference)
    D->HostPeer.Header.InterfaceDereference(D->HostPeer.Header.Context);
  RtlZeroMemory(&D->HostPeer,sizeof(D->HostPeer));
}
enum {
  UsbPrepareResourceCount = 1,
  UsbPrepareDescriptor,
  UsbPrepareUrsMemory,
  UsbPrepareMemoryCount,
  UsbPrepareRawAccess,
  UsbPrepareAccess,
  UsbPrepareMemoryShape,
  UsbPrepareInterrupt,
  UsbPrepareUnexpectedConnection,
  UsbPrepareConnectionShape,
  UsbPrepareConnectionType,
  UsbPrepareResourceType,
  UsbPrepareRequired,
  UsbPrepareTypecResource,
  UsbPrepareTypecBind,
  UsbPreparePeer,
  UsbPrepareMapMac,
  UsbPrepareMapHandoff,
  UsbPrepareMapPhy,
  UsbPrepareInterruptCreate,
  UsbPrepareReady
};
static NTSTATUS UsbLifecycleResult(BOOLEAN Prepare,ULONG Step,ULONG Detail,NTSTATUS Status) {
  if(KeGetCurrentIrql()==PASSIVE_LEVEL) {
    UsbDiag(Prepare?L"MtkUsbPrepareStage":L"MtkUsbReleaseStage",Step);
    UsbDiag(Prepare?L"MtkUsbPrepareDetail":L"MtkUsbReleaseDetail",Detail);
    UsbDiag(Prepare?L"MtkUsbPrepareStatus":L"MtkUsbReleaseStatus",(ULONG)Status);
    if(!NT_SUCCESS(Status)) DbgPrintEx(DPFLTR_IHVDRIVER_ID,DPFLTR_ERROR_LEVEL,
        "MtkUsb: %s step %lu status 0x%08lx detail %lu\n",
        Prepare?"prepare":"release",Step,(ULONG)Status,Detail);
  }
  return Status;
}
static NTSTATUS UsbPrepare(WDFDEVICE Device,WDFCMRESLIST Raw,WDFCMRESLIST Translated) {
    T70_TRACE_ENTRY();
  USB_CONTROLLER *D=UsbControllerContext(Device);ULONG I,Mem=0,PhyBytes=0;PHYSICAL_ADDRESS A;
  WDF_INTERRUPT_CONFIG InterruptConfig;
  PCM_PARTIAL_RESOURCE_DESCRIPTOR RawInterrupt=NULL,TranslatedInterrupt=NULL;
  NTSTATUS Status=STATUS_INSUFFICIENT_RESOURCES;
  ULONGLONG Connections[USB_TC_TARGETS]={0};
  ULONG I2cCount=0,GpioCount=0,UrsMemory=0,Step=UsbPrepareMapMac;
  UsbStage(D,UsbStagePrepare,0);
  BOOLEAN TcEnabled;
  if(D->Prepared || WdfCmResourceListGetCount(Raw)!=WdfCmResourceListGetCount(Translated)) return (NTSTATUS)T70_TRACE_RESULT(UsbLifecycleResult(TRUE,UsbPrepareResourceCount,0,STATUS_DEVICE_CONFIGURATION_ERROR));
  for(I=0;I<WdfCmResourceListGetCount(Translated);I++) {
    PCM_PARTIAL_RESOURCE_DESCRIPTOR R=WdfCmResourceListGetDescriptor(Raw,I),T=WdfCmResourceListGetDescriptor(Translated,I);
    if(!R || !T || R->Type!=T->Type) return (NTSTATUS)T70_TRACE_RESULT(UsbLifecycleResult(TRUE,UsbPrepareDescriptor,I,STATUS_DEVICE_CONFIGURATION_ERROR));
    if(T->Type==CmResourceTypeMemory) {
      if(D->UrsHost) {
        if(!UsbUrsMemory(R,T,&UrsMemory,&PhyBytes)) return (NTSTATUS)T70_TRACE_RESULT(UsbLifecycleResult(TRUE,UsbPrepareUrsMemory,I,STATUS_DEVICE_CONFIGURATION_ERROR));
        continue;
      }
      static const ULONGLONG Addresses[]={USB_BASE,USB_HANDOFF,MTK_MUSB_PLATFORM_PHY_BASE};
      static const ULONG Lengths[]={USB_BYTES,USB_HANDOFF_BYTES,MTK_MUSB_PLATFORM_PHY_BYTES};
      const USHORT AccessMask=CM_RESOURCE_MEMORY_READ_ONLY|CM_RESOURCE_MEMORY_WRITE_ONLY;
      ULONGLONG Address;ULONG Bytes;
      USHORT Access=T->Flags&AccessMask;
      if(Mem>=ARRAYSIZE(Addresses)) return (NTSTATUS)T70_TRACE_RESULT(UsbLifecycleResult(TRUE,UsbPrepareMemoryCount,I,STATUS_DEVICE_CONFIGURATION_ERROR));
      Address=Addresses[Mem];Bytes=Lengths[Mem];
      if(Mem==2 && Access==CM_RESOURCE_MEMORY_READ_WRITE) {
        /* Only the DT PHY child aperture has OS write ownership. */
        if((R->Flags&AccessMask)!=CM_RESOURCE_MEMORY_READ_WRITE) return (NTSTATUS)T70_TRACE_RESULT(UsbLifecycleResult(TRUE,UsbPrepareRawAccess,I,STATUS_DEVICE_CONFIGURATION_ERROR));
        Bytes=MTK_MUSB_PLATFORM_PHY_REG_BYTES;
      } else if(Access!=(Mem?CM_RESOURCE_MEMORY_READ_ONLY:CM_RESOURCE_MEMORY_READ_WRITE)) {
        return (NTSTATUS)T70_TRACE_RESULT(UsbLifecycleResult(TRUE,UsbPrepareAccess,I,STATUS_DEVICE_CONFIGURATION_ERROR));
      }
      if((ULONGLONG)R->u.Memory.Start.QuadPart!=Address || (ULONGLONG)T->u.Memory.Start.QuadPart!=Address ||
          R->u.Memory.Length!=Bytes || T->u.Memory.Length!=Bytes) return (NTSTATUS)T70_TRACE_RESULT(UsbLifecycleResult(TRUE,UsbPrepareMemoryShape,I,STATUS_DEVICE_CONFIGURATION_ERROR));
      if(Mem==2) PhyBytes=Bytes;
      Mem++;
    } else if(T->Type==CmResourceTypeInterrupt) {
      if(TranslatedInterrupt || (T->Flags&(CM_RESOURCE_INTERRUPT_MESSAGE|CM_RESOURCE_INTERRUPT_LATCHED)) ||
          (D->UrsHost && (R->Flags&(CM_RESOURCE_INTERRUPT_MESSAGE|CM_RESOURCE_INTERRUPT_LATCHED))) ||
          R->u.Interrupt.Vector!=USB_GSIV) return (NTSTATUS)T70_TRACE_RESULT(UsbLifecycleResult(TRUE,UsbPrepareInterrupt,I,STATUS_DEVICE_CONFIGURATION_ERROR));
      RawInterrupt=R;
      TranslatedInterrupt=T;
    } else if(T->Type==CmResourceTypeConnection) {
      if(D->UrsHost) return (NTSTATUS)T70_TRACE_RESULT(UsbLifecycleResult(TRUE,UsbPrepareUnexpectedConnection,I,STATUS_DEVICE_CONFIGURATION_ERROR));
      ULONGLONG Id=((ULONGLONG)T->u.Connection.IdHighPart<<32)|T->u.Connection.IdLowPart;
      if(R->u.Connection.Class!=T->u.Connection.Class || R->u.Connection.Type!=T->u.Connection.Type ||
          R->u.Connection.IdLowPart!=T->u.Connection.IdLowPart || R->u.Connection.IdHighPart!=T->u.Connection.IdHighPart ||
          !Id)
        return (NTSTATUS)T70_TRACE_RESULT(UsbLifecycleResult(TRUE,UsbPrepareConnectionShape,I,STATUS_DEVICE_CONFIGURATION_ERROR));
      // The TCPC, then the charger; the charge-enable pin, then the OTG pin.
      if(T->u.Connection.Class==CM_RESOURCE_CONNECTION_CLASS_SERIAL &&
          T->u.Connection.Type==CM_RESOURCE_CONNECTION_TYPE_SERIAL_I2C && I2cCount<2)
        Connections[USB_TC_TCPC+I2cCount++]=Id;
      else if(T->u.Connection.Class==CM_RESOURCE_CONNECTION_CLASS_GPIO &&
          T->u.Connection.Type==CM_RESOURCE_CONNECTION_TYPE_GPIO_IO && GpioCount<2)
        Connections[USB_TC_PIN48+GpioCount++]=Id;
      else return (NTSTATUS)T70_TRACE_RESULT(UsbLifecycleResult(TRUE,UsbPrepareConnectionType,I,STATUS_DEVICE_CONFIGURATION_ERROR));
    } else if(T->Type!=CmResourceTypeDevicePrivate)
      return (NTSTATUS)T70_TRACE_RESULT(UsbLifecycleResult(TRUE,UsbPrepareResourceType,I,STATUS_DEVICE_CONFIGURATION_ERROR));
  }
  const ULONG UrsRequired=UsbUrsMac|UsbUrsPhy;
  if(!TranslatedInterrupt || (D->UrsHost?(UrsMemory&UrsRequired)!=UrsRequired:Mem<2))
    return (NTSTATUS)T70_TRACE_RESULT(UsbLifecycleResult(TRUE,UsbPrepareRequired,D->UrsHost?UrsMemory:Mem,STATUS_DEVICE_CONFIGURATION_ERROR));
  // A lone TCPC uses the BAT0 interface from the Type-C worker only.
  // Firmware with the complete older resource set still owns its own pins.
  TcEnabled=(BOOLEAN)(I2cCount==2 && GpioCount==2);
  if(!TcEnabled && (I2cCount>1 || GpioCount)) return (NTSTATUS)T70_TRACE_RESULT(UsbLifecycleResult(TRUE,UsbPrepareTypecResource,(I2cCount<<8)|GpioCount,STATUS_DEVICE_CONFIGURATION_ERROR));
  if(I2cCount==1) TcEnabled=TRUE;
  if(TcEnabled) {
    NTSTATUS TcStatus=UsbTcBind(D,(BOOLEAN)(I2cCount==1));
    if(TcStatus!=STATUS_SUCCESS)
      return (NTSTATUS)T70_TRACE_RESULT(UsbLifecycleResult(TRUE,UsbPrepareTypecBind,(ULONG)TcStatus,STATUS_DEVICE_CONFIGURATION_ERROR));
  }
  if(D->UrsHost) {
    Status=UsbHostQueryPeer(D);
    if(!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(UsbLifecycleResult(TRUE,UsbPreparePeer,0,Status));
    Status=STATUS_INSUFFICIENT_RESOURCES;
  }
  A.QuadPart=USB_BASE;D->Registers=MmMapIoSpaceEx(A,USB_BYTES,PAGE_READWRITE|PAGE_NOCACHE);
  if(!D->Registers) {
    if(!D->UrsHost) return (NTSTATUS)T70_TRACE_RESULT(UsbLifecycleResult(TRUE,Step,0,STATUS_INSUFFICIENT_RESOURCES));
    goto Failed;
  }
  if(!D->UrsHost) {
    Step=UsbPrepareMapHandoff;
    A.QuadPart=USB_HANDOFF;
    D->Handoff=MmMapIoSpaceEx(A,USB_HANDOFF_BYTES,PAGE_READONLY|PAGE_NOCACHE);
    if(!D->Handoff) goto Failed;
  }
  if(PhyBytes) {
    Step=UsbPrepareMapPhy;
    A.QuadPart=MTK_MUSB_PLATFORM_PHY_BASE;
    D->PhyBytes=PhyBytes;
    D->Phy=MmMapIoSpaceEx(A,PhyBytes,PAGE_NOCACHE|
        (UsbPhyTuningOwned(D)?PAGE_READWRITE:PAGE_READONLY));
    if(!D->Phy) goto Failed;
  }
  WDF_INTERRUPT_CONFIG_INIT(&InterruptConfig,UsbPortIsr,UsbPortDpc);
  InterruptConfig.InterruptRaw=RawInterrupt;
  InterruptConfig.InterruptTranslated=TranslatedInterrupt;
  InterruptConfig.EvtInterruptDisable=UsbPortInterruptDisable;
  Step=UsbPrepareInterruptCreate;
  Status=WdfInterruptCreate(Device,&InterruptConfig,WDF_NO_OBJECT_ATTRIBUTES,&D->Interrupt);
  if(!NT_SUCCESS(Status)) goto Failed;
  if(TcEnabled) RtlCopyMemory(D->TcConnections,Connections,sizeof(Connections));
  if(I2cCount==1) {
    D->TcpcConnection=Connections[USB_TC_TCPC];
    D->Charger.Supply.Set=UsbChargerSet;
    D->Tc.Supply=&D->Charger.Supply;
  }
  D->TcEnabled=TcEnabled;
  D->Prepared=TRUE;
  return (NTSTATUS)T70_TRACE_RESULT(UsbLifecycleResult(TRUE,UsbPrepareReady,(I2cCount<<8)|GpioCount,STATUS_SUCCESS));
Failed:
  UsbUnmap(D);
  return (NTSTATUS)T70_TRACE_RESULT(UsbLifecycleResult(TRUE,Step,0,Status));
}
static NTSTATUS UsbD0Failed(USB_CONTROLLER *D,NTSTATUS Status) {
  ULONG At=D->StageValue;
  UsbDiag(L"D0FailedAt",At);
  UsbRecord(L"D0Failures",&D->D0Failures,L"D0Failed",(ULONG)Status);
  UsbRecordUcxFailed(D,1);
  UsbStage(D,UsbStageFailed,At>>24);
  WdfSpinLockAcquire(D->EndpointLock);
  D->Stopping=1;D->Online=0;D->SessionRestart=FALSE;
  if(!D->ColdStartPending&&!D->ColdStartOwned&&!D->ColdPhyBound&&!D->ColdHost.Signature)
    D->ResumeClock=0;
  D->WaitingForVbus=FALSE;D->ColdResumeRequested=FALSE;D->HostAbsent=FALSE;
  if(!D->ColdStartPending&&!D->ColdStartOwned&&!D->ColdPhyBound&&!D->ColdHost.Signature) {
    D->ColdStartPending=FALSE;D->ColdStartOwned=FALSE;
  }
  UsbUpdatePortInterruptLocked(D,FALSE);
  WdfSpinLockRelease(D->EndpointLock);
  UcxControllerSetFailed(D->Ucx);return Status;
}
/* Readable without a debugger or input device:
 * reg query HKLM\SYSTEM\CurrentControlSet\Services\MtkUsb\Parameters\Diag */
static void UsbDiag(PCWSTR Name,ULONG Value) {
#ifdef MTK_USB_CONNECTOR_DRIVER
  static const WCHAR Parameters[]=L"MtkUsbConnector\\Parameters",Diag[]=L"MtkUsbConnector\\Parameters\\Diag";
#else
  static const WCHAR Parameters[]=L"MtkUsb\\Parameters",Diag[]=L"MtkUsb\\Parameters\\Diag";
#endif
  if(KeGetCurrentIrql()!=PASSIVE_LEVEL) return;
  /* RtlWriteRegistryValue handles an existing path directly. Only build the
   * intermediate keys on a missing path, including after a driver reinstall. */
  NTSTATUS Status=RtlWriteRegistryValue(RTL_REGISTRY_SERVICES,Diag,Name,REG_DWORD,&Value,sizeof(Value));
  if(Status!=STATUS_OBJECT_PATH_NOT_FOUND && Status!=STATUS_OBJECT_NAME_NOT_FOUND) return;
  if(!NT_SUCCESS(RtlCreateRegistryKey(RTL_REGISTRY_SERVICES,(PWSTR)Parameters)) ||
     !NT_SUCCESS(RtlCreateRegistryKey(RTL_REGISTRY_SERVICES,(PWSTR)Diag))) return;
  (void)RtlWriteRegistryValue(RTL_REGISTRY_SERVICES,Diag,Name,REG_DWORD,&Value,sizeof(Value));
}
static HANDLE UsbDiagOpen(ACCESS_MASK Access) {
  static const WCHAR Name[]=
#ifdef MTK_USB_CONNECTOR_DRIVER
      L"\\Registry\\Machine\\System\\CurrentControlSet\\Services\\MtkUsbConnector\\Parameters\\Diag";
#else
      L"\\Registry\\Machine\\System\\CurrentControlSet\\Services\\MtkUsb\\Parameters\\Diag";
#endif
  UNICODE_STRING Path;OBJECT_ATTRIBUTES A;HANDLE Key=NULL;
  Path.Buffer=(PWSTR)Name;Path.Length=sizeof(Name)-sizeof(WCHAR);Path.MaximumLength=sizeof(Name);
  InitializeObjectAttributes(&A,&Path,OBJ_CASE_INSENSITIVE|OBJ_KERNEL_HANDLE,NULL,NULL);
  return NT_SUCCESS(ZwOpenKey(&Key,Access,&A))?Key:NULL;
}
static BOOLEAN UsbDiagRead(HANDLE Key,PCWSTR Name,ULONG *Value) {
  union {KEY_VALUE_PARTIAL_INFORMATION Info;UCHAR Bytes[sizeof(KEY_VALUE_PARTIAL_INFORMATION)+sizeof(ULONG)];} V;
  UNICODE_STRING String;ULONG Length=0;
  RtlInitUnicodeString(&String,Name);
  if(!NT_SUCCESS(ZwQueryValueKey(Key,&String,KeyValuePartialInformation,&V,sizeof(V),&Length)) ||
      V.Info.Type!=REG_DWORD || V.Info.DataLength!=sizeof(ULONG)) return FALSE;
  RtlCopyMemory(Value,V.Info.Data,sizeof(ULONG));
  return TRUE;
}
/* RegFlushKey blocks writers across the SYSTEM hive, including other PnP
 * devices. Publish stages immediately and let the registry lazy writer
 * persist them along with the other diagnostics. */
static void UsbStage(USB_CONTROLLER *D,USB_STAGE Stage,ULONG Detail) {
  ULONG Value=((ULONG)Stage<<24)|(Detail&0xffffffU);
  if(Value==D->StageValue) return;
  D->StageValue=Value;
  UsbDiag(L"Stage",Value);
}
/* Per-start records: the previous start's values move to Prev<name> (and the
 * stage before that to OlderStage/OlderTcStage); this start's begin at 0. */
static const PCWSTR UsbDiagRecords[][2]={
  {L"Stage",L"PrevStage"},{L"TcStage",L"PrevTcStage"},
  {L"MtkUsbPrepareStage",L"MtkUsbPrevPrepareStage"},
  {L"MtkUsbPrepareDetail",L"MtkUsbPrevPrepareDetail"},
  {L"MtkUsbPrepareStatus",L"MtkUsbPrevPrepareStatus"},
  {L"MtkUsbReleaseStage",L"MtkUsbPrevReleaseStage"},
  {L"MtkUsbReleaseDetail",L"MtkUsbPrevReleaseDetail"},
  {L"MtkUsbReleaseStatus",L"MtkUsbPrevReleaseStatus"},
  {L"MtkUsbResumeStage",L"MtkUsbPrevResumeStage"},
  {L"MtkUsbResumeStatus",L"MtkUsbPrevResumeStatus"},
  {L"D0Failures",L"PrevD0Failures"},{L"D0Failed",L"PrevD0Failed"},{L"D0FailedAt",L"PrevD0FailedAt"},
  {L"UcxFailed",L"PrevUcxFailed"},{L"VbusWaits",L"PrevVbusWaits"},{L"VbusWait",L"PrevVbusWait"},
  {L"VbusLost",L"PrevVbusLost"},{L"VbusLostAt",L"PrevVbusLostAt"},
  {L"RouteHalts",L"PrevRouteHalts"},{L"RouteHalt",L"PrevRouteHalt"},
  {L"RestoreFailures",L"PrevRestoreFailures"},{L"RestoreFailed",L"PrevRestoreFailed"},
  {L"IsrClaims",L"PrevIsrClaims"},{L"IsrUnclaimed",L"PrevIsrUnclaimed"},
  {L"IsrForeign",L"PrevIsrForeign"},{L"IsrSpurious",L"PrevIsrSpurious"},
  {L"IsrMaskFailures",L"PrevIsrMaskFailures"},{L"IsrQuiesces",L"PrevIsrQuiesces"},
  {L"IsrLastStatus",L"PrevIsrLastStatus"},{L"IsrLastMask",L"PrevIsrLastMask"},
  {L"DpcRuns",L"PrevDpcRuns"},{L"DpcBudgetYields",L"PrevDpcBudgetYields"},
  {L"DpcMaxUs",L"PrevDpcMaxUs"},{L"TcPowerUps",L"PrevTcPowerUps"}
};
static void UsbDiagBegin(USB_CONTROLLER *D) {
  HANDLE Key;ULONG I,Value,Starts=0;
  if(KeGetCurrentIrql()!=PASSIVE_LEVEL) return;
  Key=UsbDiagOpen(KEY_QUERY_VALUE);
  if(Key) {
    if(UsbDiagRead(Key,L"PrevStage",&Value)) UsbDiag(L"OlderStage",Value);
    if(UsbDiagRead(Key,L"PrevTcStage",&Value)) UsbDiag(L"OlderTcStage",Value);
    for(I=0;I<ARRAYSIZE(UsbDiagRecords);I++) {
      Value=0;
      (void)UsbDiagRead(Key,UsbDiagRecords[I][0],&Value);
      UsbDiag(UsbDiagRecords[I][1],Value);
    }
    (void)UsbDiagRead(Key,L"Starts",&Starts);
    ZwClose(Key);
  }
  for(I=0;I<ARRAYSIZE(UsbDiagRecords);I++) UsbDiag(UsbDiagRecords[I][0],0);
  UsbDiag(L"Starts",Starts+1U);
  D->StageValue=0;
  UsbStage(D,UsbStageAdd,0);
}
/* Publish changed interrupt counters at most once a second. */
static void UsbDiagIsr(USB_CONTROLLER *D,ULONGLONG Now) {
  static const PCWSTR Names[11]={L"IsrClaims",L"IsrUnclaimed",L"IsrForeign",L"IsrSpurious",
      L"IsrMaskFailures",L"IsrQuiesces",L"IsrLastStatus",L"IsrLastMask",
      L"DpcRuns",L"DpcBudgetYields",L"DpcMaxUs"};
  ULONG Values[ARRAYSIZE(Names)],I;BOOLEAN Changed=FALSE;
  if(Now-D->IsrDiagAt<USB_ISR_DIAG_GAP_US && D->IsrDiagAt) return;
  if(D->IsrSpurious==D->IsrDiag[3] && D->IsrMaskFailures==D->IsrDiag[4] &&
     D->IsrQuiesces==D->IsrDiag[5]) return;
  Values[0]=D->IsrClaims;Values[1]=D->IsrUnclaimed;Values[2]=D->IsrForeign;
  Values[3]=D->IsrSpurious;Values[4]=D->IsrMaskFailures;Values[5]=D->IsrQuiesces;
  Values[6]=D->IsrLastStatus;Values[7]=D->IsrLastMask;
  Values[8]=D->DpcRuns;Values[9]=D->DpcBudgetYields;Values[10]=D->DpcMaxUs;
  for(I=0;I<ARRAYSIZE(Values);I++) {
    if(Values[I]==D->IsrDiag[I]) continue;
    Changed=TRUE;
    D->IsrDiag[I]=Values[I];
    UsbDiag(Names[I],Values[I]);
  }
  if(!Changed) return;
  D->IsrDiagAt=Now;
}
/* Event records, with the status they ended in. */
static void UsbRecord(PCWSTR CountName,ULONG *Count,PCWSTR Name,ULONG Value) {
  UsbDiag(CountName,++*Count);
  UsbDiag(Name,Value);
}
/* Where: 1 cold resume start, 2 cold resume advance, 3 controller reset,
 * 4 route halt, 5 lost session, 6 session restart, 7 resume, 8 D0 exit,
 * 9 D0 entry without a host
 * (Platforms/Teclast/t70proPkg/Tools/decode-usb-diag.py names them). */
static MUSB_STATUS UsbMarkVbusLost(USB_CONTROLLER *D,ULONG Where) {
  MUSB_STATUS Status=MusbHostMarkVbusLost(&D->Core);
  UsbRecord(L"VbusLost",&D->VbusLosses,L"VbusLostAt",(Where<<24)|((ULONG)Status&0xffffffU));
  return Status;
}
static void UsbRecordUcxFailed(USB_CONTROLLER *D,ULONG Where) {
  UsbRecord(L"UcxFailed",&D->UcxFailures,L"UcxFailedAt",(Where<<24)|(D->StageValue>>24));
}
static NTSTATUS UsbFirstD0(USB_CONTROLLER *D) {
  MUSB_HOST_CONFIG C={0};MUSB_HOST_IO Io={0};
  MTK_MUSB_PLATFORM_IO Platform=UsbPlatformIo(D);
  MTK_MUSB_PLATFORM_STATUS Taken;
  USB_HANDOFF_STATE Handoff;MUSB_STATUS Core;ULONG Clock=0;
  UCHAR Devctl,Cc=0;
  USHORT OldChange=0;
  if(D->UrsHost) {
    USB_SOURCE_STATE Source=UsbReadPortSource(D,TRUE,&Cc,NULL);
    if(D->HostRevoked) return STATUS_DEVICE_NOT_READY;
    if(Source!=UsbSourceReady) return STATUS_RETRY;
    if(!UsbPhyHostSignalsSafe(D)) return STATUS_DEVICE_NOT_READY;
    // The parent selected the route and PHY. This child starts the host MAC
    // with no firmware port snapshot, since the old session has ended.
    OldChange=D->Core.PortChangeStatus&MUSB_PORT_CHANGE_CONNECTION;
    Handoff=(USB_HANDOFF_STATE){
      D->PowerPath==USB_HANDOFF_PATH_ID_LOW_HUB_POWER?
          MUSB_READY_ID_LOW_REQUIRED:MUSB_READY_REQUIRED,
      D->PowerPath,MUSB_PORT_POWER,0};
  } else if(!UsbValidHandoff(D,&Handoff)) {
    /* Without the boot record, verify clocks through ACPI before MMIO. */
    UsbDiag(L"Record",READ_REGISTER_ULONG(D->Handoff));
    Clock=UsbClockIdentity(D);
    if(!Clock) {UsbDiag(L"Step",1);return STATUS_DEVICE_NOT_READY;}
    Handoff=(USB_HANDOFF_STATE){MUSB_READY_REQUIRED,USB_HANDOFF_PATH_TYPEC_SOURCE,MUSB_PORT_POWER,0};
  } else UsbDiag(L"Record",1);
  D->PowerPath=Handoff.PowerPath;
  if(D->WorkerThread && D->Stopping) return STATUS_CANCELLED;

  UsbStage(D,UsbStageTakeOver,(Clock?0U:0x100U)|(Handoff.PowerPath&0xffU));
  Taken=MtkMusbPlatformTakeOverHost(&Platform);
  Devctl=READ_REGISTER_UCHAR(D->Registers+USB_DEVCTL_REGISTER);
  UsbDiag(L"TakeOver",(ULONG)Taken);UsbDiag(L"Devctl",Devctl);
  UsbDiag(L"Power",READ_REGISTER_UCHAR(D->Registers+USB_REG_POWER));
  if(D->Phy) UsbDiag(L"PhyDtm1",READ_REGISTER_ULONG((PULONG)(D->Phy+MTK_MUSB_PLATFORM_PHY_DTM1)));
  if(Taken!=MtkMusbPlatformSuccess) {UsbDiag(L"Step",2);return STATUS_DEVICE_NOT_READY;}
  if(!UsbHostDevctlReady(D)) {
    // Keep the root hub and retry: the session can come up after D0 entry.
    if(!(Devctl&USB_DEVCTL_SESSION) && UsbLock(D)) {
      Devctl=READ_REGISTER_UCHAR(D->Registers+USB_DEVCTL_REGISTER);
      if(!(Devctl&(USB_DEVCTL_SESSION|USB_DEVCTL_BDEVICE)))
        WRITE_REGISTER_UCHAR(D->Registers+USB_DEVCTL_REGISTER,Devctl|USB_DEVCTL_SESSION);
      UsbUnlock(D);
    }
    UsbDiag(L"Step",3);
    return STATUS_RETRY;
  }
  Io.Context=D;Io.ControllerLength=USB_BYTES;Io.Read8=UsbRead8;Io.Read16=UsbRead16;Io.Read32=UsbRead32;
  Io.Write8=UsbWrite8;Io.Write16=UsbWrite16;Io.Write32=UsbWrite32;Io.NowUs=UsbNow;Io.DelayUs=UsbDelay;
  Io.TryLock=UsbLock;Io.Unlock=UsbUnlock;Io.Cancelled=UsbCancelled;
  C.Revision=1;C.Flags=Handoff.Flags;C.ControllerLength=USB_BYTES;C.PhyLength=MTK_MUSB_PLATFORM_PHY_BYTES;
  C.InterruptVector=USB_GSIV;C.EndpointCount=16;C.PortCount=1;C.FifoProfile=MUSB_HOST_FIFO_PROFILE;
  C.InterruptMask=USB_PORT_IRQ_MASK;
  UsbStage(D,UsbStageCoreStart,Devctl);
  Core=MusbHostInitialize(&D->Core,&Io,&C);
  UsbDiag(L"Initialize",(ULONG)Core);
  // After a wait for the session, only the live port describes the connection.
  if(D->WaitingForVbus) {
    Handoff.PortStatus=MUSB_PORT_POWER;
    Handoff.PortChange=0;
  }
  if(D->UrsHost) {
    // Finish reporting a real disconnect from the previous SESSION before
    // the live port can report a new connection.
    D->Core.PortChangeStatus|=OldChange;
    D->Core.PortPowerLost=OldChange!=0;
    D->TypecCc=Cc;
  } else if(Core==MusbOk) {
    Core=MusbHostAdoptPortState(&D->Core,Handoff.PortStatus,Handoff.PortChange);
  }
  if(Core==MusbOk) Core=MusbHostSetState(&D->Core,MUSB_HOST_STATE_OPERATIONAL);
  UsbDiag(L"Core",(ULONG)Core);UsbDiag(L"Port",D->Core.PortStatus);
  if(Core!=MusbOk) {
    D->Core.Initialized=0;
    UsbDiag(L"Step",4);
    return Core==MusbNotReady?STATUS_RETRY:STATUS_DEVICE_NOT_READY;
  }
  D->SessionRetries=USB_SESSION_RETRIES;
  UsbDiag(L"Step",0x100);
  UsbStage(D,UsbStageAdopted,D->Core.PortStatus);
  return STATUS_SUCCESS;
}
static BOOLEAN UsbRestoreResumeClock(USB_CONTROLLER *D,ULONG Expected) {
  ACPI_EVAL_INPUT_BUFFER_SIMPLE_INTEGER In={0};
  ULONG Live;
  if(!NT_SUCCESS(UsbAcpiInteger(D,"MCLK",&Live))) return FALSE;
  if(Live) return Live==Expected;

  // MGON verifies the saved parent/selector and restores the dedicated USB
  // clock path. It can program a blank USBPLL only while isolated and gated.
  In.Signature=ACPI_EVAL_INPUT_BUFFER_SIMPLE_INTEGER_SIGNATURE;
  RtlCopyMemory(In.MethodName,"MGON",4);
  In.IntegerArgument=Expected;
  return NT_SUCCESS(UsbEvaluateAcpiInteger(D,&In,sizeof(In),&Live)) &&
      Live==Expected && UsbClockIdentity(D)==Expected;
}

/* 0, or the step that refused: 1 signals, 2 FIFO, 3 idle interrupts,
 * 4 registers, 5 FIFO restore, 6 port and state. */
static ULONG UsbRestoreHostSteps(USB_CONTROLLER *D,UCHAR PowerMode,
                                 const USB_PHY_TUNING *Tuning) {
  MTK_MUSB_PLATFORM_IO Platform=UsbPlatformIo(D);
  MTK_MUSB_PLATFORM_STATUS Fifo;
  USHORT Status,Change;
  if(!UsbResumeSignalsReady(D)) return 1;
  if(D->IsoFifoMask) {
    UsbReleasePipes(D,TRUE);
    if(D->IsoFifoMask) return 2;
  }

  /* PIO completion flags can remain after draining software requests.
   * Retire them only while endpoints/DMA are idle. Keep the common USB
   * connect/disconnect bits for the normal root-port polling path. */
  Fifo=MtkMusbPlatformVerifyHostFifo(&Platform);
  if(Fifo!=MtkMusbPlatformSuccess && Fifo!=MtkMusbPlatformProfileMismatch)
    return 2;
  if(!UsbResumeSignalsReady(D) ||
      MtkMusbPlatformAcknowledgeIdleInterrupts(&Platform)!=MtkMusbPlatformSuccess)
    return 3;
  if(!UsbRestoreRetainedRegisters(D,PowerMode,Tuning)) return 4;
  if(Fifo==MtkMusbPlatformProfileMismatch &&
      (!UsbRetainedHostReady(D) ||
       MtkMusbPlatformRestoreRetainedHostFifo(&Platform)!=MtkMusbPlatformSuccess))
    return 5;
  if(!UsbRetainedHostReady(D) ||
      MusbHostGetPortStatus(&D->Core,0,&Status,&Change)!=MusbOk ||
      MusbHostSetState(&D->Core,MUSB_HOST_STATE_OPERATIONAL)!=MusbOk)
    return 6;
  return 0;
}
static NTSTATUS UsbRestoreHostD0(USB_CONTROLLER *D,UCHAR PowerMode,
                                 const USB_PHY_TUNING *Tuning) {
  ULONG Step=UsbRestoreHostSteps(D,PowerMode,Tuning);
  if(!Step) return STATUS_SUCCESS;
  // RestoreFailed: step << 24 | DEVCTL << 8 | POWER.
  UsbRecord(L"RestoreFailures",&D->RestoreFailures,L"RestoreFailed",(Step<<24)|
      ((ULONG)READ_REGISTER_UCHAR(D->Registers+USB_DEVCTL_REGISTER)<<8)|
      READ_REGISTER_UCHAR(D->Registers+USB_REG_POWER));
  return STATUS_DEVICE_NOT_READY;
}
static NTSTATUS
UsbColdPlatformStatusToNt(MTK_MUSB_PLATFORM_STATUS Status)
{
  switch(Status) {
    case MtkMusbPlatformSuccess: return STATUS_SUCCESS;
    case MtkMusbPlatformInvalid: return STATUS_INVALID_PARAMETER;
    case MtkMusbPlatformUnsupported: return STATUS_NOT_SUPPORTED;
    case MtkMusbPlatformBusy: return STATUS_DEVICE_BUSY;
    case MtkMusbPlatformTimeout: return STATUS_IO_TIMEOUT;
    case MtkMusbPlatformConflict: return STATUS_ACCESS_DENIED;
    case MtkMusbPlatformQuiescenceFailed: return STATUS_DEVICE_BUSY;
    case MtkMusbPlatformIoError: return STATUS_IO_DEVICE_ERROR;
    default: return STATUS_DEVICE_NOT_READY;
  }
}

static NTSTATUS
UsbBeginColdResume(USB_CONTROLLER *D)
{
  if(!D||!D->Prepared||!D->Core.Initialized||
      D->Core.State!=MUSB_HOST_STATE_HALTED||!D->ResumeTuningValid||
      !D->ResumeClock||!D->Phy||!UsbPhyTuningOwned(D))
    return STATUS_DEVICE_NOT_READY;
  if(D->ColdStartPending||D->ColdStartOwned||D->ColdPhyBound)
    return STATUS_DEVICE_BUSY;
  if(D->PowerPath!=USB_HANDOFF_PATH_TYPEC_SOURCE&&
      D->PowerPath!=USB_HANDOFF_PATH_TYPEC_ONLY&&
      D->PowerPath!=USB_HANDOFF_PATH_ID_LOW_HUB_POWER&&
      D->PowerPath!=USB_HANDOFF_PATH_LEGACY)
    return STATUS_NOT_SUPPORTED;
  if(!UsbRestoreResumeClock(D,D->ResumeClock))
    return STATUS_DEVICE_NOT_READY;

  ++D->ColdGeneration;
  if(!D->ColdGeneration) ++D->ColdGeneration;
  D->ColdOwnerToken=((ULONGLONG)(ULONG_PTR)D ^
      ((ULONGLONG)D->ColdGeneration<<32) ^ 0x4d555342434f4c44ULL);
  if(!D->ColdOwnerToken) D->ColdOwnerToken=1U;
  D->ColdRoleToken=0U;
  D->ColdIdLowToken=0U;
  D->ColdTypecCc=0U;
  D->ColdSampleSequence=0U;
  D->ColdPhyMode=MTK_MUSB_PLATFORM_PHY_USB_MODE_UNKNOWN;
  RtlZeroMemory(&D->ColdHost,sizeof(D->ColdHost));
  RtlZeroMemory(&D->ColdPhySession,sizeof(D->ColdPhySession));
  if(UsbMarkVbusLost(D,1)!=MusbOk)
    return STATUS_DEVICE_NOT_READY;

  WdfSpinLockAcquire(D->EndpointLock);
  D->ColdStartOwned=TRUE;
  D->ColdStartPending=TRUE;
  D->WaitingForVbus=TRUE;
  WdfSpinLockRelease(D->EndpointLock);
  D->NextVbusProbe=UsbNow(NULL);
  return STATUS_SUCCESS;
}

static NTSTATUS
UsbStopColdResume(USB_CONTROLLER *D)
{
  MTK_MUSB_PLATFORM_COLD_HOST_CALLBACKS Callbacks;
  MTK_MUSB_PLATFORM_IO Io;
  MTK_MUSB_PLATFORM_STATUS Ms;
  NTSTATUS Status;
  if(!D) return STATUS_INVALID_PARAMETER;
  if(D->ColdHost.Signature) {
    if(!UsbRestoreResumeClock(D,D->ResumeClock)) return STATUS_DEVICE_NOT_READY;
    Io=UsbPlatformIo(D);
    Callbacks=UsbColdCallbacks(D);
    Ms=MtkMusbPlatformStopColdHost(&Io,&Callbacks,&D->ColdHost);
    if(Ms!=MtkMusbPlatformSuccess) return UsbColdPlatformStatusToNt(Ms);
  }
  Status=UsbColdPhyRelease(D);
  if(!NT_SUCCESS(Status)) return Status;
  RtlZeroMemory(&D->ColdHost,sizeof(D->ColdHost));
  RtlZeroMemory(&D->ColdPhySession,sizeof(D->ColdPhySession));
  D->ColdStartPending=FALSE;
  D->ColdStartOwned=FALSE;
  D->ColdResumeRequested=FALSE;
  D->ColdRoleToken=0U;
  D->ColdIdLowToken=0U;
  D->ColdOwnerToken=0U;
  D->ColdTypecCc=0U;
  D->ColdSampleSequence=0U;
  return STATUS_SUCCESS;
}

static void
UsbColdResumeFailed(USB_CONTROLLER *D,NTSTATUS Failure)
{
  NTSTATUS Cleanup;
  Cleanup=UsbStopColdResume(D);
  if(!NT_SUCCESS(Cleanup)) {
    D->ColdStartPending=TRUE;
    D->NextVbusProbe=UsbNow(NULL)+MTK_MUSB_PLATFORM_COLD_POLL_US;
    return;
  }
  UsbD0Failed(D,Failure);
}

static void
UsbAdvanceColdResume(USB_CONTROLLER *D)
{
  MTK_MUSB_PLATFORM_IO Io;
  MTK_MUSB_PLATFORM_COLD_HOST_CALLBACKS Callbacks;
  MTK_MUSB_PLATFORM_STATUS Ms;
  NTSTATUS Status;
  USB_PHY_TUNING Tuning;
  if(!D||!D->ColdStartPending||D->Stopping) return;

  if(!D->ColdPhyBound) {
    Status=UsbColdPhyPrepare(D);
    if(!NT_SUCCESS(Status)) {
      UsbColdResumeFailed(D,Status);
      return;
    }
  }
  if(!MtkUsbPhyCoreIsPowered(&D->ColdPhy)) {
    UsbColdResumeFailed(D,STATUS_DEVICE_NOT_READY);
    return;
  }
  Io=UsbPlatformIo(D);
  Callbacks=UsbColdCallbacks(D);
  Ms=MtkMusbPlatformAdvanceColdHost(&Io,&Callbacks,&D->ColdHost);
  if(Ms==MtkMusbPlatformPending) {
    D->NextVbusProbe=UsbNow(NULL)+MTK_MUSB_PLATFORM_COLD_POLL_US;
    return;
  }
  if(Ms!=MtkMusbPlatformSuccess) {
    UsbColdResumeFailed(D,UsbColdPlatformStatusToNt(Ms));
    return;
  }

  if((!D->Core.PortPowerLost&&UsbMarkVbusLost(D,2)!=MusbOk)||
      UsbRestoreHostD0(D,D->ResumePowerMode,&D->ResumeTuning)!=STATUS_SUCCESS) {
    UsbColdResumeFailed(D,STATUS_DEVICE_NOT_READY);
    return;
  }
  if(UsbCapturePhyTuning(D,&Tuning)) {
    D->ResumeTuning=Tuning;
    D->ResumeTuningValid=TRUE;
  }
  D->TypecCc=D->ColdTypecCc;
  WdfSpinLockAcquire(D->EndpointLock);
  D->ColdStartPending=FALSE;
  D->WaitingForVbus=FALSE;
  WdfSpinLockRelease(D->EndpointLock);
  D->NextVbusProbe=UsbNow(NULL)+USB_TYPEC_POLL_US;
}

static BOOLEAN UsbCaptureHostRegisters(USB_CONTROLLER *D,USB_PHY_TUNING *Tuning,UCHAR *Power) {
  if((D->Stopping && D->WorkerThread) || !UsbRetainedSignalsReady(D) ||
      (UsbPhyTuningOwned(D) && !UsbCapturePhyTuning(D,Tuning)) ||
      !UsbReadRetainedPower(D,Power)) return FALSE;
  *Power&=USB_POWER_MODE_MASK;
  return TRUE;
}

static ULONG UsbCaptureRetainedHost(USB_CONTROLLER *D, USB_PHY_TUNING *Tuning, UCHAR *Power) {
  ULONG Clock=UsbClockIdentity(D);
  return Clock && UsbCaptureHostRegisters(D,Tuning,Power)?Clock:0;
}

static BOOLEAN UsbResetMayProceed(USB_CONTROLLER *D) {
  BOOLEAN Ready;
  WdfSpinLockAcquire(D->EndpointLock);
  Ready=!D->LeavingD0 && !D->HostRevoked;
  WdfSpinLockRelease(D->EndpointLock);
  return Ready;
}

static void UsbToggleSession(USB_CONTROLLER *D);
/* A controller reset may find the A-device session ended (VBUS error) and is
 * then the place to re-arm it, as stock musb_session_restart does. */
static BOOLEAN UsbResetRestoresSession(USB_CONTROLLER *D) {
  ULONG Waited;
  if(UsbHostDevctlReady(D)) return TRUE;
  if(READ_REGISTER_UCHAR(D->Registers+USB_DEVCTL_REGISTER)&USB_DEVCTL_BDEVICE) return FALSE;
  UsbToggleSession(D);
  for(Waited=0;Waited<USB_SESSION_SETTLE_US && UsbResetMayProceed(D);Waited+=1000U) {
    if(UsbHostDevctlReady(D)) return TRUE;
    UsbDelay(D,1000);
  }
  return UsbHostDevctlReady(D);
}

static BOOLEAN UsbResetRetainedHost(USB_CONTROLLER *D) {
  MTK_MUSB_PLATFORM_IO Platform=UsbPlatformIo(D);
  USHORT Status,Change;
  BOOLEAN Masked;

  if(!D->Prepared || !D->Registers || !D->InterruptReady ||
      (D->WaitingForVbus && !D->SessionRestart) || !D->Core.Initialized ||
      (D->Core.State!=MUSB_HOST_STATE_OPERATIONAL && !D->SessionRestart) ||
      !UsbResetMayProceed(D))
    return FALSE;

  WdfSpinLockAcquire(D->EndpointLock);
  Masked=!D->LeavingD0 && WdfInterruptSynchronize(D->Interrupt,UsbMaskResetInterrupt,D);
  WdfSpinLockRelease(D->EndpointLock);
  /* Stop what the failed transfers left behind, repeat the stock controller
   * reset, then install the host FIFO layout again. Session, VBUS and PHY are
   * kept; the hub driver sees a new connection and enumerates it. */
  if(!Masked || MusbHostSetState(&D->Core,MUSB_HOST_STATE_HALTED)!=MusbOk ||
      !UsbResetRestoresSession(D) ||
      MtkMusbPlatformTakeOverHost(&Platform)!=MtkMusbPlatformSuccess ||
      !UsbResetMayProceed(D) ||
      MtkMusbPlatformResetRetainedHost(&Platform)!=MtkMusbPlatformSuccess)
    return FALSE;

  // The stock virtual hub allows the controller to settle for 3 ms.
  UsbDelay(D,3000);
  return UsbResetMayProceed(D) &&
      MtkMusbPlatformTakeOverHost(&Platform)==MtkMusbPlatformSuccess &&
      UsbResetMayProceed(D) && UsbHostDevctlReady(D) &&
      UsbMarkVbusLost(D,3)==MusbOk &&
      MusbHostGetPortStatus(&D->Core,0,&Status,&Change)==MusbOk &&
      MusbHostSetState(&D->Core,MUSB_HOST_STATE_OPERATIONAL)==MusbOk;
}

/* The controller no longer holds what was programmed for the devices: UCX
 * enumerates them again, and the old endpoint queues stay stopped until
 * then. EndpointLock is held. */
static void UsbForgetDevicesLocked(USB_CONTROLLER *D) {
  for(PLIST_ENTRY Link=D->Endpoints.Flink;Link!=&D->Endpoints;Link=Link->Flink) {
    USB_ENDPOINT *E=CONTAINING_RECORD(Link,USB_ENDPOINT,Link);
    E->Device->Address=0;
    E->Device->Enabled=FALSE;
    E->Stopped=TRUE;
    E->Toggle=0;
    E->PipeEpoch++;
  }
  D->LastPortChange=0;
}

static void UsbControllerReset(UCXCONTROLLER C) {
  USB_CONTROLLER *D=UsbObject(C)->Controller;
  UCX_CONTROLLER_RESET_COMPLETE_INFO Info;
  BOOLEAN Started,Recovered=FALSE;

  WdfSpinLockAcquire(D->EndpointLock);
  Started=D->Online && !D->Stopping && !D->LeavingD0 && !UsbOnRequestThreadLocked(D);
  D->Stopping=1;
  D->Online=0;
  if(!D->ColdStartPending&&!D->ColdStartOwned&&!D->ColdPhyBound&&!D->ColdHost.Signature)
    D->ResumeClock=0;
  if(Started) {
    D->ResetThread=PsGetCurrentThread();
    KeClearEvent(&D->ResetDrained);
    UsbUpdatePortInterruptLocked(D,FALSE);
  }
  WdfSpinLockRelease(D->EndpointLock);

  if(Started && UsbQuiesce(D,TRUE,NULL)==STATUS_SUCCESS && UsbResetRetainedHost(D)) {
    WdfSpinLockAcquire(D->EndpointLock);
    UsbForgetDevicesLocked(D);
    WdfSpinLockRelease(D->EndpointLock);
    WdfIoQueueStart(D->Management);
    WdfIoQueueStart(D->RootInterrupt);
    Recovered=TRUE;
  }
  WdfSpinLockAcquire(D->EndpointLock);
  Recovered=Recovered && !D->LeavingD0 && !D->HostRevoked;
  if(Recovered) {
    D->Stopping=0;
    if(D->HostRevoked) {D->Stopping=1;Recovered=FALSE;}
  }
  if(Recovered) {
    D->Online=1;
    WdfTimerStart(D->Timer,WDF_REL_TIMEOUT_IN_MS(1));
    D->WaitingForVbus=FALSE;D->SessionRestart=FALSE;D->SessionOvercurrent=FALSE;
    D->SessionRetries=USB_SESSION_RETRIES;
  } else {
    D->WaitingForVbus=FALSE;
  }
  if(Started) {
    D->ResetThread=NULL;
    KeSetEvent(&D->ResetDrained,IO_NO_INCREMENT,FALSE);
  }
  WdfSpinLockRelease(D->EndpointLock);

  if(!Recovered) {
    UsbRecordUcxFailed(D,2);
    UcxControllerSetFailed(C);
  }
  UCX_CONTROLLER_RESET_COMPLETE_INFO_INIT(&Info,UcxControllerStateLost,TRUE);
  UcxControllerResetComplete(C,&Info);
}

static void UsbFinishVbusWait(USB_CONTROLLER *D) {
  D->NextVbusProbe=UsbNow(NULL)+USB_TYPEC_POLL_US;
  WdfSpinLockAcquire(D->EndpointLock);
  D->WaitingForVbus=FALSE;
  if(!D->ColdStartPending&&!D->ColdStartOwned&&!D->ColdPhyBound&&!D->ColdHost.Signature)
    D->ResumeClock=0;
  WdfSpinLockRelease(D->EndpointLock);
}
static void UsbWaitForVbus(USB_CONTROLLER *D,USB_VBUS_WAIT Reason) {
  UCHAR Devctl=D->Registers?READ_REGISTER_UCHAR(D->Registers+USB_DEVCTL_REGISTER):0;
  // VbusWait: reason << 24 | DEVCTL << 8 | power path.
  UsbRecord(L"VbusWaits",&D->VbusWaits,L"VbusWait",((ULONG)Reason<<24)|((ULONG)Devctl<<8)|(D->PowerPath&0xffU));
  UsbStage(D,UsbStageVbusWait,((ULONG)Reason<<16)|Devctl);
  D->NextVbusProbe=UsbNow(NULL)+USB_TYPEC_POLL_US;
  WdfSpinLockAcquire(D->EndpointLock);
  D->WaitingForVbus=TRUE;
  WdfSpinLockRelease(D->EndpointLock);
}
static void UsbPollAttachedRoute(USB_CONTROLLER *D, ULONGLONG Now) {
  USB_PHY_TUNING Tuning={0};
  UCHAR Power=0,Cc=0;
  ULONG Clock=0,PreviousPath;
  BOOLEAN Captured;
  USB_SOURCE_STATE Source;
  if(Now<D->NextVbusProbe) return;
  PreviousPath=D->PowerPath;
  Source=UsbReadPortSource(D,FALSE,&Cc,NULL);
  D->NextVbusProbe=UsbNow(NULL)+USB_TYPEC_POLL_US;
  if(D->Stopping) return;
  // Keep the live session while its sideband status is unavailable. The
  // root-port poll still sees physical MUSB disconnect events.
  if(Source==UsbSourceUnknown && UsbHostDevctlReady(D)) return;
  if(Source==UsbSourceReady) {
    if(D->PowerPath==USB_HANDOFF_PATH_ID_LOW_HUB_POWER) {
      D->TypecCc=0;
      return;
    }
    if(PreviousPath==USB_HANDOFF_PATH_ID_LOW_HUB_POWER) {
      D->TypecCc=Cc;
      return;
    }
    if(Cc==D->TypecCc) return;
  }

  // DEVCTL can retain VBUS across a board routing or active CC pin change.
  // Detach the previous port before resuming transactions.
  UsbRecord(L"RouteHalts",&D->RouteHalts,L"RouteHalt",
      ((ULONG)Source<<16)|((PreviousPath&0xffU)<<8)|Cc);
  UsbStage(D,UsbStageRouteHalt,((ULONG)Source<<16)|((PreviousPath&0xffU)<<8)|Cc);
  WdfSpinLockAcquire(D->EndpointLock);
  UsbUpdatePortInterruptLocked(D,FALSE);
  WdfSpinLockRelease(D->EndpointLock);
  UsbReleasePipes(D,TRUE);
  Captured=D->UrsHost?UsbCaptureHostRegisters(D,&Tuning,&Power):
      (Clock=UsbCaptureRetainedHost(D,&Tuning,&Power))!=0;
  if(D->Stopping) return;
  if(!Captured || MusbHostSetState(&D->Core,MUSB_HOST_STATE_HALTED)!=MusbOk ||
      UsbMarkVbusLost(D,4)!=MusbOk) {
    UsbD0Failed(D,STATUS_DEVICE_NOT_READY);
    return;
  }
  D->ResumeClock=Clock;
  D->ResumeTuning=Tuning;
  D->ResumePowerMode=Power;
  UsbWaitForVbus(D,UsbVbusWaitRoute);
}

static BOOLEAN UsbRetainedSessionLost(USB_CONTROLLER *D,UCHAR *Devctl) {
  *Devctl=READ_REGISTER_UCHAR(D->Registers+USB_DEVCTL_REGISTER);
  return (*Devctl&USB_DEVCTL_HOST_SESSION_MASK)==(USB_DEVCTL_HOST_SESSION&~USB_DEVCTL_SESSION) &&
      !(READ_REGISTER_UCHAR(D->Registers+USB_REG_POWER)&(USB_POWER_TRANSIENT_MASK|USB_POWER_SOFTCONN)) &&
      UsbPhyTuningOwned(D) && UsbPhyHostSignalsSafe(D);
}

static BOOLEAN UsbSessionVbusReady(UCHAR Devctl) {
  return (Devctl&USB_DEVCTL_VBUS_VALID)==USB_DEVCTL_VBUS_VALID;
}

static NTSTATUS UsbResumeLostSession(USB_CONTROLLER *D,UCHAR Cc) {
  MTK_MUSB_PLATFORM_IO Platform=UsbPlatformIo(D);
  PUCHAR Address=D->Registers+USB_DEVCTL_REGISTER;
  UCHAR Devctl;

  // Keep the retained PHY role and board power route. Like stock host
  // resume, reassert SESSION, but leave HOSTMODE and VBUS to hardware.
  if(D->Core.State!=MUSB_HOST_STATE_HALTED ||
      (D->WorkerThread && (D->Stopping || !D->WaitingForVbus)) ||
      (D->PowerPath!=USB_HANDOFF_PATH_ID_LOW_HUB_POWER && !Cc) ||
      !UsbRetainedSessionLost(D,&Devctl)) return STATUS_DEVICE_NOT_READY;
  if(!UsbSessionVbusReady(Devctl)) return STATUS_RETRY;
  if(MtkMusbPlatformAcknowledgeIdleInterrupts(&Platform)!=MtkMusbPlatformSuccess ||
      !UsbLock(D)) return STATUS_DEVICE_NOT_READY;
  if((D->WorkerThread && D->Stopping) || !UsbRetainedSessionLost(D,&Devctl)) {
    UsbUnlock(D);
    return STATUS_DEVICE_NOT_READY;
  }
  if(!UsbSessionVbusReady(Devctl)) {
    UsbUnlock(D);
    return STATUS_RETRY;
  }
  WRITE_REGISTER_UCHAR(Address,Devctl|USB_DEVCTL_SESSION);
  UsbUnlock(D);

  // The target may have lost its address when SESSION stopped. Publish
  // removal and make the hub reset it before admitting USB transfers.
  UsbWaitForVbus(D,UsbVbusWaitLostSession);
  if(!(D->WorkerThread && D->Stopping) && UsbResumeSignalsReady(D) &&
      UsbMarkVbusLost(D,5)==MusbOk &&
      UsbRestoreHostD0(D,D->ResumePowerMode,&D->ResumeTuning)==STATUS_SUCCESS) {
    D->TypecCc=Cc;
    UsbFinishVbusWait(D);
    return STATUS_SUCCESS;
  }

  // The recovery path still owns the quiesced controller. Clear only the SESSION
  // bit changed by this attempt, using the current hardware status byte.
  if(UsbLock(D)) {
    Devctl=READ_REGISTER_UCHAR(Address);
    if(Devctl&USB_DEVCTL_SESSION) WRITE_REGISTER_UCHAR(Address,Devctl&~USB_DEVCTL_SESSION);
    UsbUnlock(D);
  }
  return STATUS_DEVICE_NOT_READY;
}

/* Re-arm SESSION as stock musb_session_restart does: drop it if it is set,
 * then set it. The core is halted and the port interrupt released. */
static void UsbToggleSession(USB_CONTROLLER *D) {
  PUCHAR Address=D->Registers+USB_DEVCTL_REGISTER;
  UCHAR Devctl;
  if(!UsbLock(D)) return;
  Devctl=READ_REGISTER_UCHAR(Address);
  if(!(Devctl&USB_DEVCTL_BDEVICE)) {
    if(Devctl&USB_DEVCTL_SESSION) {
      Devctl&=(UCHAR)~USB_DEVCTL_SESSION;
      WRITE_REGISTER_UCHAR(Address,Devctl);
    }
    WRITE_REGISTER_UCHAR(Address,(UCHAR)(Devctl|USB_DEVCTL_SESSION));
  }
  UsbUnlock(D);
}

static void UsbAdvanceSessionRestart(USB_CONTROLLER *D) {
  ULONGLONG Now=UsbNow(NULL);
  if(UsbHostDevctlReady(D)) {
    // After D3, restore retained hardware before allowing new transfers.
    if(D->ResumeClock) {
      NTSTATUS Status=UsbRestoreHostD0(D,D->ResumePowerMode,&D->ResumeTuning);
      if(Status!=STATUS_SUCCESS) {UsbD0Failed(D,Status);return;}
    } else {
      if(D->IsoFifoMask) UsbReleasePipes(D,TRUE);
      if(D->IsoFifoMask || MusbHostSetState(&D->Core,MUSB_HOST_STATE_OPERATIONAL)!=MusbOk) return;
    }
    D->Core.PortStatus&=(USHORT)~MUSB_PORT_OVERCURRENT;
    D->SessionOvercurrent=FALSE;
    WdfSpinLockAcquire(D->EndpointLock);
    D->SessionRestart=FALSE;D->WaitingForVbus=FALSE;D->ResumeClock=0;
    WdfSpinLockRelease(D->EndpointLock);
    return;
  }
  if(Now<D->SessionDeadline) return;
  if(D->SessionRetries) {
    --D->SessionRetries;
  } else if(!D->SessionOvercurrent) {
    // Retries spent: report over-current once, then keep retrying slowly so
    // the port returns when the fault on the shared 5 V is gone.
    D->Core.PortStatus|=MUSB_PORT_OVERCURRENT;
    D->Core.PortChangeStatus|=MUSB_PORT_CHANGE_OVERCURRENT;
    D->SessionOvercurrent=TRUE;
  }
  UsbToggleSession(D);
  D->SessionDeadline=Now+(D->SessionOvercurrent?USB_SESSION_SLOW_US:USB_SESSION_SETTLE_US);
}

/* A VBUS dip on the shared 5 V when a device is plugged in behind the hub, or
 * a VBUS error, ends the A-device session. While the route still supplies
 * the port nothing else brings it back, so restart it the stock way
 * (musb_core.c:800-880, musb_session_restart). */
static BOOLEAN UsbStartSessionRestart(USB_CONTROLLER *D) {
  UCHAR Devctl;
  if(!D->Core.Initialized || D->Core.State!=MUSB_HOST_STATE_OPERATIONAL || D->ColdStartPending)
    return FALSE;
  Devctl=READ_REGISTER_UCHAR(D->Registers+USB_DEVCTL_REGISTER);
  if((Devctl&(USB_DEVCTL_SESSION|USB_DEVCTL_BDEVICE)) ||
      (READ_REGISTER_UCHAR(D->Registers+USB_REG_POWER)&(USB_POWER_TRANSIENT_MASK|USB_POWER_SOFTCONN)))
    return FALSE;
  UsbStage(D,UsbStageSessionRestart,Devctl);
  UsbReleasePipes(D,TRUE);
  WdfSpinLockAcquire(D->EndpointLock);
  UsbUpdatePortInterruptLocked(D,FALSE);
  D->WaitingForVbus=TRUE;D->SessionRestart=TRUE;
  WdfSpinLockRelease(D->EndpointLock);
  if(MusbHostSetState(&D->Core,MUSB_HOST_STATE_HALTED)!=MusbOk ||
      UsbMarkVbusLost(D,6)!=MusbOk) {
    UsbD0Failed(D,STATUS_DEVICE_NOT_READY);
    return TRUE;
  }
  D->SessionDeadline=0;
  UsbAdvanceSessionRestart(D);
  return TRUE;
}

/* The controller is no host any more, the board supplies the port and nothing
 * runs on the controller: a cold host start may begin. A retained resume
 * asks only a board route it already samples; without a host there is
 * nothing else to ask (Discover). */
static BOOLEAN UsbColdStartReady(USB_CONTROLLER *D,BOOLEAN Discover) {
  MTK_MUSB_PLATFORM_IO Platform=UsbPlatformIo(D);
  UCHAR Cc;
  ULONG Sample;
  return !(READ_REGISTER_UCHAR(D->Registers+USB_DEVCTL_REGISTER)&USB_DEVCTL_BDEVICE)&&
      !(READ_REGISTER_UCHAR(D->Registers+USB_REG_POWER)&(USB_POWER_TRANSIENT_MASK|USB_POWER_SOFTCONN))&&
      D->ResumeTuningValid&&(Discover||D->RouteProbe)&&
      UsbReadPortSource(D,TRUE,&Cc,&Sample)==UsbSourceReady&&D->RouteProbe&&
      MtkMusbPlatformCheckQuiescent(&Platform,0U)==MtkMusbPlatformSuccess;
}

static void UsbPollVbus(USB_CONTROLLER *D) {
  ULONGLONG Now;
  ULONG Clock;
  UCHAR Cc=0,Devctl;
  BOOLEAN Probe=D->TypecProbe || D->RouteProbe,SessionLost=FALSE;
  NTSTATUS Status;
  if(D->Stopping) return;
  if(D->SessionRestart) {
    /* A monitored route must still supply the port. The parent's lease is at
     * hand; the board route is an ACPI call, asked at the probe rate. */
    if(Probe && !D->UrsHost) {
      Now=UsbNow(NULL);
      if(Now<D->NextVbusProbe) return;
      D->NextVbusProbe=Now+USB_TYPEC_POLL_US;
    }
    if(!Probe || UsbReadPortSource(D,FALSE,&Cc,NULL)==UsbSourceReady)
      UsbAdvanceSessionRestart(D);
    return;
  }
  if(!Probe && !D->WaitingForVbus) {
    (void)UsbStartSessionRestart(D);
    return;
  }
  Now=UsbNow(NULL);
  if(D->ColdStartPending) {
    if(Now<D->NextVbusProbe) return;
    D->NextVbusProbe=Now+MTK_MUSB_PLATFORM_COLD_POLL_US;
    UsbAdvanceColdResume(D);
    return;
  }
  if(!D->WaitingForVbus) {
    if(D->Core.Initialized && Now>=D->NextVbusProbe) {
      UsbPollAttachedRoute(D,Now);
      if(!D->Stopping && !D->WaitingForVbus && !UsbHostDevctlReady(D) &&
          UsbReadPortSource(D,FALSE,&Cc,NULL)==UsbSourceReady)
        (void)UsbStartSessionRestart(D);
    }
    return;
  }
  if(D->HostAbsent) {
    if(Now<D->NextVbusProbe) return;
    D->NextVbusProbe=Now+USB_TYPEC_POLL_US;
    if(!UsbColdStartReady(D,TRUE) || D->Stopping) return;
    D->HostAbsent=FALSE;
    Status=UsbBeginColdResume(D);
    if(!NT_SUCCESS(Status)) UsbD0Failed(D,Status);
    return;
  }
  if(!D->Core.Initialized) {
    if(Now<D->NextVbusProbe) return;
    D->NextVbusProbe=Now+USB_TYPEC_POLL_US;
    Status=UsbFirstD0(D);
    if(D->Stopping || Status==STATUS_RETRY) return;
    if(Status==STATUS_SUCCESS) UsbFinishVbusWait(D);
    else UsbD0Failed(D,Status);
    return;
  }
  if(!UsbHostDevctlReady(D)) {
    SessionLost=D->RouteProbe && UsbRetainedSessionLost(D,&Devctl);
    if(!SessionLost) {
      if(!UsbRetainedSignalsReady(D)) UsbD0Failed(D,STATUS_DEVICE_NOT_READY);
      return;
    }
    if(!UsbSessionVbusReady(Devctl)) return;
  }
  if(Probe) {
    if(Now<D->NextVbusProbe) return;
    D->NextVbusProbe=Now+USB_TYPEC_POLL_US;
    if(UsbReadPortSource(D,FALSE,&Cc,NULL)!=UsbSourceReady || D->Stopping) return;
  }
  if(!D->UrsHost) {
    Clock=UsbClockIdentity(D);
    if(D->Stopping) return;
    if(!Clock || Clock!=D->ResumeClock) {
      UsbD0Failed(D,STATUS_DEVICE_NOT_READY);
      return;
    }
  }
  if(SessionLost) {
    Status=UsbResumeLostSession(D,Cc);
    if(!D->Stopping && Status!=STATUS_SUCCESS && Status!=STATUS_RETRY) UsbD0Failed(D,Status);
    return;
  }
  if(UsbRestoreHostD0(D,D->ResumePowerMode,&D->ResumeTuning)!=STATUS_SUCCESS) {
    UsbD0Failed(D,STATUS_DEVICE_NOT_READY);
    return;
  }
  D->TypecCc=Cc;
  UsbFinishVbusWait(D);
}

enum {
  UsbResumeNoContext=1,UsbResumeClockFailed,UsbResumeSessionSignals,
  UsbResumeSessionDeferred,UsbResumeSourceOrClock,UsbResumeSessionResult,
  UsbResumeRetainedSignals,UsbResumeColdRequested,UsbResumeWaitVbusFailed,
  UsbResumeWaitingForVbus,UsbResumeRestoreResult
};
static NTSTATUS UsbResumeResult(ULONG Step,NTSTATUS Status) {
  if(KeGetCurrentIrql()==PASSIVE_LEVEL) {
    UsbDiag(L"MtkUsbResumeStage",Step);
    UsbDiag(L"MtkUsbResumeStatus",(ULONG)Status);
    if(!NT_SUCCESS(Status)) DbgPrintEx(DPFLTR_IHVDRIVER_ID,DPFLTR_ERROR_LEVEL,
        "MtkUsb: retained resume step %lu status 0x%08lx\n",Step,(ULONG)Status);
  }
  return Status;
}
static NTSTATUS UsbResumeD0(USB_CONTROLLER *D,WDF_POWER_DEVICE_STATE Previous) {
  ULONG Clock=Previous==D->ResumeState?D->ResumeClock:0;
  NTSTATUS Status;
  UCHAR Cc,Devctl;
  BOOLEAN SessionLost;
  USB_SOURCE_STATE Source;
  UsbStage(D,UsbStageResume,Previous);
  D->ColdResumeRequested=FALSE;
  if(!Clock || !D->Core.Initialized || D->Core.State!=MUSB_HOST_STATE_HALTED)
    return UsbResumeResult(UsbResumeNoContext,STATUS_NOT_SUPPORTED);
  if(!UsbRestoreResumeClock(D,Clock)) return UsbResumeResult(UsbResumeClockFailed,STATUS_DEVICE_NOT_READY);
  if(D->SessionRestart) {
    if(!UsbRetainedSignalsReady(D)) return UsbResumeResult(UsbResumeSessionSignals,STATUS_DEVICE_NOT_READY);
    D->SessionDeadline=0;
    // Let the worker finish polling with the root hub online.
    return UsbResumeResult(UsbResumeSessionDeferred,STATUS_SUCCESS);
  }
  SessionLost=D->RouteProbe && UsbRetainedSessionLost(D,&Devctl);
  if(SessionLost && UsbSessionVbusReady(Devctl)) {
    if(UsbReadPortSource(D,FALSE,&Cc,NULL)!=UsbSourceReady || UsbClockIdentity(D)!=Clock)
      return UsbResumeResult(UsbResumeSourceOrClock,STATUS_DEVICE_NOT_READY);
    Status=UsbResumeLostSession(D,Cc);
    if(Status!=STATUS_RETRY) return UsbResumeResult(UsbResumeSessionResult,Status);
  }
  if(!SessionLost&&!UsbRetainedSignalsReady(D)) {
    D->ColdResumeRequested=UsbColdStartReady(D,FALSE);
    return UsbResumeResult(D->ColdResumeRequested?UsbResumeColdRequested:UsbResumeRetainedSignals,
                           STATUS_DEVICE_NOT_READY);
  }
  {
    ULONG PreviousPath=D->PowerPath;
    Source=UsbReadPortSource(D,FALSE,&Cc,NULL);
    BOOLEAN CcChanged=Source==UsbSourceReady &&
        D->PowerPath!=USB_HANDOFF_PATH_ID_LOW_HUB_POWER &&
        PreviousPath!=USB_HANDOFF_PATH_ID_LOW_HUB_POWER &&
        Cc!=D->TypecCc;
    if(SessionLost || !UsbHostDevctlReady(D) || Source==UsbSourceAbsent || CcChanged ||
        (Source==UsbSourceUnknown && (D->WaitingForVbus || D->Core.PortPowerLost))) {
      if((!SessionLost && !UsbRetainedSignalsReady(D)) || UsbMarkVbusLost(D,7)!=MusbOk)
        return UsbResumeResult(UsbResumeWaitVbusFailed,STATUS_DEVICE_NOT_READY);
      // Keep the root hub available while the already-owned A-device waits
      // for its board-supplied VBUS. The worker is responsible for restoration.
      UsbWaitForVbus(D,UsbVbusWaitResume);
      return UsbResumeResult(UsbResumeWaitingForVbus,STATUS_SUCCESS);
    }
  }
  Status=UsbRestoreHostD0(D,D->ResumePowerMode,&D->ResumeTuning);
  if(Status==STATUS_SUCCESS) {
    if(Source==UsbSourceReady) D->TypecCc=Cc;
    UsbFinishVbusWait(D);
  }
  return UsbResumeResult(UsbResumeRestoreResult,Status);
}
static NTSTATUS UsbHostAcquire(USB_CONTROLLER *D) {
  MTK_USB_ROLE_HOST_LEASE Lease={0};
  NTSTATUS Status;
  if(!D->HostPeer.Acquire || D->HostLease.Token) return STATUS_DEVICE_NOT_READY;
  InterlockedExchange(&D->HostRevoked,0);
  Status=D->HostPeer.Acquire(D->HostPeer.Header.Context,UsbHostKick,D,&Lease);
  if(!NT_SUCCESS(Status)) return Status;
  if(!Lease.Token) return STATUS_DEVICE_NOT_READY;
  if(Lease.PowerPath!=MTK_MUSB_PLATFORM_POWER_PATH_TYPEC_ONLY &&
      (Lease.PowerPath!=MTK_MUSB_PLATFORM_POWER_PATH_ID_LOW_HUB || Lease.TypecSample)) {
    D->HostPeer.Release(D->HostPeer.Header.Context,Lease.Token,TRUE);
    return STATUS_DEVICE_CONFIGURATION_ERROR;
  }
  D->HostLease=Lease;
  D->PowerPath=Lease.PowerPath;
  D->RouteProbe=TRUE;
  return STATUS_SUCCESS;
}

/* D0 entry after hibernation (MSDN System Power States, S4: no hardware
 * context is retained), or after a D0 exit that could not stop the
 * controller. Firmware has started the board again. A host it left running
 * has its own addresses and is taken over like the first one (*Start).
 * Without one, the board path starts it cold, now or when the port has a
 * source. Only a clock that cannot be proven is an error. */
static NTSTATUS UsbLostD0(USB_CONTROLLER *D,PBOOLEAN Start) {
  NTSTATUS S;
  D->HostAbsent=FALSE;D->ColdResumeRequested=FALSE;
  // No controller register is read before the clock is proven.
  if(D->ResumeClock && !UsbRestoreResumeClock(D,D->ResumeClock)) return STATUS_DEVICE_NOT_READY;
  if(D->ColdStartPending||D->ColdStartOwned||D->ColdPhyBound) {
    S=UsbStopColdResume(D);
    if(!NT_SUCCESS(S)) return S;
  }
  UsbReleasePipes(D,FALSE);
  D->SessionRestart=D->SessionOvercurrent=FALSE;
  if(D->ResumeClock && D->ResumeTuningValid && D->Phy && UsbPhyTuningOwned(D) &&
      D->Core.Initialized && D->Core.State==MUSB_HOST_STATE_HALTED &&
      !(UsbHostDevctlReady(D) && UsbHostPhyReady(D))) {
    if(UsbColdStartReady(D,TRUE)) return UsbBeginColdResume(D);
    if(UsbMarkVbusLost(D,9)!=MusbOk) return STATUS_DEVICE_NOT_READY;
    D->HostAbsent=TRUE;
    UsbWaitForVbus(D,UsbVbusWaitHostAbsent);
    return STATUS_SUCCESS;
  }
  // The live port, not the boot record, describes the connection.
  WdfSpinLockAcquire(D->EndpointLock);
  D->WaitingForVbus=TRUE;
  WdfSpinLockRelease(D->EndpointLock);
  D->Core.Initialized=0;D->Core.State=MUSB_HOST_STATE_HALTED;
  *Start=TRUE;
  return STATUS_SUCCESS;
}

static NTSTATUS UsbD0Entry(WDFDEVICE Device,WDF_POWER_DEVICE_STATE Previous) {
    T70_TRACE_POWER(Previous);
  USB_CONTROLLER *D=UsbControllerContext(Device);NTSTATUS S=STATUS_SUCCESS;
  BOOLEAN First=!D->SeenD0,Lost=!First && D->HardwareLost,Start=FALSE;
  ULONG Found;
  UsbStage(D,UsbStageD0Entry,(Lost?0x200U:0U)|(First?0x100U:0U)|((ULONG)Previous&0xffU));
  D->StageRunning=FALSE;
  if(!D->Prepared) return (NTSTATUS)T70_TRACE_RESULT(UsbD0Failed(D,STATUS_DEVICE_NOT_READY));
  if(D->UrsHost) {
    S=UsbHostAcquire(D);
    if(!NT_SUCCESS(S)) return (NTSTATUS)T70_TRACE_RESULT(UsbD0Failed(D,S));
  }
  Start=D->UrsHost || First || (D->WaitingForVbus && !D->Core.Initialized);
  if(Lost && !Start) {
    S=UsbLostD0(D,&Start);
    if(!NT_SUCCESS(S)) return (NTSTATUS)T70_TRACE_RESULT(UsbD0Failed(D,S));
  }
  if(Start) {
    S=UsbFirstD0(D);
    if(S==STATUS_RETRY) {
      UsbWaitForVbus(D,UsbVbusWaitFirstD0);
      S=STATUS_SUCCESS;
    } else if(S==STATUS_SUCCESS) {
      UsbFinishVbusWait(D);
    }
  } else if(!Lost) {
    S=UsbResumeD0(D,Previous);
    if(D->ColdResumeRequested) {
      D->ColdResumeRequested=FALSE;
      S=UsbBeginColdResume(D);
    }
  }
  if(!NT_SUCCESS(S)) return (NTSTATUS)T70_TRACE_RESULT(UsbD0Failed(D,S));
  WdfSpinLockAcquire(D->EndpointLock);
  D->LeavingD0=FALSE;D->LastPortChange=0;D->Stopping=0;D->Online=1;
  if(Lost) UsbForgetDevicesLocked(D);
  if(D->HostRevoked) D->Stopping=1;
  WdfSpinLockRelease(D->EndpointLock);
  if(D->HostRevoked) return (NTSTATUS)T70_TRACE_RESULT(UsbD0Failed(D,STATUS_DEVICE_NOT_READY));
  D->IsrHoldoff=FALSE;D->IsrHoldoffUntil=0;D->IsrUnclaimedRun=0;
  /* Whatever boot firmware (or a cold start) left enabled, level-1 groups or
   * USB common events, cannot assert the line when the framework connects
   * it; the worker arms the port interrupt. A normal retained resume finds
   * the masks left at D0 exit. After a fault, verify them before delivery. */
  if(First || Lost || D->UrsHost || D->ColdStartPending || D->InterruptMaskFault) {
    Found=((READ_REGISTER_ULONG((PULONG)(D->Registers+USB_REG_L1INTM))&0xffffU)<<8)|
        READ_REGISTER_UCHAR(D->Registers+USB_REG_INTRUSBE);
    if(!UsbMaskInterruptsBeforeConnect(D)) {
      UsbDiagIsr(D,UsbNow(NULL));
      return (NTSTATUS)T70_TRACE_RESULT(UsbD0Failed(D,STATUS_DEVICE_NOT_READY));
    }
    D->InterruptMaskFault=FALSE;
    UsbStage(D,UsbStageMasked,Found);
  }
  D->SeenD0=TRUE;
  UsbPowerQueues(D,TRUE);WdfIoQueueStart(D->Management);WdfIoQueueStart(D->RootInterrupt);
  WdfTimerStart(D->Timer,WDF_REL_TIMEOUT_IN_MS(1));
  if(Lost) {
    UCX_CONTROLLER_RESET_COMPLETE_INFO Info;
    /* Addresses, toggles and configured endpoints are gone, and UCX took no
     * part in it: UcxCoordinated FALSE (MSDN UCX_CONTROLLER_RESET_COMPLETE_INFO).
     * The call returns when UCX has purged the old endpoints, so no lock. */
    UCX_CONTROLLER_RESET_COMPLETE_INFO_INIT(&Info,UcxControllerStateLost,FALSE);
    UcxControllerResetComplete(D->Ucx,&Info);
    UsbTcRebind(D);
    D->HardwareLost=FALSE;
  }
  UsbTcPowerUp(D);
  return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

static NTSTATUS UsbD0PostInterruptsEnabled(WDFDEVICE Device,WDF_POWER_DEVICE_STATE Previous) {
    T70_TRACE_POWER(Previous);
  USB_CONTROLLER *D=UsbControllerContext(Device);
  UNREFERENCED_PARAMETER(Previous);
  UsbStage(D,UsbStageConnected,0);
  WdfSpinLockAcquire(D->EndpointLock);
  D->InterruptReady=TRUE;
  UsbScheduleLocked(D);
  WdfSpinLockRelease(D->EndpointLock);
  return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

static NTSTATUS UsbStopBeforePowerDown(USB_CONTROLLER *D) {
  BOOLEAN Wait;
  WdfSpinLockAcquire(D->EndpointLock);
  if(D->ResetThread==PsGetCurrentThread() || UsbOnRequestThreadLocked(D)) {
    WdfSpinLockRelease(D->EndpointLock);
    return STATUS_DEVICE_BUSY;
  }
  D->LeavingD0=TRUE;
  D->Stopping=1;
  Wait=D->ResetThread!=NULL;
  WdfSpinLockRelease(D->EndpointLock);

  // Keep the clock, registers and TCPC target alive until reset drains.
  if(Wait)
    return KeWaitForSingleObject(&D->ResetDrained,Executive,KernelMode,FALSE,NULL);
  return STATUS_SUCCESS;
}

static NTSTATUS UsbD0PreInterruptsDisabled(WDFDEVICE Device,WDF_POWER_DEVICE_STATE Target) {
    T70_TRACE_POWER(Target);
  USB_CONTROLLER *D=UsbControllerContext(Device);
  NTSTATUS S=UsbStopBeforePowerDown(D);
  UNREFERENCED_PARAMETER(Target);
  if(S!=STATUS_SUCCESS) return (NTSTATUS)T70_TRACE_RESULT(S);
  WdfSpinLockAcquire(D->EndpointLock);
  D->InterruptReady=FALSE;
  WdfSpinLockRelease(D->EndpointLock);
  return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

static void UsbPowerQueues(USB_CONTROLLER *D,BOOLEAN Start) {
  ULONG I,Count;USB_ENDPOINT *E;BOOLEAN QueueStart;
  WdfSpinLockAcquire(D->EndpointLock);Count=D->EndpointCount;WdfSpinLockRelease(D->EndpointLock);
  for(I=0;I<Count;I++) {
    WdfSpinLockAcquire(D->EndpointLock);
    if(IsListEmpty(&D->Endpoints)) {WdfSpinLockRelease(D->EndpointLock);break;}
    E=CONTAINING_RECORD(RemoveHeadList(&D->Endpoints),USB_ENDPOINT,Link);
    InsertTailList(&D->Endpoints,&E->Link);WdfObjectReference(E->Handle);
    QueueStart=Start && !E->Stopped && !E->Dead &&
        UsbEndpointStartBeginLocked(E,FALSE,FALSE,TRUE);
    WdfSpinLockRelease(D->EndpointLock);
    if(Start) {if(QueueStart)(void)UsbEndpointStartFinish(E);}
    else {WdfIoQueuePurgeSynchronously(E->Incoming);WdfIoQueuePurgeSynchronously(E->Pending);}
    WdfObjectDereference(E->Handle);
  }
}
static NTSTATUS UsbQuiesce(USB_CONTROLLER *D,BOOLEAN Hardware,PBOOLEAN Drained) {
  NTSTATUS S=UsbWaitForQueueStarts(D);
  if(Drained) *Drained=FALSE;
  if(S!=STATUS_SUCCESS) return S;
  WdfTimerStop(D->Timer,TRUE);WdfWorkItemFlush(D->Worker);
  /* With the worker drained nothing else touches the endpoints. Leave every
   * RX endpoint idle and empty, as the platform idle checks of D0 exit,
   * resume and controller reset require. ReleaseHardware only drains
   * software state after PnP has powered down and disconnected the device. */
  UsbReleasePipes(D,Hardware);
  D->PipeGeneration++;
  WdfSpinLockAcquire(D->EndpointLock);
  D->FrameClock.Valid=FALSE;
  WdfSpinLockRelease(D->EndpointLock);
  UsbPowerQueues(D,FALSE);
  WdfIoQueuePurgeSynchronously(D->Management);WdfIoQueuePurgeSynchronously(D->RootInterrupt);
  KeFlushQueuedDpcs();
  if(Drained) *Drained=TRUE;
  return D->IsoFifoMask?STATUS_DEVICE_NOT_READY:STATUS_SUCCESS;
}
static NTSTATUS UsbLeaveD0(USB_CONTROLLER *D,WDF_POWER_DEVICE_STATE Target) {
  NTSTATUS S;ULONG Clock=0;
  UCHAR Power=0;
  USB_PHY_TUNING Tuning={0};
  BOOLEAN PowerLost=FALSE;
  BOOLEAN CanResume=Target==WdfPowerDeviceD1 || Target==WdfPowerDeviceD2 || Target==WdfPowerDeviceD3;
  S=UsbStopBeforePowerDown(D);if(S!=STATUS_SUCCESS)return S;
  BOOLEAN Drained=FALSE;
  S=UsbQuiesce(D,TRUE,&Drained);
  if(Drained) {
    NTSTATUS CompletionStatus=KeWaitForSingleObject(&D->CompletionDrained,Executive,KernelMode,FALSE,NULL);
    if(CompletionStatus!=STATUS_SUCCESS) S=CompletionStatus;
  }
  UsbTcPowerDown(D);
  if(S!=STATUS_SUCCESS) goto NotStopped;
  if(D->SessionRestart) {
    // Preserve the pending restart and a snapshot across a resumable D-state.
    if(D->Online && CanResume) {
      if(D->ResumeClock) {
        Clock=D->ResumeClock;
        Tuning=D->ResumeTuning;
        Power=D->ResumePowerMode;
      } else Clock=UsbCaptureRetainedHost(D,&Tuning,&Power);
    }
    WdfSpinLockAcquire(D->EndpointLock);
    D->Online=0;D->SessionRestart=(Clock!=0U);D->WaitingForVbus=D->SessionRestart;
    D->ResumeClock=Clock;D->ResumeTuningValid=(Clock!=0U);
    D->ResumeState=Target;D->ResumeTuning=Tuning;D->ResumePowerMode=Power;
    WdfSpinLockRelease(D->EndpointLock);
    UsbCloseTcpc(D);
    return STATUS_SUCCESS;
  }
  if(D->ColdStartPending||D->ColdStartOwned) {
    S=D->Core.Initialized&&D->Core.State==MUSB_HOST_STATE_OPERATIONAL&&
        MusbHostSetState(&D->Core,MUSB_HOST_STATE_HALTED)!=MusbOk?
        STATUS_IO_DEVICE_ERROR:UsbStopColdResume(D);
    if(!NT_SUCCESS(S)) goto NotStopped;
    UsbCloseTcpc(D);
    WdfSpinLockAcquire(D->EndpointLock);
    D->Online=0;
    D->WaitingForVbus=FALSE;
    D->ResumeState=Target;
    WdfSpinLockRelease(D->EndpointLock);
    return STATUS_SUCCESS;
  }
  UsbCloseTcpc(D);
  if(D->WaitingForVbus && CanResume && D->Online) {
    WdfSpinLockAcquire(D->EndpointLock);
    D->ResumeState=Target;D->Online=0;
    WdfSpinLockRelease(D->EndpointLock);
    return STATUS_SUCCESS;
  }
  if(D->Core.Initialized && D->Core.State==MUSB_HOST_STATE_OPERATIONAL) {
    if(MusbHostSetState(&D->Core,MUSB_HOST_STATE_HALTED)!=MusbOk) {
      S=STATUS_IO_DEVICE_ERROR;
      goto NotStopped;
    }
    if(D->Online && D->Phy && CanResume) {
      Clock=UsbCaptureRetainedHost(D,&Tuning,&Power);
      if(Clock && !UsbHostDevctlReady(D)) {
        PowerLost=UsbMarkVbusLost(D,8)==MusbOk;
        if(!PowerLost) Clock=0;
      } else if(Clock) {
        // VBUS may have returned after the port observed its loss during D0.
        PowerLost=D->Core.PortPowerLost;
      }
    }
  }
  WdfSpinLockAcquire(D->EndpointLock);
  D->ResumeClock=D->Online?Clock:0;D->ResumeState=Target;D->ResumeTuning=Tuning;
  D->ResumePowerMode=Power;D->WaitingForVbus=PowerLost;D->Online=0;
  D->ResumeTuningValid=(BOOLEAN)(Clock!=0U);
  WdfSpinLockRelease(D->EndpointLock);
  return STATUS_SUCCESS;
NotStopped:
  /* MSDN EvtDeviceD0Exit: a failure status reports a failed device, which is
   * then removed. The power goes all the same: keep no resume context, so
   * the next D0 entry starts the controller as it finds it. The clock stays
   * known while a cold start still has to be stopped (UsbStopColdResume). */
  UsbCloseTcpc(D);
  UsbDiag(L"D0ExitFailed",(ULONG)S);
  WdfSpinLockAcquire(D->EndpointLock);
  D->Online=0;D->WaitingForVbus=D->SessionRestart=FALSE;D->HardwareLost=TRUE;
  if(!D->ColdStartPending&&!D->ColdStartOwned&&!D->ColdPhyBound&&!D->ColdHost.Signature) {
    D->ResumeClock=0;D->ResumeTuningValid=FALSE;
  }
  WdfSpinLockRelease(D->EndpointLock);
  return STATUS_SUCCESS;
}
// D0Exit runs with interrupt delivery disabled. ReleaseHardware handles
// an acquired lease if D0 entry failed before KMDF called D0Exit.
static NTSTATUS UsbHostLeaveD0(USB_CONTROLLER *D) {
  MTK_MUSB_PLATFORM_IO Io=UsbPlatformIo(D);
  ULONGLONG Token=D->HostLease.Token;
  BOOLEAN Drained,Clean;
  NTSTATUS Status;
  if(!Token) return STATUS_SUCCESS;

  Status=UsbStopBeforePowerDown(D);
  if(Status!=STATUS_SUCCESS) return Status;
  WdfSpinLockAcquire(D->EndpointLock);
  D->InterruptReady=FALSE;
  D->Online=0;
  WdfSpinLockRelease(D->EndpointLock);
  Status=UsbQuiesce(D,TRUE,&Drained);
  if(!Drained) return Status;
  Status=KeWaitForSingleObject(&D->CompletionDrained,Executive,KernelMode,FALSE,NULL);
  if(Status!=STATUS_SUCCESS) return Status;

  Clean=UsbMaskAllInterrupts(D) && !D->IsoFifoMask;
  D->InterruptOwned=FALSE;
  if(D->Core.Initialized) {
    if(MusbHostSetState(&D->Core,MUSB_HOST_STATE_HALTED)!=MusbOk ||
        MusbHostMarkVbusLost(&D->Core)!=MusbOk)
      Clean=FALSE;
  }
  if(MtkMusbPlatformCheckQuiescent(&Io,0U)!=MtkMusbPlatformSuccess) Clean=FALSE;
  D->Core.Initialized=0;
  D->WaitingForVbus=FALSE;
  D->SessionRestart=FALSE;
  D->SessionOvercurrent=FALSE;
  RtlZeroMemory(&D->HostLease,sizeof(D->HostLease));
  /* The parent learns that the controller was not left quiescent. MSDN
   * EvtDeviceD0Exit: a failure status would report a failed device. */
  D->HostPeer.Release(D->HostPeer.Header.Context,Token,Clean);
  if(!Clean) {
    UsbDiag(L"D0ExitFailed",(ULONG)STATUS_IO_DEVICE_ERROR);
    D->HardwareLost=TRUE;
  }
  return STATUS_SUCCESS;
}

static NTSTATUS UsbD0Exit(WDFDEVICE Device,WDF_POWER_DEVICE_STATE Target) {
    T70_TRACE_POWER(Target);
  USB_CONTROLLER *D=UsbControllerContext(Device);NTSTATUS S;
  BOOLEAN Lost=D->HardwareLost,NotStopped;
  UsbStage(D,UsbStageD0Exit,Target);
  D->HardwareLost=FALSE;
  S=D->UrsHost?UsbHostLeaveD0(D):UsbLeaveD0(D,Target);
  NotStopped=!NT_SUCCESS(S) || D->HardwareLost;
  /* MSDN System Power States, S4: no hardware context is retained. Firmware
   * starts the board again before Windows resumes. */
  if(Lost || D->HostAbsent || WdfDeviceGetSystemPowerAction(Device)==PowerActionHibernate)
    D->HardwareLost=TRUE;
  UsbStage(D,UsbStageD0Off,(NotStopped?0x8000U:0U)|(D->HardwareLost?0x4000U:0U)|
      (D->WaitingForVbus?0x100U:0U)|((ULONG)Target&0xffU));
  return (NTSTATUS)T70_TRACE_RESULT(S);
}
enum {
  UsbReleaseStopWorker=1,UsbReleaseHostLease,UsbReleaseQuiesce,
  UsbReleaseHalt,UsbReleaseCold,UsbReleaseDone
};
static NTSTATUS UsbRelease(WDFDEVICE Device,WDFCMRESLIST Resources) {
    T70_TRACE_ENTRY();
  USB_CONTROLLER *D=UsbControllerContext(Device);NTSTATUS S;UNREFERENCED_PARAMETER(Resources);
  S=UsbStopBeforePowerDown(D);
  if(S!=STATUS_SUCCESS) return (NTSTATUS)T70_TRACE_RESULT(UsbLifecycleResult(FALSE,UsbReleaseStopWorker,0,S));
  if(D->UrsHost && D->HostLease.Token) {
    S=UsbHostLeaveD0(D);
    if(D->HostLease.Token) return (NTSTATUS)T70_TRACE_RESULT(UsbLifecycleResult(FALSE,UsbReleaseHostLease,0,S));
  }
  S=UsbQuiesce(D,FALSE,NULL);
  if(S!=STATUS_SUCCESS) return (NTSTATUS)T70_TRACE_RESULT(UsbLifecycleResult(FALSE,UsbReleaseQuiesce,0,S));
  UsbTcPowerDown(D);
  if(D->ColdStartPending||D->ColdStartOwned||D->ColdPhyBound) {
    if(D->Core.Initialized&&D->Core.State==MUSB_HOST_STATE_OPERATIONAL&&
        MusbHostSetState(&D->Core,MUSB_HOST_STATE_HALTED)!=MusbOk)
      return (NTSTATUS)T70_TRACE_RESULT(UsbLifecycleResult(FALSE,UsbReleaseHalt,0,STATUS_IO_DEVICE_ERROR));
    S=UsbStopColdResume(D);
    if(!NT_SUCCESS(S)) return (NTSTATUS)T70_TRACE_RESULT(UsbLifecycleResult(FALSE,UsbReleaseCold,0,S));
  }
  WdfSpinLockAcquire(D->EndpointLock);D->Online=0;WdfSpinLockRelease(D->EndpointLock);
  UsbUnmap(D);
  D->ResumeClock=0;D->Prepared=FALSE;D->WaitingForVbus=FALSE;
  D->ResumeTuningValid=FALSE;
  D->SeenD0=FALSE;D->TypecProbe=FALSE;D->RouteProbe=FALSE;D->TypecCc=0;
  D->HardwareLost=D->HostAbsent=FALSE;
  RtlZeroMemory(&D->Core,sizeof(D->Core));
  S=UsbLifecycleResult(FALSE,UsbReleaseDone,0,STATUS_SUCCESS);
  UsbStage(D,UsbStageReleased,0);
  return (NTSTATUS)T70_TRACE_RESULT(S);
}
static void UsbCleanup(WDFOBJECT Object) {
  USB_CONTROLLER *D=UsbControllerContext(Object);
  if(D->EndpointLock) {
    WdfSpinLockAcquire(D->EndpointLock);D->Stopping=1;D->Online=0;WdfSpinLockRelease(D->EndpointLock);
  } else {D->Stopping=1;D->Online=0;}
  /* The final WDF cleanup runs at PASSIVE_LEVEL with producers stopped.
   * KeFlushQueuedDpcs alone cannot see a future timer expiration. Let the
   * owning DPC finish its last batch before freeing its embedded objects. */
  (void)KeWaitForSingleObject(&D->CompletionDrained,Executive,KernelMode,FALSE,NULL);
  if(D->CompletionTimer) (void)ExDeleteTimer(D->CompletionTimer,TRUE,TRUE,NULL);
  D->CompletionTimer=NULL;
  KeFlushQueuedDpcs();
}
static BOOLEAN UsbIsUrsHostId(PCWSTR Ids,size_t Bytes) {
  static const WCHAR HostId[]=L"URS\\HANA67B3&HOST";
  if(!Ids || Bytes%sizeof(*Ids) || Bytes<2*sizeof(*Ids)) return FALSE;
  size_t Count=Bytes/sizeof(*Ids);
  if(Ids[Count-1] || Ids[Count-2]) return FALSE;
  for(size_t Start=0;Start<Count && Ids[Start];) {
    size_t Length=0;
    BOOLEAN Match=TRUE;
    while(Ids[Start+Length]) {
      WCHAR Char=Ids[Start+Length];
      if(Char>=L'a' && Char<=L'z') Char-=L'a'-L'A';
      if(Length>=ARRAYSIZE(HostId)-1 || Char!=HostId[Length]) Match=FALSE;
      ++Length;
    }
    if(Match && Length==ARRAYSIZE(HostId)-1) return TRUE;
    Start+=Length+1;
  }
  return FALSE;
}

/* These UCX and connector requests do not hold power references. Without
 * a port wake source, unattended S0 D3 would also lose the next hotplug. */
static NTSTATUS UsbAdd(WDFDRIVER Driver,PWDFDEVICE_INIT Init) {
  WDF_PNPPOWER_EVENT_CALLBACKS P;WDF_OBJECT_ATTRIBUTES A;WDFDEVICE Device;USB_CONTROLLER *D;NTSTATUS S;
  UCX_CONTROLLER_CONFIG C;UCX_ROOTHUB_CONFIG H;WDF_IO_QUEUE_CONFIG Q;WDF_WORKITEM_CONFIG W;WDF_TIMER_CONFIG T;
  WDFMEMORY IdMemory;
  size_t IdBytes;
  PCWSTR Ids;
  BOOLEAN UrsHost;
  UNREFERENCED_PARAMETER(Driver);
  S=WdfFdoInitAllocAndQueryProperty(Init,DevicePropertyHardwareID,NonPagedPoolNx,
      WDF_NO_OBJECT_ATTRIBUTES,&IdMemory);
  if(!NT_SUCCESS(S)) return S;
  Ids=WdfMemoryGetBuffer(IdMemory,&IdBytes);
  UrsHost=UsbIsUrsHostId(Ids,IdBytes);
  WdfObjectDelete(IdMemory);
  S=UcxInitializeDeviceInit(Init);if(!NT_SUCCESS(S)) return S;
  WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&P);P.EvtDevicePrepareHardware=UsbPrepare;P.EvtDeviceReleaseHardware=UsbRelease;
  P.EvtDeviceD0Entry=UsbD0Entry;P.EvtDeviceD0Exit=UsbD0Exit;
  P.EvtDeviceD0EntryPostInterruptsEnabled=UsbD0PostInterruptsEnabled;
  P.EvtDeviceD0ExitPreInterruptsDisabled=UsbD0PreInterruptsDisabled;
  WdfDeviceInitSetPnpPowerEventCallbacks(Init,&P);
  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&A,USB_CONTROLLER);
  A.SynchronizationScope=WdfSynchronizationScopeNone;
  A.ExecutionLevel=WdfExecutionLevelPassive;
  A.EvtCleanupCallback=UsbCleanup;
  S=WdfDeviceCreate(&Init,&A,&Device);if(!NT_SUCCESS(S)) return S;
  D=UsbControllerContext(Device);D->Device=Device;D->Stopping=1;D->UrsHost=UrsHost;
  UsbDiagBegin(D);
  InitializeListHead(&D->Endpoints);InitializeListHead(&D->QueueStartingEndpoints);
  InitializeListHead(&D->Completions);KeInitializeSpinLock(&D->CompletionLock);
  KeInitializeEvent(&D->QueueStartsDrained,NotificationEvent,TRUE);
  KeInitializeEvent(&D->CompletionDrained,NotificationEvent,TRUE);
  KeInitializeEvent(&D->ResetDrained,NotificationEvent,TRUE);
  KeInitializeEvent(&D->Charger.Gate,SynchronizationEvent,TRUE);
  KeInitializeDpc(&D->CompletionDpc,UsbCompletionDpc,D);
  /* KeSetTimer would round the 1 ms between rounds up to a clock tick. */
  D->CompletionTimer=ExAllocateTimer(UsbCompletionTimer,D,EX_TIMER_HIGH_RESOLUTION);
  if(!D->CompletionTimer) return STATUS_INSUFFICIENT_RESOURCES;
  WDF_OBJECT_ATTRIBUTES_INIT(&A);A.ParentObject=Device;
  S=WdfSpinLockCreate(&A,&D->EndpointLock);if(!NT_SUCCESS(S)) return S;
  WDF_WORKITEM_CONFIG_INIT(&W,UsbWork);W.AutomaticSerialization=FALSE;
  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&A,USB_OBJECT);A.ParentObject=Device;
  S=WdfWorkItemCreate(&W,&A,&D->Worker);if(!NT_SUCCESS(S)) return S;UsbObject(D->Worker)->Controller=D;
  WDF_TIMER_CONFIG_INIT(&T,UsbTimer);T.AutomaticSerialization=FALSE;
  /* USB frame/transfer deadlines need 1 ms precision while the controller is
   * active. KMDF requires TolerableDelay=0 for a high-resolution timer. */
  T.UseHighResolutionTimer=WdfTrue;
  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&A,USB_OBJECT);A.ParentObject=Device;
  A.ExecutionLevel=WdfExecutionLevelDispatch;
  S=WdfTimerCreate(&T,&A,&D->Timer);if(!NT_SUCCESS(S)) return S;UsbObject(D->Timer)->Controller=D;
  WDF_WORKITEM_CONFIG_INIT(&W,UsbTcWork);W.AutomaticSerialization=FALSE;
  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&A,USB_OBJECT);A.ParentObject=Device;
  S=WdfWorkItemCreate(&W,&A,&D->TcWorker);if(!NT_SUCCESS(S)) return S;UsbObject(D->TcWorker)->Controller=D;
  // One-shot: each USB-C step chooses the delay to the next (1 ms to 30 s).
  // PD negotiation has short protocol deadlines even when UCX is idle.
  WDF_TIMER_CONFIG_INIT(&T,UsbTcTimer);T.AutomaticSerialization=FALSE;
  T.UseHighResolutionTimer=WdfTrue;
  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&A,USB_OBJECT);A.ParentObject=Device;
  A.ExecutionLevel=WdfExecutionLevelDispatch;
  S=WdfTimerCreate(&T,&A,&D->TcTimer);if(!NT_SUCCESS(S)) return S;UsbObject(D->TcTimer)->Controller=D;
  S=UsbManualQueue(D,Device,&D->Management);if(!NT_SUCCESS(S)) return S;
  S=UsbManualQueue(D,Device,&D->RootInterrupt);if(!NT_SUCCESS(S)) return S;
  UCX_CONTROLLER_CONFIG_INIT(&C,"MediaTek MT6789 USB2 PIO");
  C.EvtControllerQueryUsbCapability=UsbCapability;C.EvtControllerGetCurrentFrameNumber=UsbFrame;
  C.EvtControllerUsbDeviceAdd=UsbDeviceAdd;C.EvtControllerReset=UsbControllerReset;UCX_CONTROLLER_CONFIG_SET_ACPI_INFO(&C,"HANA","678D","0001");
  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&A,USB_OBJECT);
  S=UcxControllerCreate(Device,&C,&A,&D->Ucx);if(!NT_SUCCESS(S)) return S;UsbObject(D->Ucx)->Controller=D;
  // WinPE UCX routes standard hub requests through their dedicated callbacks.
  UCX_ROOTHUB_CONFIG_INIT(&H,UsbRootControl,UsbRootControl,UsbRootControl,
      UsbRootControl,UsbRootControl,UsbRootControl,UsbRootControl,
      UsbRootInterrupt,UsbRootInfo,UsbRoot20Info,UsbRoot30Info);
  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&A,USB_OBJECT);
  S=UcxRootHubCreate(D->Ucx,&H,&A,&D->RootHub);if(!NT_SUCCESS(S)) return S;UsbObject(D->RootHub)->Controller=D;
  WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&Q,WdfIoQueueDispatchParallel);Q.PowerManaged=WdfFalse;Q.EvtIoDeviceControl=UsbIoControl;
  S=WdfIoQueueCreate(Device,&Q,WDF_NO_OBJECT_ATTRIBUTES,WDF_NO_HANDLE);if(!NT_SUCCESS(S)) return S;
  if(!D->UrsHost) {
    S=UsbAccExpose(D);if(!NT_SUCCESS(S)) return S;
    S=UsbDevicePortExpose(D);
    if(!NT_SUCCESS(S)) UsbDiag(L"DevicePortInterface",(ULONG)S);
  }
  return WdfDeviceCreateDeviceInterface(Device,&GUID_DEVINTERFACE_USB_HOST_CONTROLLER,NULL);
}
#ifdef USB_CONNECTOR_CODE
static EVT_UCM_CONNECTOR_SET_DATA_ROLE UsbConnectorSetDataRole;
static EVT_UCM_CONNECTOR_SET_POWER_ROLE UsbConnectorSetPowerRole;
static EVT_WDF_DEVICE_PREPARE_HARDWARE UsbConnectorPrepare;
static EVT_WDF_DEVICE_RELEASE_HARDWARE UsbConnectorRelease;
static EVT_WDF_DEVICE_D0_ENTRY UsbConnectorD0Entry;
static EVT_WDF_DEVICE_D0_EXIT UsbConnectorD0Exit;
EVT_WDF_DRIVER_DEVICE_ADD UsbConnectorAdd;

static NTSTATUS UsbConnectorSetDataRole(UCMCONNECTOR Connector,UCM_DATA_ROLE Role) {
  USB_CONTROLLER *D=UsbObject(Connector)->Controller;
  USB_CHARGER *C=&D->Charger;
  USB_CONNECTOR_STATE Now;
  MTK_TYPEC_DEVICE_PORT_STATE Proof;
  NTSTATUS Status=STATUS_NOT_SUPPORTED;
  BOOLEAN Complete=FALSE;
  if(Role!=UcmDataRoleDfp && Role!=UcmDataRoleUfp) return STATUS_INVALID_PARAMETER;

  UsbChargerLock(C);
  UsbConnectorSnapshotLocked(D,&Now);
  if(D->ConnectorSwap.Attachment || UsbPdPowerSwapInProgress(&D->Tc.Pd)) {
    Status=STATUS_DEVICE_BUSY;
  } else if(Now.Attachment && Now.DataRole==Role && D->Tc.Pd.Reply!=UsbPdReplyDrSwap) {
    if(D->Tc.PdOn) D->Tc.Pd.DataRoleFixed=1;
    Complete=TRUE;
    Status=STATUS_SUCCESS;
  } else if(Now.Attachment && UsbSinkPortPrerequisites(D)==STATUS_SUCCESS &&
            UsbSinkPortIdentify(D,&C->Supply.Sample,&C->Last,&Proof)==STATUS_SUCCESS &&
            Proof.Partner==MtkTypecDevicePartnerPd &&
            UsbTcRequestRoleSwap(&D->Tc,UsbPdDataRoleSwap,
                                 Role==UcmDataRoleDfp?USB_PD_ROLE_DFP:USB_PD_ROLE_UFP)) {
    D->ConnectorSwap=(USB_CONNECTOR_SWAP){Now.Attachment,UsbPdDataRoleSwap,Now.DataRole,Role};
    Status=STATUS_SUCCESS;
  }
  UsbChargerUnlock(C);
  if(Complete) UcmConnectorDataDirectionChanged(Connector,TRUE,Role);
  return Status;
}

static NTSTATUS UsbConnectorSetPowerRole(UCMCONNECTOR Connector,UCM_POWER_ROLE Role) {
  USB_CONTROLLER *D=UsbObject(Connector)->Controller;
  USB_CHARGER *C=&D->Charger;
  USB_CONNECTOR_STATE Now;
  NTSTATUS Status=STATUS_NOT_SUPPORTED;
  BOOLEAN Complete=FALSE;
  if(Role!=UcmPowerRoleSink && Role!=UcmPowerRoleSource) return STATUS_INVALID_PARAMETER;

  UsbChargerLock(C);
  UsbConnectorSnapshotLocked(D,&Now);
  if(D->ConnectorSwap.Attachment || UsbPdPowerSwapInProgress(&D->Tc.Pd) ||
     D->Tc.Pd.Reply==UsbPdReplyPrSwap) {
    Status=STATUS_DEVICE_BUSY;
  } else if(Now.Attachment && Role==Now.PowerRole) {
    if(D->Tc.PdOn) D->Tc.Pd.PowerRoleFixed=1;
    Complete=TRUE;
    Status=STATUS_SUCCESS;
  } else if(Now.Attachment && C->Token && C->Reported && !C->Supply.SinkSuspended &&
            UsbTcRequestRoleSwap(&D->Tc,UsbPdPowerRoleSwap,
                                 Role==UcmPowerRoleSource?USB_PD_ROLE_SOURCE:USB_PD_ROLE_SINK)) {
    D->ConnectorSwap=(USB_CONNECTOR_SWAP){Now.Attachment,UsbPdPowerRoleSwap,Now.PowerRole,Role};
    Status=STATUS_SUCCESS;
  }
  UsbChargerUnlock(C);
  if(Complete) UcmConnectorPowerDirectionChanged(Connector,TRUE,Role);
  return Status;
}

static NTSTATUS UsbConnectorPrepare(WDFDEVICE Device,WDFCMRESLIST Raw,WDFCMRESLIST Translated) {
    T70_TRACE_ENTRY();
  USB_CONTROLLER *D=UsbControllerContext(Device);
  ULONGLONG Connection=0;
  ULONG Count=WdfCmResourceListGetCount(Translated);
  UCM_CONNECTOR_TYPEC_CONFIG TypeC;
  UCM_CONNECTOR_PD_CONFIG Pd;
  UCM_CONNECTOR_CONFIG Config;
  WDF_OBJECT_ATTRIBUTES Attributes;
  NTSTATUS Status;
  if(WdfCmResourceListGetCount(Raw)!=Count) return (NTSTATUS)T70_TRACE_RESULT(STATUS_DEVICE_CONFIGURATION_ERROR);
  for(ULONG I=0;I<Count;I++) {
    PCM_PARTIAL_RESOURCE_DESCRIPTOR R=WdfCmResourceListGetDescriptor(Raw,I);
    PCM_PARTIAL_RESOURCE_DESCRIPTOR T=WdfCmResourceListGetDescriptor(Translated,I);
    if(!R || !T || R->Type!=T->Type) return (NTSTATUS)T70_TRACE_RESULT(STATUS_DEVICE_CONFIGURATION_ERROR);
    if(T->Type==CmResourceTypeDevicePrivate) continue;
    if(Connection || T->Type!=CmResourceTypeConnection ||
       T->u.Connection.Class!=CM_RESOURCE_CONNECTION_CLASS_SERIAL ||
       T->u.Connection.Type!=CM_RESOURCE_CONNECTION_TYPE_SERIAL_I2C ||
       R->u.Connection.Class!=T->u.Connection.Class || R->u.Connection.Type!=T->u.Connection.Type ||
       R->u.Connection.IdLowPart!=T->u.Connection.IdLowPart ||
       R->u.Connection.IdHighPart!=T->u.Connection.IdHighPart)
      return (NTSTATUS)T70_TRACE_RESULT(STATUS_DEVICE_CONFIGURATION_ERROR);
    Connection=((ULONGLONG)T->u.Connection.IdHighPart<<32)|T->u.Connection.IdLowPart;
    if(!Connection) return (NTSTATUS)T70_TRACE_RESULT(STATUS_DEVICE_CONFIGURATION_ERROR);
  }
  if(!Connection || UsbTcBind(D,TRUE)!=STATUS_SUCCESS) return (NTSTATUS)T70_TRACE_RESULT(STATUS_DEVICE_CONFIGURATION_ERROR);

  UCM_CONNECTOR_TYPEC_CONFIG_INIT(&TypeC,UcmTypeCOperatingModeDrp,UcmTypeCCurrentDefaultUsb);
  TypeC.AudioAccessoryCapable=TRUE;
  TypeC.EvtSetDataRole=UsbConnectorSetDataRole;
  UCM_CONNECTOR_PD_CONFIG_INIT(&Pd,UcmPowerRoleSink|UcmPowerRoleSource);
  Pd.EvtSetPowerRole=UsbConnectorSetPowerRole;
  UCM_CONNECTOR_CONFIG_INIT(&Config,0); /* one Type-C connector on T70 Pro */
  Config.TypeCConfig=&TypeC;
  Config.PdConfig=&Pd;
  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attributes,USB_OBJECT);
  Status=UcmConnectorCreate(Device,&Config,&Attributes,&D->Connector);
  if(!NT_SUCCESS(Status)) return (NTSTATUS)T70_TRACE_RESULT(Status);
  UsbObject(D->Connector)->Controller=D;

  D->TcConnections[USB_TC_TCPC]=Connection;
  D->Charger.Supply.Set=UsbChargerSet;
  D->Tc.Supply=&D->Charger.Supply;
  D->Tc.UrsData=1;
  D->TcEnabled=TRUE;
  return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

static NTSTATUS UsbConnectorD0Entry(WDFDEVICE Device,WDF_POWER_DEVICE_STATE Previous) {
    T70_TRACE_POWER(Previous);
  USB_CONTROLLER *D=UsbControllerContext(Device);
  UNREFERENCED_PARAMETER(Previous);
  if(D->HardwareLost) {
    UsbTcRebind(D);
    D->HardwareLost=FALSE;
  }
  UsbTcPowerUp(D);
  return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

static NTSTATUS UsbConnectorD0Exit(WDFDEVICE Device,WDF_POWER_DEVICE_STATE Target) {
    T70_TRACE_POWER(Target);
  USB_CONTROLLER *D=UsbControllerContext(Device);
  UNREFERENCED_PARAMETER(Target);
  UsbTcPowerDown(D);
  UsbConnectorPublish(D);
  // MSDN System Power States, S4: firmware starts the TCPC again.
  if(WdfDeviceGetSystemPowerAction(Device)==PowerActionHibernate) D->HardwareLost=TRUE;
  return (NTSTATUS)T70_TRACE_RESULT(STATUS_SUCCESS);
}

static NTSTATUS UsbConnectorRelease(WDFDEVICE Device,WDFCMRESLIST Resources) {
  USB_CONTROLLER *D=UsbControllerContext(Device);
  UNREFERENCED_PARAMETER(Resources);
  UsbTcPowerDown(D);
  UsbConnectorPublish(D);
  UsbTcClose(D);
  if(D->Connector) {
    WdfObjectDelete(D->Connector);
    D->Connector=NULL;
  }
  D->TcEnabled=FALSE;D->HardwareLost=FALSE;
  RtlZeroMemory(&D->ConnectorPublished,sizeof(D->ConnectorPublished));
  return STATUS_SUCCESS;
}

NTSTATUS UsbConnectorAdd(WDFDRIVER Driver,PWDFDEVICE_INIT Init) {
  WDF_PNPPOWER_EVENT_CALLBACKS P;
  WDF_OBJECT_ATTRIBUTES A;
  WDF_WORKITEM_CONFIG W;
  WDF_TIMER_CONFIG T;
  WDFDEVICE Device;
  UCM_MANAGER_CONFIG Manager;
  USB_CONTROLLER *D;
  NTSTATUS Status;
  UNREFERENCED_PARAMETER(Driver);
  WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&P);
  P.EvtDevicePrepareHardware=UsbConnectorPrepare;
  P.EvtDeviceReleaseHardware=UsbConnectorRelease;
  P.EvtDeviceD0Entry=UsbConnectorD0Entry;
  P.EvtDeviceD0Exit=UsbConnectorD0Exit;
  WdfDeviceInitSetPnpPowerEventCallbacks(Init,&P);
  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&A,USB_CONTROLLER);
  A.SynchronizationScope=WdfSynchronizationScopeNone;
  A.ExecutionLevel=WdfExecutionLevelPassive;
  Status=WdfDeviceCreate(&Init,&A,&Device);
  if(!NT_SUCCESS(Status)) return Status;
  UCM_MANAGER_CONFIG_INIT(&Manager);
  Status=UcmInitializeDevice(Device,&Manager);
  if(!NT_SUCCESS(Status)) return Status;
  D=UsbControllerContext(Device);D->Device=Device;
  KeInitializeEvent(&D->Charger.Gate,SynchronizationEvent,TRUE);
  WDF_WORKITEM_CONFIG_INIT(&W,UsbTcWork);W.AutomaticSerialization=FALSE;
  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&A,USB_OBJECT);A.ParentObject=Device;
  Status=WdfWorkItemCreate(&W,&A,&D->TcWorker);
  if(!NT_SUCCESS(Status)) return Status;
  UsbObject(D->TcWorker)->Controller=D;
  WDF_TIMER_CONFIG_INIT(&T,UsbTcTimer);T.AutomaticSerialization=FALSE;
  T.UseHighResolutionTimer=WdfTrue;
  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&A,USB_OBJECT);A.ParentObject=Device;
  A.ExecutionLevel=WdfExecutionLevelDispatch;
  Status=WdfTimerCreate(&T,&A,&D->TcTimer);
  if(!NT_SUCCESS(Status)) return Status;
  UsbObject(D->TcTimer)->Controller=D;
  Status=UsbAccExpose(D);
  if(NT_SUCCESS(Status)) Status=UsbDevicePortExpose(D);
  if(NT_SUCCESS(Status)) Status=UsbRolePortExpose(D);
  return Status;
}
#endif

NTSTATUS DriverEntry(PDRIVER_OBJECT Driver,PUNICODE_STRING Path) {
    T70_TRACE_ENTRY();
  WDF_DRIVER_CONFIG C;
#ifdef MTK_USB_CONNECTOR_DRIVER
  WDF_DRIVER_CONFIG_INIT(&C,UsbConnectorAdd);
#else
  WDF_DRIVER_CONFIG_INIT(&C,UsbAdd);
#endif
  return (NTSTATUS)T70_TRACE_RESULT(WdfDriverCreate(Driver,Path,WDF_NO_OBJECT_ATTRIBUTES,&C,WDF_NO_HANDLE));
}

#undef T70_TRACE_FAILURES_ONLY
#undef T70_TRACE_DRIVER
