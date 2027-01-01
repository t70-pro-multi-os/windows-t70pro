/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * MBIM 1.0 function emulation over the modem's AT port.
 *
 * The MBBCx client hands host fragments to MbimCoreSubmitFragment and pulls
 * device fragments with MbimCoreFetchResponse. Requests are answered from
 * cached state or by running AT commands through AtEngine. Bytes from the
 * modem's AT channel go to MbimCoreAtReceive; the boot layer reports the
 * modem state with MbimCoreSetModemState. MbimCoreTick drives every time
 * limit: call it every few milliseconds from MbimModemBooting on.
 *
 * Every entry point must be called under one lock at PASSIVE_LEVEL. Io
 * callbacks run with that lock held and must not call back into the core:
 * record the event and act on it after releasing the lock.
 */
#ifndef MTK_WWAN_MBIM_CORE_H
#define MTK_WWAN_MBIM_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "AtEngine.h"
#include "SimIo.h"

#define MBIM_CORE_MIN_CONTROL_TRANSFER 64U
#define MBIM_CORE_MAX_CONTROL_TRANSFER 4096U
#define MBIM_CORE_REASSEMBLY_BYTES 4096U
#define MBIM_CORE_BUILD_BYTES 16384U
#define MBIM_CORE_OUT_QUEUE_BYTES 32768U
#define MBIM_CORE_INDICATION_HEADROOM 4096U
#define MBIM_CORE_PENDING_COMMANDS 8U
#define MBIM_CORE_MAX_SESSIONS 8U
#define MBIM_CORE_SMS_RECORDS 64U
#define MBIM_CORE_SMS_PDU_BYTES 200U
#define MBIM_CORE_PROVIDERS 16U
#define MBIM_CORE_MAX_DNS 2U
#define MBIM_CORE_AIDS 2U /* an IPv4v6 request can end in one bearer each */
#define MBIM_CORE_ATTACH_CONTEXTS 3U /* home, partner, non-partner network */
#define MBIM_CORE_PROVISIONED_CONTEXTS 8U
#define MBIM_CORE_SERVICES 3U
#define MBIM_CORE_TASKS 32U
/* Keep room to release every tracked PDN and an interrupted APN edit. */
#define MBIM_CORE_RELEASE_TASKS (MBIM_CORE_MAX_SESSIONS * MBIM_CORE_AIDS + 1U)
#define MBIM_CORE_FRAGMENT_TIMEOUT_MS 1250U

/* gsm0710muxd waits this long for "+EIND: 128", then tries "AT" twice. */
#define MBIM_CORE_MODEM_READY_WAIT_MS 10000U
#define MBIM_CORE_SYNC_ATTEMPTS 2U
/* libmtk-ril.so repeats AT+CPIN? while the SIM is busy (+CME ERROR: 14). */
#define MBIM_CORE_SIM_BUSY_MS 200U
#define MBIM_CORE_SIM_BUSY_TRIES 30U
/* MbbCx.sys waits 10 s for the first DEVICE_CAPS and drops the adapter
   without it. */
#define MBIM_CORE_CAPS_WAIT_MS 8000U
/* Bound the wait for subscriber readiness, RF and packet registration. */
#define MBIM_CORE_CONNECT_WAIT_MS 20000U
/* "MB miniport driver performance requirements": PDP activation. */
#define MBIM_CORE_INTERFACE_WAIT_MS 10000U

typedef enum {
  MbimModemOff = 0,
  MbimModemBooting,
  MbimModemReady,
  MbimModemFailed
} MBIM_CORE_MODEM_STATE;

typedef enum {
  MbimCoreOk = 0,
  MbimCoreInvalid,
  MbimCoreEmpty,
  MbimCoreBufferTooSmall
} MBIM_CORE_RESULT;

/* The commands the core sends; mAt in MbimCore.c has their text. The values
   are recorded in MBIM_CORE_SNAPSHOT: append, never renumber. */
typedef enum {
  MbimAtNone = 0,
  MbimAtSync,
  MbimAtResetProfile,
  MbimAtEchoOff,
  MbimAtErrorNumeric,
  MbimAtImei,
  MbimAtFirmware,
  MbimAtEventIndicators,
  MbimAtSimEvents,
  MbimAtProtocols,
  MbimAtBootMode,
  MbimAtCsReport,
  MbimAtPsReport,
  MbimAtContextEvents,
  MbimAtSignalReport,
  MbimAtDataAllow,
  MbimAtRadioOn,
  MbimAtRadioOff,
  MbimAtRadioQuery,
  MbimAtPinQuery,
  MbimAtPinEnter,
  MbimAtPinUnblock,
  MbimAtPinRetries,
  MbimAtFacilityLock,
  MbimAtFacilityQuery,
  MbimAtPinChange,
  MbimAtImsi,
  MbimAtIccid,
  MbimAtOwnNumbers,
  MbimAtSimAd,
  MbimAtSimSpn,
  MbimAtCsQuery,
  MbimAtPsQuery,
  MbimAtCopsNumeric,
  MbimAtCopsLong,
  MbimAtCopsQuery,
  MbimAtCopsAuto,
  MbimAtCopsManual,
  MbimAtCopsScan,
  MbimAtAttachQuery,
  MbimAtAttachSet,
  MbimAtSignal,
  MbimAtAccessLock,
  MbimAtAccessClear,
  MbimAtAccessName,
  MbimAtAccessParameters,
  MbimAtContextActivate,
  MbimAtContextDeactivate,
  MbimAtContextConfirm,
  MbimAtContextCause,
  MbimAtInterfaceUp,
  MbimAtInterfaceDown,
  MbimAtInterfaceInfo,
  MbimAtContextRead,
  MbimAtSmsPduMode,
  MbimAtSmsIndications,
  MbimAtSmsStorageSelect,
  MbimAtSmsStorage,
  MbimAtSmscQuery,
  MbimAtSmscSet,
  MbimAtSmsList,
  MbimAtSmsReadIndex,
  MbimAtSmsSend,
  MbimAtSmsDeleteIndex,
  MbimAtSmsDeleteFlag,
  MbimAtAttachEvents,
  MbimAtDataSim,
  MbimAtDataSettings,
  MbimAtAttachAccess,
  MbimAtCallerId,
  MbimAtImsReport,
  MbimAtImsQuery,
  MbimAtCallListExtended,
  MbimAtCallList,
  MbimAtDial,
  MbimAtAnswer,
  MbimAtReject,
  MbimAtRelease,
  MbimAtBothOn,
  MbimAtSelectData,
  MbimAtDenyData,
  MbimAtPowerOnCheck,
  MbimAtRadioMask,
  MbimAtCount
} MBIM_AT_ID;

typedef struct {
  uint32_t MaxControlTransfer; /* device limit, 64..4096 */
  uint32_t MaxSessions;        /* 1..MBIM_CORE_MAX_SESSIONS */
  uint32_t DefaultMtu;         /* reported when the modem gives none; 0 = none */
  const char *HardwareInfo;
  /* The host switched the radio off: OID_WWAN_RADIO_STATE has the driver
     keep that across restarts. RadioWanted in the snapshot says it. */
  bool RadioOff;
  bool BlockHostIms; /* Diagnostic switch for host IMS data activations. */
} MBIM_CORE_CONFIG;

typedef struct {
  bool Present;
  uint8_t Address[4];
  uint32_t PrefixLength;
  uint32_t DnsCount;
  uint8_t Dns[MBIM_CORE_MAX_DNS][4];
  uint32_t Mtu; /* 0 = unknown */
} MBIM_CORE_IPV4;

typedef struct {
  bool Present;
  uint8_t Address[16];
  uint32_t PrefixLength;
  uint32_t DnsCount;
  uint8_t Dns[MBIM_CORE_MAX_DNS][16];
  uint32_t Mtu;
} MBIM_CORE_IPV6;

typedef struct {
  uint32_t SessionId;
  uint32_t Interface; /* ccmni index, the DPMAIF channel in both directions */
  uint32_t IpType;    /* MBIM_CONTEXT_IP_TYPE_* actually obtained */
  MBIM_CORE_IPV4 V4;
  MBIM_CORE_IPV6 V6;
} MBIM_CORE_IP_INFO;

typedef struct {
  uint32_t InDiscards;
  uint32_t InErrors;
  uint64_t InOctets;
  uint64_t InPackets;
  uint64_t OutOctets;
  uint64_t OutPackets;
  uint32_t OutErrors;
  uint32_t OutDiscards;
} MBIM_CORE_PACKET_STATS;

typedef struct {
  void *Context;
  /* AT bytes for the modem (CCCI_UART2_TX); copy and queue, do not block. */
  bool (*AtWrite)(void *Context, const uint8_t *Data, size_t Length);
  /* The response queue went from empty to non-empty: signal
     MbbDeviceResponseAvailable after releasing the lock. */
  void (*ResponseAvailable)(void *Context);
  /* A data session came up (Info valid) or went down (Info NULL). */
  void (*DataSessionChanged)(void *Context, uint32_t SessionId, bool Up,
                             const MBIM_CORE_IP_INFO *Info);
  /* Fill packet counters; NULL answers zeros. */
  void (*GetPacketStatistics)(void *Context, MBIM_CORE_PACKET_STATS *Stats);
} MBIM_CORE_IO;

/* What an activation asks for. */
typedef struct {
  uint8_t ContextType[16];
  uint32_t IpType; /* MBIM_CONTEXT_IP_TYPE_* */
  uint32_t Auth;   /* MBIM_AUTH_PROTOCOL_* */
  char Apn[101];
  char User[65];
  char Password[65];
} MBIM_CORE_ACCESS;

/* The access point of the LTE attach on one kind of network. */
typedef struct {
  uint32_t Source; /* MBIM_CONTEXT_SOURCE_*, as the host gave it */
  MBIM_CORE_ACCESS Access;
} MBIM_CORE_ATTACH;

/* A SIM-scoped provisioned APN context (MBIM_CID_PROVISIONED_CONTEXTS). */
typedef struct {
  bool InUse;
  bool Auto; /* seeded from carrier/attach defaults; replaceable by +EIAREG */
  uint32_t ContextId;
  char ProviderId[8];
  MBIM_CORE_ACCESS Access;
} MBIM_CORE_PROVISIONED;

typedef struct {
  uint32_t TransactionId;
  uint32_t AppTicket; /* local SMS request, never an MBIM transaction */
  uint32_t Routine;
  uint32_t SimGeneration;
  uint32_t Service; /* 0 basic connect, 1 SMS, 2 basic connect extensions */
  uint32_t Cid;
  uint32_t CommandType;
  uint64_t DueMs; /* caps/SMS deadline, or nonzero for a deferred CONNECT */
  union {
    struct {
      uint32_t State;
    } Radio;
    struct {
      uint32_t Type;
      uint32_t Operation;
      char Pin[17];
      char NewPin[17];
    } Pin;
    struct {
      uint32_t Action;
      char ProviderId[8];
    } Register;
    struct {
      uint32_t Action;
    } Packet;
    struct {
      uint32_t SessionId;
      MBIM_CORE_ACCESS Access;
      bool WaitForSubscriber; /* CONNECT arrived during initial readiness */
    } Connect;
    struct {
      MBIM_CORE_ATTACH Contexts[MBIM_CORE_ATTACH_CONTEXTS];
    } Attach;
    struct {
      uint32_t Flag;
      uint32_t Index;
    } Sms;
    struct {
      uint32_t TpduLength;
      char Hex[AT_ENGINE_MAX_PAYLOAD];
    } SmsSend;
    struct {
      char Address[24];
      uint32_t Type;
    } Smsc;
  } P;
} MBIM_CORE_COMMAND;

typedef struct {
  uint32_t AtIndex;
  uint32_t Status;
  uint32_t PduLength;
  uint8_t Pdu[MBIM_CORE_SMS_PDU_BYTES];
} MBIM_CORE_SMS_RECORD;

typedef struct {
  char Id[8];
  char Name[41];
  uint32_t Stat;
} MBIM_CORE_PROVIDER;

/* +EREG (CS) and +EGREG (PS). */
typedef struct {
  uint32_t Stat;        /* TS 27.007 <stat>; 0xFF unknown */
  uint32_t Act;         /* the modem's access-technology bits */
  uint32_t RejectCause; /* TS 24.008; 0 none */
} MBIM_CORE_REGISTRATION;

typedef struct {
  uint32_t State; /* MBIM_ACTIVATION_STATE_* */
  uint32_t NwError;
  MBIM_CORE_ACCESS Access;
  uint32_t AidCount;
  uint32_t Aids[MBIM_CORE_AIDS]; /* the modem's PDN ids */
  uint32_t InterfaceId;          /* the modem's network interface id */
  MBIM_CORE_IP_INFO Ip;
} MBIM_CORE_SESSION;

/* An AT command the modem is owed without a host request. */
typedef struct {
  uint32_t AtId;
  uint32_t Args[2];
} MBIM_CORE_TASK;

typedef struct {
  uint32_t Routine;
  uint32_t Step;
  uint32_t SimGeneration;
  bool InFlight;
  bool HasCommand;
  MBIM_CORE_COMMAND Command;
  uint32_t AtId;
  uint32_t Tag;
  AT_RESULT Result;
  uint32_t Error;
  bool GotLine;
  uint32_t FinalStatus;
  uint32_t Index;
  uint32_t Aux;   /* what the command is about: SMS index, aid */
  uint32_t Cause; /* of a refusal, as the modem or the network gives it */
  uint64_t WaitUntil; /* the step runs then, or after the next modem event */
  uint64_t Deadline;
  bool AccessLocked; /* +EAPNLOCK=1 is in force */
  bool InterfaceUp;  /* since the operation started */
  bool SmsHeaderPending;
  uint32_t SmsHeaderIndex;
  uint32_t SmsHeaderStatus;
  uint32_t SmsReference;
  /* A list or IMS response is tentative until its final OK. */
  uint32_t QuerySmsUsed;
  uint32_t QuerySmsTotal;
  uint32_t QueryIms;
  uint32_t QueryCallId;
  uint32_t QueryCallState;
  uint32_t PreviousCallState;
  bool QueryInvalid;
  bool Superseded; /* a more recent call or IMS event won */
  uint32_t InterfaceId;
  MBIM_CORE_IP_INFO Ip;
} MBIM_CORE_OP;

/* Startup milestones are retained across a fault, without response text. */
enum {
  MbimInitReadyUrc = 1U,
  MbimInitDeviceIdRead = 2U,
  MbimInitFirmwareQueryDone = 4U,
  MbimInitFirmwareRead = 8U,
  MbimInitCapsDeadline = 16U,
  MbimInitCompleted = 32U
};

/* Per physical slot, reset at the next display-off transition. */
enum {
  MbimStandbyDisplayOff = 1U,
  MbimStandbyRegisteredAtEntry = 2U,
  MbimStandbyDataAtEntry = 4U,
  MbimStandbyHostRadioOff = 8U,
  MbimStandbyRegistrationLost = 16U,
  MbimStandbySessionEnded = 32U
};

/* For the registry. The field order is the record format: append only. */
typedef struct {
  uint32_t ModemState;     /* MBIM_CORE_MODEM_STATE */
  uint32_t InitDone;       /* the modem took the start-up commands */
  uint32_t InitFailures;   /* rounds in which it did not answer "AT" */
  uint32_t ReadyState;     /* MBIM_SUBSCRIBER_READY_* */
  uint32_t RadioOn;
  uint32_t RegisterState;  /* MBIM_REGISTER_STATE_* */
  uint32_t PacketState;    /* MBIM_PACKET_SERVICE_STATE_* */
  uint32_t SessionsUp;     /* bit per MBIM session */
  uint32_t AtTimeouts;
  uint32_t FailedAtId;     /* last command that failed: MBIM_AT_ID */
  uint32_t FailedAtResult; /* AT_RESULT */
  uint32_t FailedAtError;  /* +CME/+CMS number */
  uint32_t ConnectAtId;    /* where the last activation failed */
  uint32_t ConnectResult;
  uint32_t ConnectError;
  uint32_t ConnectCause;   /* from +EPDN */
  uint32_t RadioWanted;    /* last accepted software radio preference */
  uint32_t RejectCause;    /* TS 24.008, of the last registration attempt */
  uint32_t AttachAccess;   /* the modem took the LTE attach access point */
  uint32_t LastInitAtId; /* MBIM_AT_ID, zero before the first AT command */
  uint32_t InitFlags;
  uint32_t DataSlot, SlotCount, SimState[2], Registered[2], SwitchError;
  uint32_t HostImsBlockEnabled;
  uint32_t HostImsBlocks; /* Rejected host IMS activations, across executors. */
  /* Milliseconds from AT transport readiness to each first milestone. */
  uint32_t InitElapsedMs, SubscriberElapsedMs, RegistrationElapsedMs;
  uint32_t Standby[SIM_COUNT];
  /* Append-only. No command bodies, SIM identifiers or network names. */
  uint32_t RecoveryPhase; /* 0 normal, 1 checking RF, 2 awaiting packet registration */
  uint32_t FailedRadioOff, ActivationBlocked, IncompletePin;
  uint32_t PinFromEvent, PinNoLine, PinUnparsed, SimNoticesMerged, EmptySubscriber;
  uint32_t EarlyOk, Realigned, RegistrationReadbacks;
  uint32_t ActivationDeferred, DeferredActivationStarted;
} MBIM_CORE_SNAPSHOT;

typedef struct {
  uint32_t Ticket, Owner, State, Error, Count;
  uint64_t Expire;
  MBIM_CORE_SMS_RECORD Records[MBIM_CORE_SMS_RECORDS];
} MBIM_APP_SMS;

struct _MBIM_ROUTES;
typedef struct {
  struct _MBIM_ROUTES *Routes;
  uint32_t Slot, ExecutorIndex, LineGeneration, LastSmsIndex;
  uint64_t FlashUntil;
  MBIM_CORE_SMS_RECORD Flash;
  MBIM_APP_SMS Inbox;
  MBIM_CORE_CONFIG Config;
  MBIM_CORE_IO Io;
  AT_ENGINE At;
  AT_ENGINE Notifications; /* separate URC DLCI, with its own partial lines */
  uint64_t Now;
  uint32_t AtSeq;

  /* Host link. */
  bool Opened;
  uint32_t IdleHint; /* Windows executor preference moves with the host link. */
  uint32_t Mct;
  bool ReasmActive;
  uint32_t ReasmTid;
  uint32_t ReasmTotal;
  uint32_t ReasmNext;
  size_t ReasmLength;
  uint64_t ReasmDeadline;
  uint8_t Reasm[MBIM_CORE_REASSEMBLY_BYTES];
  uint8_t Build[MBIM_CORE_BUILD_BYTES];
  uint8_t Out[MBIM_CORE_OUT_QUEUE_BYTES];
  size_t OutUsed;
  uint32_t OutFragment;
  uint32_t OutChunkBytes; /* fixed when fragment zero of the current response is fetched */
  bool SubscribeAll;
  bool SubscribeServiceAll[MBIM_CORE_SERVICES];
  uint32_t SubscribeMask[MBIM_CORE_SERVICES];

  /* Commands and work. */
  MBIM_CORE_COMMAND Pending[MBIM_CORE_PENDING_COMMANDS]; /* in arrival order */
  uint32_t PendingCount;
  MBIM_CORE_OP Op;
  uint32_t Jobs;
  MBIM_CORE_TASK Tasks[MBIM_CORE_TASKS + MBIM_CORE_RELEASE_TASKS]; /* in arrival order */
  uint32_t TaskCount;
  uint32_t ModemState;
  bool InitPending;
  bool InitDone;
  bool DataSetupPending; /* refresh only on a host activation of this slot */
  uint64_t InitAt, InitStartedAt;
  bool ModemReadyUrc; /* "+EIND: 128" since the modem started */

  /* Device. */
  char Imei[24];
  char Firmware[64];
  bool SwRadioOn;
  bool DesiredRadioOn;  /* newest request, including one in flight */
  bool AcceptedRadioOn; /* last accepted Windows preference */
  bool StandbyDataInterrupted; /* a screen-off radio request ended data */
  uint32_t RecoveryTries;
  uint64_t RecoveryAt;

  /* SIM. */
  bool SimAbsent;
  bool TransportDown; /* the slot's CMUX pipes are being reopened */
  uint32_t SimGeneration;
  uint32_t SimBusyTries, SimTimeoutTries;
  uint64_t SimNoticeQuietUntil;
  uint64_t SubscriberAt; /* next try after SIM busy or no reply; 0 = none */
  uint32_t Cpin;
  uint32_t ReadyState;
  uint32_t IndicatedReadyState;
  char Imsi[17];
  char Iccid[24];
  char Numbers[2][24];
  uint32_t NumberCount;
  uint32_t Retries[4]; /* PIN1, PIN2, PUK1, PUK2 */
  bool Pin1Enabled;
  bool Pin1Known;
  uint32_t MncLength;
  char Spn[33];

  /* Network. */
  MBIM_CORE_REGISTRATION Reg[2];
  uint32_t CopsMode;
  char ProviderId[8];
  char ProviderName[41];
  char ManualProviderId[8]; /* of the last manual registration */
  uint32_t AttachState;     /* 0 detached, 1 attached, 0xFF unknown */
  uint32_t IndicatedRegisterState;
  uint32_t IndicatedDataClass;
  char IndicatedProviderId[8];
  uint32_t IndicatedPacketState;
  uint32_t IndicatedPacketClass;
  bool RegisterNoticePending;
  bool PacketNoticePending;
  uint32_t Rssi;           /* coded like +CSQ: 0..31, 99 unknown */
  uint32_t ErrorRate;      /* 0..7, 99 unknown */
  uint32_t SignalInterval; /* seconds */
  uint32_t RssiThreshold;
  uint32_t ErrorRateThreshold;
  uint32_t IndicatedRssi;
  uint32_t IndicatedErrorRate;
  uint64_t LastSignalIndication;
  uint64_t SignalAt; /* a change waits for the interval; 0 = none */
  uint32_t Standby; /* display state and events on this physical slot */
  MBIM_CORE_PROVIDER Providers[MBIM_CORE_PROVIDERS];
  uint32_t ProviderCount;

  /* LTE attach. */
  MBIM_CORE_ATTACH Attach[MBIM_CORE_ATTACH_CONTEXTS]; /* by roaming condition */
  char AttachImsi[17];      /* whose they are */
  uint32_t AttachRoaming;   /* the current condition */
  MBIM_CORE_ACCESS LteAccess; /* of the last attach */
  bool LteChanged;            /* not yet indicated */
  bool IndicatedLte;

  /* Provisioned contexts (SIM-scoped). */
  MBIM_CORE_PROVISIONED Provisioned[MBIM_CORE_PROVISIONED_CONTEXTS];
  char ProvisionedImsi[17];
  bool ProvisionedModified; /* host explicitly modified/deleted via Set */

  /* Data. */
  MBIM_CORE_SESSION Sessions[MBIM_CORE_MAX_SESSIONS];

  /* Single-call control, private to the locked phone interface. */
  MDM_PHONE_STATUS Phone;
  uint32_t CallId;
  uint32_t CallEpoch; /* independent of changing SMS and IMS indications */
  uint64_t VoiceValidUntil; /* last unambiguous active modem list, plus grace */
  bool UseClcc; /* CLCCS unsupported on this modem */
  char QueuedDial[32];
  uint32_t QueuedSequence;
  uint64_t PhoneQueueUntil;
  uint64_t CallCheckAt;

  /* SMS. */
  uint32_t SmsUsed;
  uint32_t SmsTotal;
  bool SmsReady; /* set up: format, events and store */
  bool SmsStorageKnown;
  uint32_t IndicatedSmsStorage;
  char Smsc[24];
  MBIM_CORE_SMS_RECORD SmsRecords[MBIM_CORE_SMS_RECORDS];
  uint32_t SmsRecordCount;

  MBIM_CORE_SNAPSHOT Stats;
} MBIM_CORE;

/* Physical slots keep all subscriber, SMS, IMS and call state. Supports
 * both 1-executor DSSA and 2-executor DSDS (Concurrency=1) under ControlLock. */
typedef struct _MBIM_ROUTES {
  MBIM_CORE *Lines[SIM_COUNT];
  uint32_t Executors, ExecSlot[SIM_COUNT];
  uint32_t Available, DataSlot, LastSlotState[SIM_COUNT][SIM_COUNT], SwitchError;
  uint32_t NextSlot, SwitchGeneration, SwitchStep;
  uint32_t OriginalGeneration, ControlSlot;
  uint64_t SwitchDue;
  bool DualRadio;

  bool HostRequest, Uncertain, SwitchDetachNeeded, SwapExecutors, DataHandover;
  uint32_t RequestExec;
  MBIM_CORE_COMMAND Mapping;
  uint64_t ModemId;
} MBIM_ROUTES;

void MbimLinesInitialize(MBIM_ROUTES *Routes, MBIM_CORE *First, MBIM_CORE *Second, uint64_t ModemId);
void MbimLinesSetExecutors(MBIM_ROUTES *Routes, uint32_t Executors);
MBIM_CORE *MbimLinesExecutor(MBIM_ROUTES *Routes, uint32_t Exec);
uint32_t MbimLinesSlotExecutor(const MBIM_ROUTES *Routes, uint32_t Slot);
void MbimLinesFallbackRaw(MBIM_ROUTES *Routes);
void MbimLinesStatus(const MBIM_ROUTES *Routes, SIM_STATUS *Status);
void MbimLinesUpdate(MBIM_ROUTES *Routes, uint64_t Now);
void MbimLineUrc(MBIM_CORE *Core, const uint8_t *Bytes, size_t Length, uint64_t Now);
bool MbimLinesSelect(MBIM_ROUTES *Routes, SIM_TARGET Target, uint64_t Now);
bool MbimLineSms(MBIM_CORE *Core, uint32_t Owner, const SIM_SMS_REQUEST *Request,
                 SIM_SMS_REPLY *Reply, uint64_t Now);
bool MbimLineCall(MBIM_ROUTES *Routes, const SIM_CALL *Call, uint64_t Now);

void MbimCoreInitialize(MBIM_CORE *Core, const MBIM_CORE_CONFIG *Config,
                        const MBIM_CORE_IO *Io);

/* One host fragment (EvtMbbDeviceSendMbimFragment). */
MBIM_CORE_RESULT MbimCoreSubmitFragment(MBIM_CORE *Core, const void *Data,
                                        size_t Length, uint64_t NowMs);

/*
 * Next device fragment (EvtMbbDeviceReceiveMbimFragment). Capacity is the
 * host buffer; fragments never exceed the negotiated MaxControlTransfer.
 * *More is true when another fragment is waiting: signal
 * MbbDeviceResponseAvailable again after completing this one.
 */
MBIM_CORE_RESULT MbimCoreFetchResponse(MBIM_CORE *Core, void *Buffer,
                                       size_t Capacity, size_t *Length,
                                       bool *More);

/* Bytes from the modem's AT channel (CCCI_UART2_RX). */
void MbimCoreAtReceive(MBIM_CORE *Core, const void *Data, size_t Length,
                       uint64_t NowMs);

/* Reprobe a reopened slot without starting the modem again. */
void MbimLineSetTransport(MBIM_CORE *Core, bool Online, uint64_t NowMs);
/* Display-on after standby allows one check of the host's requested radio state. */
void MbimLineDisplayPower(MBIM_CORE *Core, bool On);

void MbimCoreSetModemState(MBIM_CORE *Core, MBIM_CORE_MODEM_STATE State,
                           uint64_t NowMs);

void MbimCoreTick(MBIM_CORE *Core, uint64_t NowMs);

/* Absolute millisecond time for the next tick, or UINT64_MAX when idle.
 * Returns zero when work is already due at Core->Now. */
uint64_t MbimCoreNextDeadline(const MBIM_CORE *Core);

/* The same lock and time base as MbimCoreTick. True accepts a request for
   asynchronous processing. Observe Pending, Result and State for completion. */
void MbimCorePhoneStatus(const MBIM_CORE *Core, MDM_PHONE_STATUS *Status);
bool MbimCorePhoneRequest(MBIM_CORE *Core, const MDM_PHONE_REQUEST *Request,
                          uint64_t NowMs);

void MbimCoreGetSnapshot(const MBIM_CORE *Core, MBIM_CORE_SNAPSHOT *Snapshot);

#endif
