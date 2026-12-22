/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * USB Power Delivery for the HUSB311 port: the protocol layer over the TCPCI
 * message registers and the policy engine of the stock MediaTek/Richtek tcpc
 * stack (pd_core.c, pd_policy_engine_*.c, pd_dpm_core.c), with the values of
 * the stock T70 device tree (husb311@4e pd-data and dpm_caps). PD 3.0 with
 * the revision taken down to the partner's (REV30_SYNC_SPEC_REV); no
 * DisplayPort mode entry. The Type-C machine runs it from its worker and
 * supplies the port actions; this file has no WDF dependency.
 */
#ifndef USB_PD_H_
#define USB_PD_H_

#include <stdint.h>

#define USB_PD_MAX_OBJECTS   7U
#define USB_PD_SOURCE_PDO_TYPE_MASK (3U << 30)
#define USB_PD_SOURCE_USB_COMMUNICATIONS_CAPABLE (1U << 26)
#define USB_PD_MAX_SVIDS     6U
#define USB_PD_HISTORY       8U

/* Stock pd-data: the source PDO and the two sink PDOs with the dpm_caps
 * flags (dual-role power, USB communications, dual-role data), the ID
 * header, cert stat and product VDOs, and the PD 3.0 identity. */
#define USB_PD_STOCK_SOURCE_PDO   0x26019032U
#define USB_PD_STOCK_SINK_PDO0    0x260190C8U
#define USB_PD_STOCK_SINK_PDO1    0x0002D0C8U
#define USB_PD_STOCK_ID_HEADER    0xD10029CFU
#define USB_PD_STOCK_CERT_STAT    0x00000000U
#define USB_PD_STOCK_PRODUCT      0x17110000U
#define USB_PD_STOCK_MFR_VID      0x2E99U
#define USB_PD_STOCK_MFR_PID      0x0311U
#define USB_PD_STOCK_BATTERY_DESIGN_CAP 0x0BB8U

/* tcpc_timer_desc of the stock T70 tcpc_class.ko, in milliseconds. */
#define USB_PD_T_SENDER_RESPONSE   24U
#define USB_PD_T_PD30_RESPONSE     3U   /* tcpc_enable_timer adds it for PD 3.0 */
#define USB_PD_T_SOURCE_CAP        120U
#define USB_PD_T_PS_TRANSITION     870U
#define USB_PD_T_SINK_WAIT_CAP     772U
#define USB_PD_T_PS_HARD_RESET     27U
#define USB_PD_T_PS_SOURCE_OFF     784U
#define USB_PD_T_PS_SOURCE_ON      408U
#define USB_PD_T_SRC_TRANSITION    27U
#define USB_PD_T_SRC_RECOVER       700U /* VSAFE0V_DELAY 40, then SRC_RECOVER 660 */
#define USB_PD_T_VCONN_ON          100U /* old VCONN source waits for PS_RDY */
#define USB_PD_T_VCONN_STABLE      50U
#define USB_PD_T_VDM_RESPONSE      24U
#define USB_PD_T_DISCOVER_ID       42U
#define USB_PD_T_NO_RESPONSE       4700U
#define USB_PD_T_SOURCE_START      20U
#define USB_PD_T_SINK_REQUEST      100U
#define USB_PD_T_SINK_TX           20U
#define USB_PD_T_SAFE0V            600U
#define USB_PD_T_HARD_RESET_SAFE0V 685U
#define USB_PD_T_HARD_RESET_SAFE5V 1275U
#define USB_PD_T_DFP_FLOW_DELAY    50U
#define USB_PD_T_ROLE_SWAP_QUEUE  500U /* local budget while waiting for a free AMS */
#define USB_PD_T_TX_RESULT         15U  /* a TCPC that never reports a result */
#define USB_PD_POLL_BUSY_MS        2U
#define USB_PD_POLL_IDLE_MS        10U

/* Stock pd_core.h counters. */
#define USB_PD_CAPS_COUNT          50U
#define USB_PD_HARD_RESET_COUNT    2U
#define USB_PD_DISCOVER_ID_COUNT   3U
#define USB_PD30_DISCOVER_ID_COUNT 2U
#define USB_PD_RETRY_COUNT         3U
#define USB_PD30_RETRY_COUNT       2U

/* RECEIVE_DETECT: SOP and Hard Reset, plus SOP' while this port is the
 * VCONN source, and Hard Reset alone (MTK_HUSB311_TYPEC_RX_PD_*). */
#define USB_PD_RX_SOP        0x21U
#define USB_PD_RX_SOP_CABLE  0x23U
#define USB_PD_RX_HARD_RESET 0x20U

typedef enum {
  UsbPdOff = 0,            /* not running: detached, stopped, or Type-C only */
  UsbPdErrorRecovery,      /* the Type-C machine was asked to reconnect */
  UsbPdSrcStartup,
  UsbPdSrcDiscoverCable,   /* SOP' Discover Identity before the capabilities */
  UsbPdSrcSendCaps,
  UsbPdSrcWaitRequest,
  UsbPdSrcTransition,      /* Accept sent: PS_RDY after tSrcTransition */
  UsbPdSrcReady,
  UsbPdSrcDisabled,        /* no PD sink answered: Type-C only */
  UsbPdSrcHardReset,       /* a Hard Reset went out or came in: tPSHardReset */
  UsbPdSrcToDefault,       /* VBUS and VCONN off, tSrcRecover, back on */
  UsbPdSnkStartup,
  UsbPdSnkWaitCaps,
  UsbPdSnkSelectCap,       /* Request sent: Accept, Reject or Wait */
  UsbPdSnkTransition,      /* Accept received: PS_RDY within tPSTransition */
  UsbPdSnkReady,
  UsbPdSnkDisabled,        /* no capabilities after the Hard Resets */
  UsbPdSnkToDefault,       /* VBUS through vSafe0V and back */
  UsbPdSoftReset,          /* Soft_Reset sent: Accept within tSenderResponse */
  UsbPdDiscoverId,         /* DFP: Discover Identity (SOP) */
  UsbPdDiscoverSvids,      /* DFP: Discover SVIDs (SOP) */
  UsbPdPrsSrcOff,          /* PR_Swap accepted as source */
  UsbPdPrsSnkWaitOff,      /* PR_Swap accepted as sink: partner VBUS off */
  UsbPdPrsSnkOn,           /* our VBUS on as the new source */
  UsbPdVconnSwap,          /* VCONN_Swap accepted */
  UsbPdBistTestData,
  UsbPdSendRoleSwap,       /* local DR_Swap or PR_Swap awaiting the partner */
  UsbPdStateCount
} USB_PD_STATE;

/* Power and data roles as the message header carries them. */
#define USB_PD_ROLE_SINK   0U
#define USB_PD_ROLE_SOURCE 1U
#define USB_PD_ROLE_UFP    0U
#define USB_PD_ROLE_DFP    1U

/* USB_PD_IO.Vbus results. */
#define USB_PD_VBUS_SAFE0V  0
#define USB_PD_VBUS_PRESENT 1
#define USB_PD_VBUS_BETWEEN 2

/* What the port can do; a swap it cannot do is rejected. */
#define USB_PD_CAN_PR_SWAP    0x01U
#define USB_PD_CAN_DR_TO_DFP  0x02U
#define USB_PD_CAN_DR_TO_UFP  0x04U
#define USB_PD_CAN_VCONN_ON   0x08U
#define USB_PD_CAN_VCONN_OFF  0x10U

/* The new source is waiting for its partner's Rd after changing Rp. */
#define USB_PD_PORT_PENDING 2

/* Status-returning port actions use 0 for success, except SourceVbus can
 * report USB_PD_PORT_PENDING as documented below. Vbus returns a USB_PD_VBUS_*
 * level, SinkTxOk is a nonzero predicate, and the last two callbacks are void. */
typedef struct {
  void *Context;
  int (*ReadTcpc)(void *Context, uint8_t Register, uint8_t Length, uint8_t *Bytes);
  int (*WriteTcpc)(void *Context, uint8_t Register, uint8_t Length, const uint8_t *Bytes);
  /* RECEIVE_DETECT: 0 or USB_PD_RX_*. */
  int (*SetRx)(void *Context, uint8_t Rx);
  /* MESSAGE_HEADER_INFO roles for the GoodCRC the TCPC sends. */
  int (*SetRoles)(void *Context, uint8_t PowerRole, uint8_t DataRole);
  /* Our VBUS source (the boost), and VCONN on the pin the plug leaves.
   * During PR_Swap, SourceVbus can return USB_PD_PORT_PENDING before boost. */
  int (*SourceVbus)(void *Context, int On);
  int (*Vconn)(void *Context, int On);
  /* Rp (source) or Rd (sink) on the attached CC pin, for PR_Swap. */
  int (*Present)(void *Context, uint8_t PowerRole);
  /* USB_PD_VBUS_*. */
  int (*Vbus)(void *Context);
  /* Optional. As a source, Rp 3.0 A (Ok nonzero: the stock level once a
   * contract is in place, SinkTxOk for PD 3.0) or Rp 1.5 A (SinkTxNG, PD 3.0
   * collision avoidance); as a sink, whether the source shows SinkTxOk.
   * Without SetSinkTx this port keeps its Type-C Rp, so a PD 3.0 sink does
   * not start messages; without SinkTxOk this port as a sink starts messages
   * only to a PD 2.0 source. */
  int (*SetSinkTx)(void *Context, int Ok);
  int (*SinkTxOk)(void *Context);
  /* Optional. The input the sink may draw: a contract, 5 V 500 mA during a
   * Hard Reset, 0 mA while a power role swap takes VBUS away, and 0 mV when
   * PD sets no limit (Type-C current applies). */
  void (*SinkInput)(void *Context, uint32_t MilliVolts, uint32_t MilliAmps);
  /* Optional. Error recovery: the Type-C machine detaches and attaches. */
  void (*ErrorRecovery)(void *Context);
} USB_PD_IO;

/* What the sink may request (the charger owner's QuerySinkPolicy, or the
 * default USB budget while there is none). */
typedef struct {
  uint32_t MinMilliVolts, MaxMilliVolts, MaxMilliAmps, MaxMilliWatts;
} USB_PD_SINK_LIMITS;

#define USB_PD_DEFAULT_SINK_LIMITS {5000U, 5000U, 500U, 2500U}

typedef struct {
  uint8_t Valid;           /* an explicit contract */
  uint8_t Position;        /* object position, from 1 */
  uint8_t PowerRole;       /* our role in it */
  uint8_t Revision;        /* header revision: 1 PD 2.0, 2 PD 3.0 */
  uint32_t Pdo;            /* the source PDO it selects */
  uint32_t Rdo;
  uint32_t MilliVolts, MilliAmps;
} USB_PD_CONTRACT;

/* Replies from Ready that wait for their GoodCRC. Nothing follows Message; the
 * port's roles change after the last two. */
enum { UsbPdReplyNone = 0, UsbPdReplyMessage, UsbPdReplyVconnSwap, UsbPdReplySoftReset,
       UsbPdReplyDrSwap, UsbPdReplyPrSwap };

typedef enum {
  UsbPdDataRoleSwap = 1,
  UsbPdPowerRoleSwap
} USB_PD_SWAP_KIND;

typedef enum {
  UsbPdSwapIdle = 0,
  UsbPdSwapPending,
  UsbPdSwapSucceeded,
  UsbPdSwapFailed
} USB_PD_SWAP_RESULT;

typedef struct {
  USB_PD_IO Io;
  uint32_t Caps;            /* USB_PD_CAN_* */
  USB_PD_SINK_LIMITS Limits;
  USB_PD_STATE State;
  uint8_t Entered;          /* the state's entry ran */
  uint8_t Step;             /* sub-step of the current state */
  uint8_t Reply;            /* UsbPdReply* */
  uint8_t SwapResult;       /* USB_PD_SWAP_RESULT, retained until the next request */
  uint8_t SwapKind, SwapRole; /* USB_PD_SWAP_KIND, requested role */
  uint8_t DataRoleFixed, PowerRoleFixed; /* selected by the OS for this attachment */
  uint8_t PowerRole, DataRole, VconnOn, Revision;
  uint8_t Connected;        /* the partner spoke PD since attach */
  uint8_t TxPending, TxResult, TxSop;  /* result: 0 none, 1 ok, 2 failed, 3 discarded */
  uint8_t TxId[3], RxId[3]; /* per SOP*, RxId 0xFF before the first */
  uint8_t CapsCount, HardResetCount, DiscoverCount;
  uint8_t CableDone, IdentityDone, SvidsDone, Svids;
  uint8_t RetryRequest;     /* a Wait answered the last Request */
  uint8_t SinkTx;           /* as a PD 3.0 source: SinkTxOk shown */
  uint8_t RxNow;            /* RECEIVE_DETECT last set */
  uint8_t VconnDefault;     /* VCONN goes back on after a Hard Reset */
  uint8_t CapMismatch;      /* stock cap_miss_match */
  /* Set after UsbPdStart for the attach found when the driver started. The
   * boot loader answers no PD, so this source has spent its nCapsCount
   * capabilities, and the T70's charger answers a Hard Reset with one 5 V
   * PDO of five. Attaching again (Type-C error recovery) replaces the first
   * Hard Reset, once, and brings them all back. */
  uint8_t SilentSource;
  uint32_t Deadline, NoResponseAt, TxSentAt, DiscoverAt, RetryAt, SinkTxAt;
  uint32_t Now, SwapQueueDeadline, PowerSwapDeadline;
  /* The message received this step, if any. */
  uint8_t RxValid, RxSop, RxCount;
  uint16_t RxHeader;
  uint32_t Rx[USB_PD_MAX_OBJECTS];
  /* The partner's last Source_Capabilities and our Request. */
  uint8_t SourceCount;
  uint32_t SourcePdos[USB_PD_MAX_OBJECTS];
  uint32_t Request, RequestMv, RequestMa;
  USB_PD_CONTRACT Contract;
  /* Discovery results. */
  uint32_t PartnerId[3], CableId[3];
  uint16_t Svid[USB_PD_MAX_SVIDS];
  /* Record. */
  uint32_t Starts, HardResetsSent, HardResetsReceived, SoftResets, CapsSent, Contracts;
  uint32_t TxFailed, TxDiscarded, ProtocolErrors, Swaps, IoErrors, Recoveries;
  uint32_t LastError;       /* state << 24 | reason << 16 | detail */
  uint32_t History[USB_PD_HISTORY]; /* out << 31 | frame << 28 | header */
  uint32_t HistoryCount;
  /* The Hard Reset that began the last run of them, sent or received:
   * HardResetAt = the state it left << 24 | received << 16 | valid (bit 15)
   * | the Hard Reset count then (a sent one counts itself);
   * HardResetError = LastError then, and
   * HardResetHistory = History then, oldest first. The reset and the
   * recovery after it overwrite LastError and History. */
  uint32_t HardResetAt, HardResetError;
  uint32_t HardResetHistory[USB_PD_HISTORY];
} USB_PD;

/* Why LastError was set (bits 23:16). */
enum {
  UsbPdErrNone = 0, UsbPdErrIo, UsbPdErrTxFailed, UsbPdErrTimeout, UsbPdErrUnexpected,
  UsbPdErrHardReset, UsbPdErrPort, UsbPdErrRequest, UsbPdErrNoResponse
};

/* History frame for a Hard Reset. */
#define USB_PD_FRAME_HARD_RESET 5U

void UsbPdInitialize(USB_PD *Pd, const USB_PD_IO *Io);

/* Attach: start as source (VCONN on or off) or as sink with the
 * USB_PD_CAN_* the port has. A source starts as DFP, a sink as UFP. */
void UsbPdStart(USB_PD *Pd, uint8_t PowerRole, uint8_t VconnOn, uint32_t Caps, uint32_t NowMs);

/* Detach or D0 exit: forget the partner. No register is touched. */
void UsbPdStop(USB_PD *Pd);

/* One step: alerts, a received message, the state's timers. Returns the
 * delay before the next step. */
uint32_t UsbPdStep(USB_PD *Pd, uint32_t NowMs);

/* New sink limits; a sink in a contract asks again within them. */
void UsbPdSetSinkLimits(USB_PD *Pd, const USB_PD_SINK_LIMITS *Limits);

/* Stock pd_dpm_snk_evaluate_caps with charging policy 0x31 (MAX_POWER,
 * PREFER_LOW_VOLTAGE, IGNORE_MISMATCH_CURR) over the stock sink PDOs within
 * Limits: the RDO, or 0 when no object fits. */
uint32_t UsbPdSelectSource(const USB_PD_SINK_LIMITS *Limits, const uint32_t *Pdos,
                           uint8_t Count, uint32_t *MilliVolts, uint32_t *MilliAmps);

/* A Hard Reset or a power role swap moves VBUS without a detach. */
int UsbPdHoldsVbus(const USB_PD *Pd);
int UsbPdPowerSwapInProgress(const USB_PD *Pd);

int UsbPdActive(const USB_PD *Pd);
int UsbPdSinkHasData(const USB_PD *Pd);

/* Queue an OS request under the Type-C worker's lock. This does no I/O.
 * UsbPdStep reports the result in SwapResult; detach also terminates it. */
int UsbPdRequestRoleSwap(USB_PD *Pd, USB_PD_SWAP_KIND Kind, uint8_t Role, uint32_t NowMs);

#endif
