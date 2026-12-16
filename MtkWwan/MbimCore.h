/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * MBIM 1.0 function emulation over the modem's AT port.
 *
 * The MBBCx client hands host fragments to MbimCoreSubmitFragment and pulls
 * device fragments with MbimCoreFetchResponse. Requests are answered from
 * cached state or by running AT commands through AtEngine. Bytes from the
 * modem's AT channel go to MbimCoreAtReceive; the boot layer reports the
 * modem state with MbimCoreSetModemState; MbimCoreTick drives timeouts and
 * periodic signal polling (call it at MbimCoreNextDeadline).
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

#define MBIM_CORE_MIN_CONTROL_TRANSFER 64U
#define MBIM_CORE_MAX_CONTROL_TRANSFER 4096U
#define MBIM_CORE_REASSEMBLY_BYTES 4096U
#define MBIM_CORE_BUILD_BYTES 12288U
#define MBIM_CORE_OUT_QUEUE_BYTES 32768U
#define MBIM_CORE_INDICATION_HEADROOM 4096U
#define MBIM_CORE_PENDING_COMMANDS 8U
#define MBIM_CORE_MAX_SESSIONS 8U
#define MBIM_CORE_SMS_RECORDS 32U
#define MBIM_CORE_SMS_PDU_BYTES 200U
#define MBIM_CORE_PROVIDERS 16U
#define MBIM_CORE_NEW_SMS_QUEUE 8U
#define MBIM_CORE_MAX_DNS 2U
#define MBIM_CORE_FRAGMENT_TIMEOUT_MS 1250U
#define MBIM_CORE_SUBSCRIBER_RETRY_MS 2000U
#define MBIM_CORE_SUBSCRIBER_RETRIES 15U
#define MBIM_CORE_INIT_RETRY_MS 10000U
#define MBIM_CORE_SIGNAL_HOLDOFF_MS 2000U
#define MBIM_CORE_MODEM_READY_WAIT_MS 10000U
#define MBIM_CORE_SYNC_ATTEMPTS 3U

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

/* AT dialect: one entry per command the core issues. */
typedef enum {
  MbimAtSync = 0,         /* "AT" */
  MbimAtResetProfile,     /* ATZ */
  MbimAtEchoOff,
  MbimAtErrorNumeric,
  MbimAtEventIndicators,  /* +CMER */
  MbimAtTimeZoneReport,   /* +CTZR */
  MbimAtCregEnable,       /* CS registration URCs (+CREG / +EREG) */
  MbimAtCgregEnable,      /* PS registration URCs (+CGREG / +EGREG) */
  MbimAtCeregEnable,      /* EPS registration URCs (+CEREG) */
  MbimAtEventReport,      /* +CGEREP */
  MbimAtSimEvents,        /* +ESIMS */
  MbimAtSignalReport,     /* +ECSQ */
  MbimAtDataAllow,        /* +EDALLOW */
  MbimAtSmsPduMode,
  MbimAtSmsStorageSelect, /* +CPMS= */
  MbimAtSmsIndications,   /* +CNMI */
  MbimAtBootDone,         /* +EBOOT */
  MbimAtImei,
  MbimAtFirmware,
  MbimAtModemVersion,     /* +EMDVER?, firmware fallback */
  MbimAtModel,
  MbimAtRadioQuery,
  MbimAtRadioOn,
  MbimAtRadioOff,
  MbimAtPinQuery,
  MbimAtPinEnter,
  MbimAtPinEnterPuk,
  MbimAtPinRetriesMtk,
  MbimAtPinRetries,
  MbimAtFacilityLock,
  MbimAtFacilityQuery,
  MbimAtPinChange,
  MbimAtImsi,
  MbimAtIccidMtk,
  MbimAtIccid,
  MbimAtIccidSim,
  MbimAtOwnNumbers,
  MbimAtSimAd,
  MbimAtSimSpn,
  MbimAtCregQuery,
  MbimAtCgregQuery,
  MbimAtCeregQuery,
  MbimAtCopsNumeric,
  MbimAtCopsLong,
  MbimAtCopsQuery,
  MbimAtCopsAuto,
  MbimAtCopsManual,
  MbimAtCopsScan,
  MbimAtAttachQuery,
  MbimAtAttachSet,
  MbimAtSignal,
  MbimAtSignalExtended,
  MbimAtContextDefine,
  MbimAtContextAuth,
  MbimAtContextAuthNone,
  MbimAtContextActivate,
  MbimAtContextDeactivate,
  MbimAtDataBind,
  MbimAtContextReadDynamic,
  MbimAtContextMtu,
  MbimAtContextAddress,
  MbimAtSmscQuery,
  MbimAtSmscSet,
  MbimAtSmsStorage,
  MbimAtSmsList,
  MbimAtSmsReadIndex,
  MbimAtSmsSend,
  MbimAtSmsDeleteIndex,
  MbimAtSmsDeleteFlag,
  MbimAtCount
} MBIM_AT_ID;

/*
 * Format: "%u" takes the next number, "%q" the next string and emits it
 * quoted (printable ASCII without '"' or '\\'); "%<n>u"/"%<n>q" take
 * argument n (1-9) so a dialect can reorder or drop arguments; "%%" is '%'.
 * An empty or NULL Format skips the step as if it had answered OK. Prefix is
 * the response prefix ("+CPIN") or NULL for bare answers.
 *
 * Arguments per command (positional):
 *   PinEnter 1 pin; PinEnterPuk 1 puk 2 new pin; FacilityLock 1 facility
 *   2 mode 3 pin; FacilityQuery 1 facility; PinChange 1 facility 2 old 3 new;
 *   CopsManual 1 plmn; AttachSet 1 state; SmscSet 1 address 2 type;
 *   SmsList 1 stat; SmsReadIndex/SmsDeleteIndex 1 index;
 *   SmsDeleteFlag 1 flag; SmsSend 1 TPDU length 2 PDU hex (a format that
 *   uses %2 sends the PDU inline, otherwise it follows the "> " prompt);
 *   context commands 1 cid/interface id 2 PDP type ("IP", "IPV6",
 *   "IPV4V6") 3 APN 4 auth (0 none, 1 PAP, 2 CHAP) 5 user 6 password
 *   7 APN type name ("default") 8 APN type bitmask (1).
 */
typedef struct {
  const char *Format;
  const char *Prefix;
  uint32_t TimeoutMs;
} MBIM_AT_ENTRY;

typedef struct {
  uint32_t MaxControlTransfer; /* device limit, 64..4096 */
  uint32_t MaxSessions;        /* 1..MBIM_CORE_MAX_SESSIONS */
  uint32_t CidBase;            /* PDP context id of session 0 */
  uint32_t DefaultMtu;         /* reported when the modem gives none; 0 = none */
  uint32_t SignalPollMs;       /* 0 = 10000 */
  bool MtkDialect;             /* MediaTek RIL commands (see MbimCore.c) */
  const char *HardwareInfo;    /* used when +CGMM gives nothing */
  const char *DefaultApn;      /* PROVISIONED_CONTEXTS answer; NULL = none */
} MBIM_CORE_CONFIG;

typedef struct {
  bool Present;
  uint8_t Address[4];
  uint32_t PrefixLength;
  bool HasGateway;
  uint8_t Gateway[4];
  uint32_t DnsCount;
  uint8_t Dns[MBIM_CORE_MAX_DNS][4];
  uint32_t Mtu; /* 0 = unknown */
} MBIM_CORE_IPV4;

typedef struct {
  bool Present;
  uint8_t Address[16];
  uint32_t PrefixLength;
  bool HasGateway;
  uint8_t Gateway[16];
  uint32_t DnsCount;
  uint8_t Dns[MBIM_CORE_MAX_DNS][16];
  uint32_t Mtu;
} MBIM_CORE_IPV6;

typedef struct {
  uint32_t SessionId;
  uint32_t Cid;    /* PDP context id; the data plane maps it to a channel */
  uint32_t IpType; /* MBIM_CONTEXT_IP_TYPE_* actually obtained */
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

/* Generic AT access for other modules (call control, IMS). */
typedef struct {
  void *Context;
  /* Intermediate line of the command (prefix match or bare line). */
  void (*Line)(void *Context, uint32_t Tag, const char *Line, size_t Length);
  /* Final result; AtResultAborted when the modem stopped or the core
     could not run the command. */
  void (*Complete)(void *Context, uint32_t Tag, AT_RESULT Result,
                   uint32_t ErrorCode);
} MBIM_CORE_AT_CLIENT;

typedef void (*MBIM_CORE_URC_HOOK)(void *Context, const char *Line,
                                   size_t Length, const char *Pdu,
                                   size_t PduLength);

#define MBIM_CORE_EXTERNAL_COMMANDS 4U

typedef struct {
  MBIM_CORE_AT_CLIENT Client;
  uint32_t Tag;
  uint32_t TimeoutMs;
  char Text[AT_ENGINE_MAX_COMMAND];
  char Prefix[AT_ENGINE_MAX_PREFIX];
  char Payload[AT_ENGINE_MAX_PAYLOAD];
} MBIM_CORE_EXTERNAL;

typedef struct {
  uint32_t TransactionId;
  uint32_t Routine;
  uint32_t SimGeneration;
  uint32_t Service; /* 0 basic connect, 1 SMS */
  uint32_t Cid;
  uint32_t CommandType;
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
      uint32_t Activate;
      uint32_t Auth;
      uint32_t IpType;
      uint8_t ContextType[16];
      char Apn[101];
      char User[65];
      char Password[65];
    } Connect;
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

typedef struct {
  uint32_t State; /* MBIM_ACTIVATION_STATE_* */
  uint32_t IpType;
  uint32_t NwError;
  uint8_t ContextType[16];
  MBIM_CORE_IP_INFO Ip;
} MBIM_CORE_SESSION;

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
  bool Skipped;
  bool GotLine;
  uint32_t FinalStatus;
  uint32_t Index;
  uint32_t Aux;
  bool SmsHeaderPending;
  uint32_t SmsHeaderIndex;
  uint32_t SmsHeaderStatus;
  uint32_t SmsReference;
  MBIM_CORE_IP_INFO Ip;
} MBIM_CORE_OP;

typedef struct {
  uint32_t ModemState;
  uint32_t Opened;
  uint32_t InitDone;
  uint32_t ReadyState;
  uint32_t RegisterState;
  uint32_t PacketState;
  uint32_t RadioOn;
  uint32_t SessionsUp;
  uint32_t CommandsReceived;
  uint32_t ResponsesQueued;
  uint32_t IndicationsQueued;
  uint32_t IndicationsDropped;
  uint32_t ResponsesDegraded;
  uint32_t FunctionErrors;
  uint32_t FragmentsFetched;
  uint32_t Urcs;
  uint32_t AtCommands;
  uint32_t AtTimeouts;
  uint32_t AtFailures;
  uint32_t LastAtId;
  uint32_t LastAtResult;
  uint32_t LastAtError;
  uint32_t LastCid;
  uint32_t LastStatus;
} MBIM_CORE_SNAPSHOT;

typedef struct {
  MBIM_CORE_CONFIG Config;
  MBIM_CORE_IO Io;
  MBIM_AT_ENTRY Dialect[MbimAtCount];
  bool RadioQueryIsBitmap;
  bool RegActIsMtkBitmask;
  bool WaitForModemReadyUrc;
  AT_ENGINE At;
  MBIM_CORE_URC_HOOK UrcHook;
  void *UrcHookContext;
  MBIM_CORE_EXTERNAL External[MBIM_CORE_EXTERNAL_COMMANDS];
  uint32_t ExternalHead;
  uint32_t ExternalCount;
  MBIM_CORE_EXTERNAL ExternalCurrent;
  uint64_t Now;
  uint32_t AtSeq;

  /* Host link. */
  bool Opened;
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
  bool SubscribeServiceAll[2];
  uint32_t SubscribeMask[2];

  /* Commands and work. */
  MBIM_CORE_COMMAND Pending[MBIM_CORE_PENDING_COMMANDS];
  uint32_t PendingHead;
  uint32_t PendingCount;
  MBIM_CORE_OP Op;
  uint32_t Jobs;
  uint32_t ModemState;
  bool InitPending;
  bool InitDone;
  uint32_t InitFailures;
  uint64_t InitRetryAt;
  bool ModemReadyUrc;
  uint64_t SignalPollAt;
  uint64_t SignalHoldoffUntil;
  uint64_t SubscriberRetryAt;
  uint32_t SubscriberRetries;
  uint64_t SmsRetryAt;
  uint32_t SmsRetries;
  uint32_t NewSms[MBIM_CORE_NEW_SMS_QUEUE];
  uint32_t NewSmsCount;

  /* Device. */
  char Imei[24];
  char Firmware[64];
  char Model[64];
  bool SwRadioOn;
  bool DesiredRadioOn;

  /* SIM. */
  bool SimAbsent;
  uint32_t SimGeneration;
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
  uint32_t RegStat[3]; /* CREG, CGREG, CEREG (3GPP values, 0xFF unknown) */
  uint32_t RegAct[3];
  uint32_t RejectCause;
  uint32_t CopsMode;
  char ProviderId[8];
  char ProviderName[41];
  uint32_t AttachState; /* 0 detached, 1 attached, 0xFF unknown */
  uint32_t IndicatedRegisterState;
  uint32_t IndicatedDataClass;
  char IndicatedProviderId[8];
  uint32_t IndicatedPacketState;
  uint32_t CsqRssi;
  uint32_t CsqBer;
  uint32_t Rsrp;
  uint32_t SignalInterval;
  uint32_t RssiThreshold;
  uint32_t ErrorRateThreshold;
  uint32_t IndicatedRssi;
  uint32_t IndicatedErrorRate;
  uint64_t LastSignalIndication;
  uint32_t IdleHint;
  MBIM_CORE_PROVIDER Providers[MBIM_CORE_PROVIDERS];
  uint32_t ProviderCount;

  /* Data. */
  MBIM_CORE_SESSION Sessions[MBIM_CORE_MAX_SESSIONS];

  /* SMS. */
  uint32_t SmsUsed;
  uint32_t SmsTotal;
  bool SmsStorageKnown;
  uint32_t IndicatedSmsStorage;
  char Smsc[24];
  MBIM_CORE_SMS_RECORD SmsRecords[MBIM_CORE_SMS_RECORDS];
  uint32_t SmsRecordCount;
  bool SmsRecordOverflow;

  MBIM_CORE_SNAPSHOT Stats;
} MBIM_CORE;

void MbimCoreInitialize(MBIM_CORE *Core, const MBIM_CORE_CONFIG *Config,
                        const MBIM_CORE_IO *Io);

/* Replace one dialect entry (strings must outlive the core). */
bool MbimCoreSetAtEntry(MBIM_CORE *Core, MBIM_AT_ID Id, const char *Format,
                        const char *Prefix, uint32_t TimeoutMs);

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

void MbimCoreSetModemState(MBIM_CORE *Core, MBIM_CORE_MODEM_STATE State,
                           uint64_t NowMs);

void MbimCoreTick(MBIM_CORE *Core, uint64_t NowMs);

/* Absolute time of the next MbimCoreTick work, or UINT64_MAX. */
uint64_t MbimCoreNextDeadline(const MBIM_CORE *Core);

/*
 * Queue a raw AT command for another module. It runs between MBIM
 * operations on the same AT channel; results arrive through Client (under
 * the caller's lock, from inside a later core call). Fails with
 * MbimCoreBufferTooSmall when the queue is full.
 */
MBIM_CORE_RESULT MbimCoreSubmitAt(MBIM_CORE *Core, const char *Text,
                                  const char *Prefix, const char *Payload,
                                  uint32_t TimeoutMs, uint32_t Tag,
                                  const MBIM_CORE_AT_CLIENT *Client,
                                  uint64_t NowMs);

/* Every URC is passed to Hook before the core handles it. */
void MbimCoreSetUrcHook(MBIM_CORE *Core, MBIM_CORE_URC_HOOK Hook,
                        void *Context);

void MbimCoreGetSnapshot(const MBIM_CORE *Core, MBIM_CORE_SNAPSHOT *Snapshot);

#endif
