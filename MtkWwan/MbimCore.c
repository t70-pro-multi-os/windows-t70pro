/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * MBIM 1.0 function emulation over the modem AT port. See MbimCore.h.
 *
 * One operation runs at a time. An operation is a step machine that issues
 * at most one AT command per step. AtEngine callbacks only record lines and
 * results; Pump() advances the machine afterwards, so nothing recurses and
 * no callback re-enters the engine.
 *
 * The commands, their order and the meaning of the answers follow the stock
 * radio stack in vendor.img: gsm0710muxd (start-up handshake) and
 * libmtk-ril.so (RmcRadioRequestHandler, RmcNetworkRequestHandler,
 * RmcDcCommonReqHandler requestSyncApnTable/activatePdn/updatePdnInformation/
 * confirmPdnUsage, RmcDcReqHandler handleSetInitialAttachApnRequest,
 * NetAgentService). That stack spreads them over CMUX pipes. Here they share
 * one channel, so what the modem waits for during an activation (tasks) goes
 * out between the steps of the activation.
 *
 * SMS stays on the store-and-index model MBIM expects (+CNMI=1,1 with
 * +CMTI and +CMGR) instead of direct delivery with +CNMA acknowledgements.
 */
#include "MbimCore.h"

#include <string.h>

#include "MbimProtocol.h"

#define SVC_BASIC 0U
#define SVC_SMS 1U
#define SVC_EXTENSIONS 2U

#define JOB_SUBSCRIBER 0x01U
#define JOB_SMS_SETUP 0x02U
#define JOB_REGISTRATION 0x04U
#define JOB_SIGNAL 0x08U
#define JOB_ATTACH 0x10U
#define JOB_IMS_QUERY 0x20U
#define JOB_CALL_QUERY 0x40U
#define JOB_RADIO_RESUME 0x80U
#define JOB_INITIAL_REGISTRATION 0x100U
#define JOB_DEFERRED_REGISTRATION 0x200U
#define PHONE_QUEUE_MS 5000U
#define PHONE_DIAL_POLL_MS 2000U
#define PHONE_RING_POLL_MS 6000U

#define REG_CS 0U
#define REG_PS 1U
#define REG_UNKNOWN 0xFFU
#define ATTACH_UNKNOWN 0xFFU
#define AT_INDEX_NONE 0xFFFFFFFFU
#define VALUE_UNKNOWN 0xFFFFFFFFU
#define INTERFACE_NONE 0xFFFFFFFFU
/* NDIS_STATUS_WWAN_SIGNAL_STATE: 5 dB, a coded unit being 2 dB, and 5 s. */
#define RSSI_THRESHOLD_DEFAULT 3U
#define SIGNAL_INTERVAL_DEFAULT 5U

enum {
  RtNone = 0,
  RtInit,
  RtTask,
  RtDeviceCaps,
  RtSubscriber,
  RtRadioQuery,
  RtRadioSet,
  RtRadioResume,
  RtPinQuery,
  RtPinSet,
  RtPinList,
  RtHomeProvider,
  RtVisibleProviders,
  RtRegistration,
  RtRegisterSet,
  RtPacketQuery,
  RtPacketSet,
  RtSignal,
  RtConnect,
  RtDisconnect,
  RtAttach,
  RtAttachSet,
  RtSmsSetup,
  RtSmsConfigQuery,
  RtSmsConfigSet,
  RtSmsRead,
  RtSmsSend,
  RtSmsDelete,
  RtSmsStoreStatus,
  RtPhone,
  RtImsQuery,
  RtCallQuery,
  RtSelectData
};

enum {
  SwitchWaitIdle = 1, SwitchReleaseData, SwitchDetach, SwitchRoute,
  SwitchEnable, SwitchSettings, RestoreDisable, RestoreRoute, RestoreEnable
};

/* Shared step numbers. */
#define STEP_PIN_TAIL 100U
#define STEP_REG_TAIL 200U
#define STEP_PACKET_TAIL 300U
#define STEP_SMS_CONFIG_TAIL 400U
#define STEP_ACCESS 500U

enum {
  CpinUnknown = 0,
  CpinReady,
  CpinNotInserted,
  CpinFailure,
  CpinBusy,
  CpinNoReply,
  CpinError, /* the modem does not say what is wrong with the SIM */
  CpinLockBase = 0x100
};

typedef struct {
  const char *Text;
  uint32_t PinType;
  uint32_t RetryIndex; /* 0 PIN1, 1 PIN2, 2 PUK1, 3 PUK2, 4 none */
  bool SimUsable;      /* the SIM works; the code guards one operation */
} CPIN_CODE;

static const CPIN_CODE mCpinCodes[] = {
    {"SIM PIN", MBIM_PIN_TYPE_PIN1, 0, false},
    {"SIM PUK", MBIM_PIN_TYPE_PUK1, 2, false},
    {"SIM PIN2", MBIM_PIN_TYPE_PIN2, 1, true},
    {"SIM PUK2", MBIM_PIN_TYPE_PUK2, 3, true},
    {"PH-SIM PIN", MBIM_PIN_TYPE_DEVICE_SIM_PIN, 4, false},
    {"PH-FSIM PIN", MBIM_PIN_TYPE_DEVICE_FIRST_SIM_PIN, 4, false},
    {"PH-FSIM PUK", MBIM_PIN_TYPE_DEVICE_FIRST_SIM_PUK, 4, false},
    {"PH-NET PIN", MBIM_PIN_TYPE_NETWORK_PIN, 4, false},
    {"PH-NET PUK", MBIM_PIN_TYPE_NETWORK_PUK, 4, false},
    {"PH-NETSUB PIN", MBIM_PIN_TYPE_NETWORK_SUBSET_PIN, 4, false},
    {"PH-NETSUB PUK", MBIM_PIN_TYPE_NETWORK_SUBSET_PUK, 4, false},
    {"PH-SP PIN", MBIM_PIN_TYPE_SERVICE_PROVIDER_PIN, 4, false},
    {"PH-SP PUK", MBIM_PIN_TYPE_SERVICE_PROVIDER_PUK, 4, false},
    {"PH-CORP PIN", MBIM_PIN_TYPE_CORPORATE_PIN, 4, false},
    {"PH-CORP PUK", MBIM_PIN_TYPE_CORPORATE_PUK, 4, false}};
#define CPIN_CODE_COUNT (sizeof(mCpinCodes) / sizeof(mCpinCodes[0]))

static const uint8_t mContextNone[16] = MBIM_CONTEXT_TYPE_NONE_BYTES;
static const uint8_t mContextInternet[16] = MBIM_CONTEXT_TYPE_INTERNET_BYTES;

static const uint32_t mBasicCids[] = {
    MBIM_CID_DEVICE_CAPS,          MBIM_CID_SUBSCRIBER_READY_STATUS,
    MBIM_CID_RADIO_STATE,          MBIM_CID_PIN,
    MBIM_CID_PIN_LIST,             MBIM_CID_HOME_PROVIDER,
    MBIM_CID_PREFERRED_PROVIDERS,  MBIM_CID_VISIBLE_PROVIDERS,
    MBIM_CID_REGISTER_STATE,       MBIM_CID_PACKET_SERVICE,
    MBIM_CID_SIGNAL_STATE,         MBIM_CID_CONNECT,
    MBIM_CID_PROVISIONED_CONTEXTS, MBIM_CID_IP_CONFIGURATION,
    MBIM_CID_DEVICE_SERVICES,      MBIM_CID_DEVICE_SERVICE_SUBSCRIBE_LIST,
    MBIM_CID_PACKET_STATISTICS,    MBIM_CID_NETWORK_IDLE_HINT,
    MBIM_CID_EMERGENCY_MODE};
static const uint32_t mSmsCids[] = {
    MBIM_CID_SMS_CONFIGURATION, MBIM_CID_SMS_READ, MBIM_CID_SMS_SEND,
    MBIM_CID_SMS_DELETE, MBIM_CID_SMS_MESSAGE_STORE_STATUS};
static const uint32_t mExtensionCids[] = {
    MBIM_CID_LTE_ATTACH_CONFIG, MBIM_CID_LTE_ATTACH_STATUS, MBIM_CID_MS_SYS_CAPS,
    MBIM_CID_MS_DEVICE_CAPS_V2, MBIM_CID_MS_DEVICE_SLOT_MAPPINGS, MBIM_CID_MS_SLOT_INFO_STATUS};

#define CID_LIST(Cids) Cids, (uint32_t)(sizeof(Cids) / sizeof((Cids)[0]))
static const struct {
  uint8_t Uuid[16];
  const uint32_t *Cids;
  uint32_t Count;
} mServices[MBIM_CORE_SERVICES] = {
    [SVC_BASIC] = {MBIM_UUID_BASIC_CONNECT_BYTES, CID_LIST(mBasicCids)},
    [SVC_SMS] = {MBIM_UUID_SMS_BYTES, CID_LIST(mSmsCids)},
    [SVC_EXTENSIONS] = {MBIM_UUID_BASIC_CONNECT_EXTENSIONS_BYTES,
                        CID_LIST(mExtensionCids)}};

typedef struct {
  const char *Format; /* see AtFormat */
  const char *Prefix; /* of the answer; NULL for bare answers */
  uint32_t TimeoutMs;
} AT_ENTRY;

static const AT_ENTRY mAt[MbimAtCount] = {
    [MbimAtSync] = {"AT", NULL, 5000},
    [MbimAtResetProfile] = {"ATZ", NULL, 5000},
    [MbimAtEchoOff] = {"ATE0Q0V1", NULL, 5000},
    [MbimAtErrorNumeric] = {"AT+CMEE=1", NULL, 5000},
    [MbimAtImei] = {"AT+CGSN", "+CGSN", 5000},
    [MbimAtFirmware] = {"AT+CGMR", "+CGMR", 5000},
    [MbimAtEventIndicators] = {"AT+CMER=1,0,0,2,0", NULL, 5000},
    [MbimAtSimEvents] = {"AT+ESIMS=1", NULL, 5000},
    [MbimAtProtocols] = {"AT+ESADM=3", NULL, 5000},  /* both SIM slots */
    [MbimAtBootMode] = {"AT+EBOOT=0", NULL, 5000},   /* no silent reboot */
    [MbimAtCsReport] = {"AT+EREG=3", NULL, 5000},
    [MbimAtPsReport] = {"AT+EGREG=3", NULL, 5000},
    [MbimAtContextEvents] = {"AT+CGEREP=1,0", NULL, 5000},
    [MbimAtSignalReport] = {"AT+ECSQ=1", NULL, 5000},
    [MbimAtBothOn] = {"AT+EFUN=3", NULL, 30000},
    [MbimAtSelectData] = {"AT+EDALLOW=2,%1u", NULL, 5000},
    [MbimAtDenyData] = {"AT+EDALLOW=0", NULL, 5000},
    [MbimAtPowerOnCheck] = {"AT+EPOC", NULL, 5000},
    [MbimAtRadioMask] = {"AT+EFUN=%1u", NULL, 30000},
    [MbimAtDataAllow] = {"AT+EDALLOW=1", NULL, 5000},
    [MbimAtDataSim] = {"AT+EDALLOW=2,1", NULL, 5000}, /* the first SIM */
    /* data on, also while roaming: the host decides about both */
    [MbimAtDataSettings] = {"AT+ECNCFG=1,1,,0", NULL, 5000},
    [MbimAtAttachEvents] = {"AT+EIAREG=1", NULL, 5000},
    [MbimAtRadioOn] = {"AT+EFUN=1", NULL, 30000}, /* bit per SIM slot */
    [MbimAtRadioOff] = {"AT+EFUN=0", NULL, 30000},
    [MbimAtRadioQuery] = {"AT+CFUN?", "+CFUN", 5000},
    [MbimAtPinQuery] = {"AT+CPIN?", "+CPIN", 5000},
    /* 1 PIN */
    [MbimAtPinEnter] = {"AT+CPIN=%1q", NULL, 20000},
    /* 1 PUK1, 2 new PIN1 */
    [MbimAtPinUnblock] = {"AT+EPIN1=%1q,%2q", NULL, 20000},
    [MbimAtPinRetries] = {"AT+EPINC", "+EPINC", 5000},
    /* 1 mode, 2 PIN1 */
    [MbimAtFacilityLock] = {"AT+CLCK=\"SC\",%1u,%2q", "+CLCK", 20000},
    [MbimAtFacilityQuery] = {"AT+CLCK=\"SC\",2", "+CLCK", 5000},
    /* 1 old, 2 new */
    [MbimAtPinChange] = {"AT+CPWD=\"SC\",%1q,%2q", NULL, 20000},
    [MbimAtImsi] = {"AT+CIMI", "+CIMI", 5000},
    [MbimAtIccid] = {"AT+ICCID?", "+ICCID", 5000},
    [MbimAtOwnNumbers] = {"AT+CNUM", "+CNUM", 5000},
    [MbimAtSimAd] = {"AT+CRSM=176,28589,0,0,4", "+CRSM", 5000},
    [MbimAtSimSpn] = {"AT+CRSM=176,28486,0,0,17", "+CRSM", 5000},
    [MbimAtCsQuery] = {"AT+EREG?", "+EREG", 5000},
    [MbimAtPsQuery] = {"AT+EGREG?", "+EGREG", 5000},
    [MbimAtCopsNumeric] = {"AT+COPS=3,2", NULL, 5000},
    [MbimAtCopsLong] = {"AT+COPS=3,0", NULL, 5000},
    [MbimAtCopsQuery] = {"AT+COPS?", "+COPS", 10000},
    [MbimAtCopsAuto] = {"AT+COPS=0", NULL, 180000},
    /* 1 PLMN */
    [MbimAtCopsManual] = {"AT+COPS=1,2,%1q", NULL, 180000},
    [MbimAtCopsScan] = {"AT+COPS=?", "+COPS", 180000},
    [MbimAtAttachQuery] = {"AT+CGATT?", "+CGATT", 5000},
    /* 1 state */
    [MbimAtAttachSet] = {"AT+CGATT=%1u", NULL, 60000},
    [MbimAtSignal] = {"AT+ECSQ", "+ECSQ", 5000},
    /* 1 state */
    [MbimAtAccessLock] = {"AT+EAPNLOCK=%1u", NULL, 5000},
    [MbimAtAccessClear] = {"AT+EAPNSET", "+EAPNSET", 5000},
    /* 1 APN, 2 number, 3 user, 4 password */
    [MbimAtAccessName] = {"AT+EAPNSET=%1q,%2u,%3q,%4q", "+EAPNSET", 5000},
    /* 1 APN, 2 number, 3 type, 4 protocol, 5 authentication */
    [MbimAtAccessParameters] =
        {"AT+EAPNSET=%1q,%2u,\"type=%3s;protocol=%4s;roaming_protocol=%4s;"
         "authtype=%5u;carrier_enabled=1;max_conns=0;max_conns_time=0;"
         "wait_time=0;bearer_bitmask=2147352575;inactive_timer=0\"",
         "+EAPNSET", 5000},
    /* 1 APN, 2 number; for the LTE attach */
    [MbimAtAttachAccess] = {"AT+EIAAPN=%1q,%2u", NULL, 5000},
    /* 1 APN, 2 type, 3 number; the answer is "+CGEV: ME PDN ACT <aid>" */
    [MbimAtContextActivate] = {"AT+EAPNACT=1,%1q,%2q,%3u", "+CGEV", 150000},
    /* 1 aid; the answer is "+CGEV: ME PDN DEACT <aid>" */
    [MbimAtContextDeactivate] = {"AT+EAPNACT=0,%1u,1", "+CGEV", 60000},
    /* 1 what is confirmed, 2 aid */
    [MbimAtContextConfirm] = {"AT+EAPNACT=%1u,%2u", NULL, 5000},
    /* 1 aid */
    [MbimAtContextCause] = {"AT+EPDN=%1u,\"deact_info\"", "+EPDN", 5000},
    /* 1 interface, 2 address type */
    [MbimAtInterfaceUp] = {"AT+EIF=%1u, \"ifst\", \"up\", %2u", NULL, 5000},
    [MbimAtInterfaceDown] = {"AT+EIF=%1u, \"ifst\", \"down\", 0", NULL, 5000},
    /* 1 aid; the modem answers when the interface is up, 20 s at most */
    [MbimAtInterfaceInfo] = {"AT+EPDN=%1u,\"ifst\",20", "+EPDN", 25000},
    [MbimAtContextRead] = {"AT+CGCONTRDP=%1u", "+CGCONTRDP", 5000},
    [MbimAtSmsPduMode] = {"AT+CMGF=0", NULL, 5000},
    [MbimAtSmsIndications] = {"AT+CNMI=1,1,0,0,1", NULL, 5000},
    [MbimAtSmsStorageSelect] = {"AT+CPMS=\"SM\",\"SM\",\"SM\"", "+CPMS", 5000},
    [MbimAtSmsStorage] = {"AT+CPMS?", "+CPMS", 5000},
    [MbimAtSmscQuery] = {"AT+CSCA?", "+CSCA", 5000},
    /* 1 address, 2 type */
    [MbimAtSmscSet] = {"AT+CSCA=%1q,%2u", NULL, 5000},
    /* 1 status */
    [MbimAtSmsList] = {"AT+CMGL=%1u", "+CMGL", 30000},
    /* 1 index */
    [MbimAtSmsReadIndex] = {"AT+CMGR=%1u", "+CMGR", 10000},
    /* 1 TPDU length, 2 PDU */
    [MbimAtSmsSend] = {"AT+CMGS=%1u,%2q", "+CMGS", 60000},
    /* 1 index */
    [MbimAtSmsDeleteIndex] = {"AT+CMGD=%1u", NULL, 10000},
    /* 1 flag */
    [MbimAtSmsDeleteFlag] = {"AT+CMGD=1,%1u", NULL, 30000},
    /* RmcImsControlRequestHandler and RmcCallControl*RequestHandler.
       Enable reporting only. Leave IMS provisioning and bearer selection
       to the modem. No global release, redial or emergency call variants. */
    [MbimAtCallerId] = {"AT+CLIP=1", NULL, 5000},
    [MbimAtImsReport] = {"AT+CIREG=2", NULL, 5000},
    [MbimAtImsQuery] = {"AT+CIREG?", "+CIREG", 5000},
    [MbimAtCallListExtended] = {"AT+CLCCS", "+CLCCS", 5000},
    [MbimAtCallList] = {"AT+CLCC", "+CLCC", 5000},
    [MbimAtDial] = {"ATD%1s;", NULL, 30000},
    [MbimAtAnswer] = {"ATA", NULL, 10000},
    [MbimAtReject] = {"AT+CHLD=0", NULL, 10000},
    [MbimAtRelease] = {"AT+CHLD=1%1u", NULL, 10000},
};

/* gsm0710muxd's ATZ, then the settings libmtk-ril.so makes. The identity
   comes early because DEVICE_CAPS waits for it. */
static const uint32_t mInitSequence[] = {
    MbimAtResetProfile,  MbimAtEchoOff,      MbimAtErrorNumeric,
    MbimAtImei,          MbimAtFirmware,     MbimAtEventIndicators,
    MbimAtSimEvents,     MbimAtProtocols,    MbimAtBootMode,
    MbimAtPowerOnCheck,  MbimAtRadioOff,     MbimAtCsReport,
    MbimAtPsReport,      MbimAtContextEvents, MbimAtAttachEvents,
    MbimAtSignalReport,  MbimAtDataAllow,    MbimAtDataSim,
    MbimAtDataSettings,  MbimAtCallerId,     MbimAtImsReport};
#define INIT_SEQUENCE_COUNT (sizeof(mInitSequence) / sizeof(mInitSequence[0]))

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

static uint32_t Rd32(const uint8_t *P) {
  return (uint32_t)P[0] | ((uint32_t)P[1] << 8) | ((uint32_t)P[2] << 16) |
         ((uint32_t)P[3] << 24);
}

static void Wr32(uint8_t *P, uint32_t V) {
  P[0] = (uint8_t)V;
  P[1] = (uint8_t)(V >> 8);
  P[2] = (uint8_t)(V >> 16);
  P[3] = (uint8_t)(V >> 24);
}

static size_t StrLen(const char *S, size_t Max) {
  size_t N = 0;
  if (S == NULL) {
    return 0;
  }
  while (N < Max && S[N] != '\0') {
    N++;
  }
  return N;
}

static void StrSet(char *Dst, size_t Cap, const char *Src, size_t Len) {
  if (Cap == 0) {
    return;
  }
  if (Len >= Cap) {
    Len = Cap - 1;
  }
  if (Len != 0) {
    memcpy(Dst, Src, Len);
  }
  Dst[Len] = '\0';
}

static bool StrSame(const char *A, const char *B, size_t Max) {
  size_t LA = StrLen(A, Max);
  size_t LB = StrLen(B, Max);
  return LA == LB && (LA == 0 || memcmp(A, B, LA) == 0);
}

static bool IsDigit(char C) { return C >= '0' && C <= '9'; }

static bool AllDigits(const char *S, size_t N) {
  size_t I;
  if (N == 0) {
    return false;
  }
  for (I = 0; I < N; I++) {
    if (!IsDigit(S[I])) {
      return false;
    }
  }
  return true;
}

static int HexValue(char C) {
  if (C >= '0' && C <= '9') {
    return C - '0';
  }
  if (C >= 'a' && C <= 'f') {
    return C - 'a' + 10;
  }
  if (C >= 'A' && C <= 'F') {
    return C - 'A' + 10;
  }
  return -1;
}

/* Returns the byte count or SIZE_MAX. */
static size_t HexDecode(const char *S, size_t N, uint8_t *Out, size_t Cap) {
  size_t I;
  if ((N & 1U) != 0 || N / 2U > Cap) {
    return SIZE_MAX;
  }
  for (I = 0; I < N; I += 2) {
    int Hi = HexValue(S[I]);
    int Lo = HexValue(S[I + 1]);
    if (Hi < 0 || Lo < 0) {
      return SIZE_MAX;
    }
    Out[I / 2U] = (uint8_t)((Hi << 4) | Lo);
  }
  return N / 2U;
}

static bool UuidEqual(const uint8_t *A, const uint8_t *B) {
  return memcmp(A, B, 16) == 0;
}

/* MBIM_CORE_SERVICES for a service that is not there. */
static uint32_t ServiceByUuid(const uint8_t *Uuid) {
  uint32_t I;
  for (I = 0; I < MBIM_CORE_SERVICES && !UuidEqual(Uuid, mServices[I].Uuid);
       I++) {
  }
  return I;
}

/* ------------------------------------------------------------------ */
/* MBIM writer and reader                                              */
/* ------------------------------------------------------------------ */

typedef struct {
  uint8_t *Buf;
  size_t Cap;
  size_t Len;
  bool Overflow;
} MW;

static void MwInit(MW *W, uint8_t *Buf, size_t Cap) {
  W->Buf = Buf;
  W->Cap = Cap;
  W->Len = 0;
  W->Overflow = false;
}

static bool MwRoom(MW *W, size_t N) {
  if (W->Overflow || !W->Buf || W->Len > W->Cap || N > W->Cap - W->Len) {
    W->Overflow = true;
    return false;
  }
  return true;
}

static void MwU32(MW *W, uint32_t V) {
  if (MwRoom(W, 4)) {
    Wr32(W->Buf + W->Len, V);
    W->Len += 4;
  }
}

static void MwU64(MW *W, uint64_t V) {
  MwU32(W, (uint32_t)V);
  MwU32(W, (uint32_t)(V >> 32));
}

static void MwBytes(MW *W, const void *Data, size_t N) {
  if (N != 0 && MwRoom(W, N)) {
    memcpy(W->Buf + W->Len, Data, N);
    W->Len += N;
  }
}

static void MwPad(MW *W) {
  const size_t Pad = (4U - (W->Len & 3U)) & 3U;
  if (!Pad || !MwRoom(W, Pad)) return;

  /* Keep these bytes as scalar stores. The Windows ARM64 build folded
     the loop into a CRT memset call that faulted while padding DEVICE_CAPS. */
  volatile uint8_t *Tail = W->Buf + W->Len;
  Tail[0] = 0;
  if (Pad > 1U) Tail[1] = 0;
  if (Pad > 2U) Tail[2] = 0;
  W->Len += Pad;
}

static void MwSet32(MW *W, size_t Pos, uint32_t V) {
  if (!W->Overflow && Pos + 4U <= W->Len) {
    Wr32(W->Buf + Pos, V);
  }
}

static size_t MwOl(MW *W) {
  size_t Pos = W->Len;
  MwU32(W, 0);
  MwU32(W, 0);
  return Pos;
}

static void MwOlBytes(MW *W, size_t OlPos, size_t Base, const void *Data,
                      size_t N) {
  size_t Start;
  if (N == 0) {
    return;
  }
  MwPad(W);
  Start = W->Len;
  MwBytes(W, Data, N);
  MwSet32(W, OlPos, (uint32_t)(Start - Base));
  MwSet32(W, OlPos + 4U, (uint32_t)N);
  MwPad(W);
}

static void MwOlString(MW *W, size_t OlPos, size_t Base, const char *S,
                       size_t MaxChars) {
  size_t N = StrLen(S, MaxChars);
  size_t Start;
  size_t I;
  if (N == 0) {
    return;
  }
  MwPad(W);
  Start = W->Len;
  if (!MwRoom(W, 0)) return;
  if (N > (W->Cap - W->Len) / 2U) {
    W->Overflow = true;
    return;
  }
  for (I = 0; I < N; I++) {
    W->Buf[Start + 2U * I] = (uint8_t)S[I];
    W->Buf[Start + 2U * I + 1U] = 0;
  }
  W->Len += N * 2U;
  MwSet32(W, OlPos, (uint32_t)(Start - Base));
  MwSet32(W, OlPos + 4U, (uint32_t)(N * 2U));
  MwPad(W);
}

static bool InU32(const uint8_t *B, size_t Len, size_t Off, uint32_t *V) {
  if (Off > Len || Len - Off < 4U) {
    return false;
  }
  *V = Rd32(B + Off);
  return true;
}

/* An OL pair at Base+OlOff naming bytes within [Base, Len). */
static bool InOl(const uint8_t *B, size_t Len, size_t Base, size_t OlOff,
                 size_t *Abs, size_t *Size) {
  uint32_t Off;
  uint32_t N;
  if (!InU32(B, Len, Base + OlOff, &Off) ||
      !InU32(B, Len, Base + OlOff + 4U, &N)) {
    return false;
  }
  *Size = N;
  *Abs = 0;
  if (N == 0) {
    return true;
  }
  if (Off > Len || Base > Len - Off || N > Len - (Base + Off)) {
    return false;
  }
  *Abs = Base + Off;
  return true;
}

#define IN_OK 0
#define IN_MALFORMED 1
#define IN_UNSUPPORTED 2 /* too long or not ASCII */

static int InOlString(const uint8_t *B, size_t Len, size_t Base, size_t OlOff,
                      char *Out, size_t Cap) {
  size_t Abs;
  size_t Size;
  size_t I;
  Out[0] = '\0';
  if (!InOl(B, Len, Base, OlOff, &Abs, &Size)) {
    return IN_MALFORMED;
  }
  if ((Size & 1U) != 0) {
    return IN_MALFORMED;
  }
  if (Size / 2U >= Cap) {
    return IN_UNSUPPORTED;
  }
  for (I = 0; I < Size / 2U; I++) {
    uint8_t Lo = B[Abs + I * 2U];
    uint8_t Hi = B[Abs + I * 2U + 1U];
    if (Hi != 0 || Lo < 0x20U || Lo > 0x7EU) {
      return IN_UNSUPPORTED;
    }
    Out[I] = (char)Lo;
  }
  Out[Size / 2U] = '\0';
  return IN_OK;
}

/* ------------------------------------------------------------------ */
/* AT formatting                                                       */
/* ------------------------------------------------------------------ */

typedef struct {
  uint32_t U;
  const char *S;
} AT_ARG;

static bool PutChar(char *Out, size_t Cap, size_t *O, char C) {
  if (*O + 1U >= Cap) {
    return false;
  }
  Out[(*O)++] = C;
  return true;
}

static bool PutText(char *Out, size_t Cap, size_t *O, const char *S) {
  while (*S != '\0') {
    if (!PutChar(Out, Cap, O, *S++)) {
      return false;
    }
  }
  return true;
}

/* A quoted string with the modem's escapes (RfxStringUtils addEscapeSequence
   in libmtk-ril.so). */
static bool PutQuoted(char *Out, size_t Cap, size_t *O, const char *S) {
  if (!PutChar(Out, Cap, O, '"')) {
    return false;
  }
  for (; *S != '\0'; S++) {
    if (*S < 0x20 || *S > 0x7E) {
      return false;
    }
    if (*S == '"' || *S == '\\') {
      if (!PutText(Out, Cap, O, *S == '"' ? "\\22" : "\\5C")) {
        return false;
      }
    } else if (!PutChar(Out, Cap, O, *S)) {
      return false;
    }
  }
  return PutChar(Out, Cap, O, '"');
}

/* "%<n>u" is argument n as a number, "%<n>s" as text, "%<n>q" as a quoted
   string. */
static bool AtFormat(char *Out, size_t Cap, const char *Format,
                     const AT_ARG *Args, size_t ArgCount) {
  size_t O = 0;
  for (; *Format != '\0'; Format++) {
    const AT_ARG *Arg;
    bool Room;
    if (*Format != '%') {
      if (!PutChar(Out, Cap, &O, *Format)) {
        return false;
      }
      continue;
    }
    if (Format[1] < '1' || (size_t)(Format[1] - '1') >= ArgCount) {
      return false;
    }
    Arg = &Args[Format[1] - '1'];
    Format += 2;
    if (*Format == 'u') {
      char Digits[11];
      size_t N = sizeof(Digits) - 1U;
      uint32_t V = Arg->U;
      Digits[N] = '\0';
      do {
        Digits[--N] = (char)('0' + (V % 10U));
        V /= 10U;
      } while (V != 0);
      Room = PutText(Out, Cap, &O, Digits + N);
    } else if (*Format == 's' && Arg->S != NULL) {
      Room = PutText(Out, Cap, &O, Arg->S);
    } else if (*Format == 'q' && Arg->S != NULL) {
      Room = PutQuoted(Out, Cap, &O, Arg->S);
    } else {
      return false;
    }
    if (!Room) {
      return false;
    }
  }
  Out[O] = '\0';
  return true;
}

/* ------------------------------------------------------------------ */
/* AT response parsing                                                 */
/* ------------------------------------------------------------------ */

typedef struct {
  const char *P;
  size_t N;
  bool Quoted;
} FIELD;

#define MAX_FIELDS 16U

/* Strips "+XXX:" and following spaces; bare lines are returned as-is. */
static void AtBody(const char *Line, size_t Len, const char **Body,
                   size_t *BodyLen) {
  size_t I;
  *Body = Line;
  *BodyLen = Len;
  if (Len == 0 || Line[0] != '+') {
    return;
  }
  for (I = 1; I < Len && I < 24U; I++) {
    if (Line[I] == ':') {
      I++;
      while (I < Len && Line[I] == ' ') {
        I++;
      }
      *Body = Line + I;
      *BodyLen = Len - I;
      return;
    }
  }
}

static bool LineIs(const char *Line, size_t Len, const char *Prefix) {
  size_t N = StrLen(Prefix, AT_ENGINE_MAX_PREFIX);
  if (Len < N || memcmp(Line, Prefix, N) != 0) {
    return false;
  }
  return Len == N || Line[N] == ':';
}

static size_t AtFields(const char *P, size_t N, FIELD *F, size_t Max) {
  size_t Count = 0;
  size_t I = 0;
  while (Count < Max) {
    FIELD X;
    while (I < N && P[I] == ' ') {
      I++;
    }
    X.P = P + I;
    X.N = 0;
    X.Quoted = false;
    if (I < N && P[I] == '"') {
      size_t Start = ++I;
      while (I < N && P[I] != '"') {
        I++;
      }
      X.P = P + Start;
      X.N = I - Start;
      X.Quoted = true;
      if (I < N) {
        I++;
      }
      while (I < N && P[I] != ',') {
        I++;
      }
    } else {
      size_t Start = I;
      size_t End;
      while (I < N && P[I] != ',') {
        I++;
      }
      End = I;
      while (End > Start && P[End - 1U] == ' ') {
        End--;
      }
      X.P = P + Start;
      X.N = End - Start;
    }
    F[Count++] = X;
    if (I >= N) {
      break;
    }
    I++;
  }
  return Count;
}

static bool FieldU32(const FIELD *F, uint32_t *V) {
  uint32_t Value = 0;
  size_t I;
  if (F->N == 0 || F->N > 9U) {
    return false;
  }
  for (I = 0; I < F->N; I++) {
    if (!IsDigit(F->P[I])) {
      return false;
    }
    Value = Value * 10U + (uint32_t)(F->P[I] - '0');
  }
  *V = Value;
  return true;
}

static bool FieldI32(const FIELD *F, int32_t *V) {
  FIELD Magnitude = *F;
  uint32_t U;
  bool Negative = false;
  if (Magnitude.N != 0 && Magnitude.P[0] == '-') {
    Negative = true;
    Magnitude.P++;
    Magnitude.N--;
  }
  if (!FieldU32(&Magnitude, &U) || U > 0x7FFFFFFFU) {
    return false;
  }
  *V = Negative ? -(int32_t)U : (int32_t)U;
  return true;
}

static void FieldCopyPrintable(const FIELD *F, char *Out, size_t Cap) {
  size_t O = 0;
  size_t I;
  for (I = 0; I < F->N && O + 1U < Cap; I++) {
    char C = F->P[I];
    if (C >= 0x20 && C <= 0x7E) {
      Out[O++] = C;
    }
  }
  Out[O] = '\0';
}

/* First field of a bare or prefixed identity line. */
static void CopyIdentity(char *Out, size_t Cap, const char *Line, size_t Len) {
  const char *Body;
  size_t BodyLen;
  FIELD F;
  AtBody(Line, Len, &Body, &BodyLen);
  F.P = Body;
  F.N = BodyLen;
  F.Quoted = false;
  if (BodyLen >= 2U && Body[0] == '"' && Body[BodyLen - 1U] == '"') {
    F.P = Body + 1;
    F.N = BodyLen - 2U;
  }
  FieldCopyPrintable(&F, Out, Cap);
}

static bool ParseDotted(const char *S, size_t N, uint8_t *Out, size_t *Count) {
  size_t I = 0;
  size_t C = 0;
  while (I < N) {
    uint32_t V = 0;
    size_t D = 0;
    while (I < N && IsDigit(S[I])) {
      V = V * 10U + (uint32_t)(S[I] - '0');
      if (++D > 3U) {
        return false;
      }
      I++;
    }
    if (D == 0 || V > 255U || C >= 32U) {
      return false;
    }
    Out[C++] = (uint8_t)V;
    if (I == N) {
      break;
    }
    if (S[I] != '.' || ++I == N) {
      return false;
    }
  }
  *Count = C;
  return C != 0;
}

static uint32_t PrefixFromMask(const uint8_t *Mask, size_t N) {
  uint32_t Bits = 0;
  size_t I;
  for (I = 0; I < N; I++) {
    uint8_t B = Mask[I];
    while ((B & 0x80U) != 0) {
      Bits++;
      B = (uint8_t)(B << 1);
    }
    if (Mask[I] != 0xFFU) {
      break;
    }
  }
  return Bits;
}

static bool AllZero(const uint8_t *B, size_t N) {
  size_t I;
  for (I = 0; I < N; I++) {
    if (B[I] != 0) {
      return false;
    }
  }
  return true;
}

static bool FieldIs(const FIELD *F, const char *Text) {
  const size_t N = StrLen(Text, 16);
  return F->N == N && memcmp(F->P, Text, N) == 0;
}

/*
 * One address in the modem's dotted form: "a.b.c.d", with a mask
 * "a.b.c.d.m.m.m.m", 16 bytes for IPv6, optionally "/prefix", or 32 with a
 * mask. Returns 4, 6 or 0.
 */
static uint32_t ParseAddress(const char *S, size_t N, uint8_t Addr[16],
                             uint32_t *Prefix) {
  const char *Slash = N != 0 ? memchr(S, '/', N) : NULL;
  FIELD Length = {NULL, 0, false};
  uint8_t D[32];
  size_t Count;
  uint32_t Bits = 0;
  if (Slash != NULL) {
    Length.P = Slash + 1;
    Length.N = N - (size_t)(Slash + 1 - S);
    N = (size_t)(Slash - S);
  }
  if (!ParseDotted(S, N, D, &Count)) {
    return 0;
  }
  if (Count == 4U || Count == 8U) {
    memcpy(Addr, D, 4);
    *Prefix = 32;
    return 4;
  }
  if (Count != 16U && Count != 32U) {
    return 0;
  }
  memcpy(Addr, D, 16);
  if (Count == 32U) {
    Bits = PrefixFromMask(D + 16, 16);
  } else if (Slash != NULL && !FieldU32(&Length, &Bits)) {
    return 0;
  }
  *Prefix = Bits != 0 && Bits <= 128U ? Bits : 64U;
  return 6;
}

static void IpSetAddress(MBIM_CORE_IP_INFO *Ip, uint32_t Family,
                         const uint8_t *Addr, uint32_t Prefix) {
  if (Family == 4 && !Ip->V4.Present && !AllZero(Addr, 4)) {
    Ip->V4.Present = true;
    memcpy(Ip->V4.Address, Addr, 4);
    Ip->V4.PrefixLength = Prefix;
  } else if (Family == 6 && !Ip->V6.Present && !AllZero(Addr, 16)) {
    Ip->V6.Present = true;
    memcpy(Ip->V6.Address, Addr, 16);
    Ip->V6.PrefixLength = Prefix;
  }
}

static void IpAddDns(MBIM_CORE_IP_INFO *Ip, uint32_t Family,
                     const uint8_t *Addr) {
  uint32_t I;
  if (Family == 4 && !AllZero(Addr, 4)) {
    for (I = 0; I < Ip->V4.DnsCount; I++) {
      if (memcmp(Ip->V4.Dns[I], Addr, 4) == 0) {
        return;
      }
    }
    if (Ip->V4.DnsCount < MBIM_CORE_MAX_DNS) {
      memcpy(Ip->V4.Dns[Ip->V4.DnsCount++], Addr, 4);
    }
  } else if (Family == 6 && !AllZero(Addr, 16)) {
    for (I = 0; I < Ip->V6.DnsCount; I++) {
      if (memcmp(Ip->V6.Dns[I], Addr, 16) == 0) {
        return;
      }
    }
    if (Ip->V6.DnsCount < MBIM_CORE_MAX_DNS) {
      memcpy(Ip->V6.Dns[Ip->V6.DnsCount++], Addr, 16);
    }
  }
}

/* ------------------------------------------------------------------ */
/* State mapping                                                       */
/* ------------------------------------------------------------------ */

static uint32_t CpinPinType(uint32_t Cpin) {
  if (Cpin >= CpinLockBase && Cpin - CpinLockBase < CPIN_CODE_COUNT) {
    return mCpinCodes[Cpin - CpinLockBase].PinType;
  }
  return MBIM_PIN_TYPE_NONE;
}

static bool CpinSimUsable(uint32_t Cpin) {
  if (Cpin == CpinReady) {
    return true;
  }
  if (Cpin >= CpinLockBase && Cpin - CpinLockBase < CPIN_CODE_COUNT) {
    return mCpinCodes[Cpin - CpinLockBase].SimUsable;
  }
  return false;
}

static bool CpinLocked(uint32_t Cpin) {
  return Cpin >= CpinLockBase && !CpinSimUsable(Cpin);
}

/* No attempt is left to enter PUK1. */
static bool SimBlocked(const MBIM_CORE *C) {
  return CpinPinType(C->Cpin) == MBIM_PIN_TYPE_PUK1 && C->Retries[2] == 0;
}

static uint32_t CpinFromText(const char *S, size_t N) {
  size_t I;
  while (N && (*S == ' ' || *S == '\t')) { ++S; --N; }
  while (N && (S[N - 1U] == ' ' || S[N - 1U] == '\t')) --N;
  if (N >= 2U && S[0] == '"' && S[N - 1U] == '"') { ++S; N -= 2U; }
  if (N == 5U && memcmp(S, "READY", 5) == 0) {
    return CpinReady;
  }
  for (I = 0; I < CPIN_CODE_COUNT; I++) {
    if (StrLen(mCpinCodes[I].Text, 32) == N &&
        memcmp(mCpinCodes[I].Text, S, N) == 0) {
      return CpinLockBase + (uint32_t)I;
    }
  }
  if ((N == 12U && memcmp(S, "NOT INSERTED", 12) == 0) ||
      (N == 7U && memcmp(S, "REMOVED", 7) == 0)) {
    return CpinNotInserted;
  }
  if (N == 15U && memcmp(S, "CARD_RESTRICTED", 15) == 0) {
    return CpinFailure;
  }
  if (N == 9U && memcmp(S, "NOT READY", 9) == 0) {
    return CpinBusy;
  }
  return CpinUnknown;
}

static uint32_t CpinFromError(AT_RESULT Result, uint32_t Error) {
  if (Result == AtResultCmeError) {
    switch (Error) {
    case 10:
      return CpinNotInserted;
    case 13:
    case 15:
      return CpinFailure;
    case 14:
      return CpinBusy;
    default:
      break;
    }
  }
  return CpinError;
}

static uint32_t StatusFromAt(AT_RESULT Result, uint32_t Error) {
  switch (Result) {
  case AtResultOk:
  case AtResultConnect:
    return MBIM_STATUS_SUCCESS;
  case AtResultBusy:
    return MBIM_STATUS_BUSY;
  case AtResultCmeError:
    switch (Error) {
    case 3:
      return MBIM_STATUS_OPERATION_NOT_ALLOWED;
    case 4:
      return MBIM_STATUS_NO_DEVICE_SUPPORT;
    case 10:
      return MBIM_STATUS_SIM_NOT_INSERTED;
    case 11:
    case 12:
    case 17:
    case 18:
      return MBIM_STATUS_PIN_REQUIRED;
    case 13:
    case 15:
      return MBIM_STATUS_BAD_SIM;
    case 14:
      return MBIM_STATUS_BUSY;
    case 20:
      return MBIM_STATUS_MEMORY_FULL;
    case 21:
      return MBIM_STATUS_INVALID_MEMORY_INDEX;
    case 30:
      return MBIM_STATUS_NOT_REGISTERED;
    default:
      return MBIM_STATUS_FAILURE;
    }
  case AtResultCmsError:
    switch (Error) {
    case 302:
      return MBIM_STATUS_OPERATION_NOT_ALLOWED;
    case 303:
      return MBIM_STATUS_NO_DEVICE_SUPPORT;
    case 304:
      return MBIM_STATUS_INVALID_PARAMETERS;
    case 310:
      return MBIM_STATUS_SIM_NOT_INSERTED;
    case 311:
    case 312:
    case 316:
    case 317:
    case 318:
      return MBIM_STATUS_PIN_REQUIRED;
    case 313:
    case 315:
      return MBIM_STATUS_BAD_SIM;
    case 314:
      return MBIM_STATUS_BUSY;
    case 321:
      return MBIM_STATUS_INVALID_MEMORY_INDEX;
    case 322:
      return MBIM_STATUS_MEMORY_FULL;
    case 330:
      return MBIM_STATUS_SMS_UNKNOWN_SMSC_ADDRESS;
    case 331:
      return MBIM_STATUS_NOT_REGISTERED;
    case 332:
      return MBIM_STATUS_SMS_NETWORK_TIMEOUT;
    default:
      return MBIM_STATUS_FAILURE;
    }
  default:
    return MBIM_STATUS_FAILURE;
  }
}

/* The cause of a refused activation: 3GPP TS 24.008 (SM) and TS 24.301 (ESM)
   share their numbers. The modem adds 0xC00 or 0xD00 (libmtk-ril.so
   convertFailCauseToRilStandard); TS 27.007 9.2 adds 100. */
static uint32_t NwErrorFromCause(uint32_t Error) {
  if ((Error > 0xC00U && Error <= 0xC71U) ||
      (Error > 0xD00U && Error < 0xDFFU)) {
    return Error & 0xFFU;
  }
  if (Error == 149U) { /* PDP authentication failure */
    return 29;
  }
  return Error >= 103U && Error <= 146U ? Error - 100U : 0;
}

static uint32_t NwErrorFromAt(AT_RESULT Result, uint32_t Error) {
  return Result == AtResultCmeError ? NwErrorFromCause(Error) : 0;
}

/* 0 home, 1 roaming, 2 searching, 3 denied, 4 deregistered, 5 unknown;
   numbers as in libmtk-ril.so convertRegState. */
static uint32_t RegKind(uint32_t Stat) {
  switch (Stat) {
  case 1:
  case 6:
  case 9:
    return 0;
  case 5:
  case 7:
  case 10:
    return 1;
  case 2:
    return 2;
  case 3:
    return 3;
  case 0:
  case 8:
  case 103:
  case 104:
    return 4;
  default:
    return 5;
  }
}

/* The modem's access-technology bits (eAct in libmtk-ril.so). */
static uint32_t DataClassFromAct(uint32_t Act) {
  if ((Act & 0x3000U) != 0) { /* LTE, LTE-CA */
    return MBIM_DATA_CLASS_LTE;
  }
  if ((Act & 0xE0U) != 0 || (Act & 0x18U) == 0x18U) { /* HSPA+, HSPA */
    return MBIM_DATA_CLASS_HSDPA | MBIM_DATA_CLASS_HSUPA;
  }
  if ((Act & 0x10U) != 0) {
    return MBIM_DATA_CLASS_HSUPA;
  }
  if ((Act & 0x08U) != 0) {
    return MBIM_DATA_CLASS_HSDPA;
  }
  if ((Act & 0x04U) != 0) {
    return MBIM_DATA_CLASS_UMTS;
  }
  if ((Act & 0x02U) != 0) {
    return MBIM_DATA_CLASS_EDGE;
  }
  return (Act & 0x01U) != 0 ? MBIM_DATA_CLASS_GPRS : MBIM_DATA_CLASS_NONE;
}

/* The packet domain decides while it is registered. */
static void RegistrationNow(const MBIM_CORE *C, uint32_t *State,
                            uint32_t *DataClass) {
  static const uint32_t KindToState[6] = {
      MBIM_REGISTER_STATE_HOME,     MBIM_REGISTER_STATE_ROAMING,
      MBIM_REGISTER_STATE_SEARCHING, MBIM_REGISTER_STATE_DENIED,
      MBIM_REGISTER_STATE_DEREGISTERED, MBIM_REGISTER_STATE_UNKNOWN};
  const uint32_t Ps = RegKind(C->Reg[REG_PS].Stat);
  const uint32_t Cs = RegKind(C->Reg[REG_CS].Stat);
  *DataClass = MBIM_DATA_CLASS_NONE;
  if (Ps <= 1U || Cs <= 1U) {
    *State = KindToState[Ps <= 1U ? Ps : Cs];
    *DataClass = DataClassFromAct(C->Reg[Ps <= 1U ? REG_PS : REG_CS].Act);
    return;
  }
  *State = KindToState[Ps < Cs ? Ps : Cs];
}

static bool Registered(const MBIM_CORE *C) {
  return RegKind(C->Reg[REG_PS].Stat) <= 1U ||
         RegKind(C->Reg[REG_CS].Stat) <= 1U;
}

static uint32_t PacketStateNow(const MBIM_CORE *C) {
  if (C->SwRadioOn &&
      (RegKind(C->Reg[REG_PS].Stat) <= 1U || C->AttachState == 1U)) {
    return MBIM_PACKET_SERVICE_STATE_ATTACHED;
  }
  return MBIM_PACKET_SERVICE_STATE_DETACHED;
}

/* The network's reason for a missing registration or attachment. */
static uint32_t RejectCauseNow(const MBIM_CORE *C) {
  if (C->Reg[REG_PS].RejectCause != 0) {
    return C->Reg[REG_PS].RejectCause;
  }
  return Registered(C) ? 0 : C->Reg[REG_CS].RejectCause;
}

static void SpeedsForClass(uint32_t Class, uint64_t *Up, uint64_t *Down) {
  if ((Class & MBIM_DATA_CLASS_LTE) != 0) {
    *Up = 50000000ULL;
    *Down = 150000000ULL;
  } else if ((Class & (MBIM_DATA_CLASS_HSDPA | MBIM_DATA_CLASS_HSUPA)) ==
             (MBIM_DATA_CLASS_HSDPA | MBIM_DATA_CLASS_HSUPA)) {
    *Up = 5760000ULL;
    *Down = 14400000ULL;
  } else if ((Class & MBIM_DATA_CLASS_HSDPA) != 0) {
    *Up = 384000ULL;
    *Down = 14400000ULL;
  } else if ((Class & MBIM_DATA_CLASS_HSUPA) != 0) {
    *Up = 5760000ULL;
    *Down = 384000ULL;
  } else if ((Class & MBIM_DATA_CLASS_UMTS) != 0) {
    *Up = 384000ULL;
    *Down = 384000ULL;
  } else if ((Class & MBIM_DATA_CLASS_EDGE) != 0) {
    *Up = 236800ULL;
    *Down = 236800ULL;
  } else if ((Class & MBIM_DATA_CLASS_GPRS) != 0) {
    *Up = 85600ULL;
    *Down = 85600ULL;
  } else {
    *Up = 0;
    *Down = 0;
  }
}

/* Unknown without a network ("MB signal strength operations"). */
static void SignalNow(const MBIM_CORE *C, uint32_t *Rssi, uint32_t *Ber) {
  const bool Valid = C->SwRadioOn && Registered(C);
  *Rssi = Valid && C->Rssi <= 31U ? C->Rssi : MBIM_RSSI_UNKNOWN;
  *Ber = Valid && C->ErrorRate <= 7U ? C->ErrorRate : MBIM_ERROR_RATE_UNKNOWN;
}

static uint32_t ReadyStateNow(const MBIM_CORE *C) {
  if (C->ModemState == MbimModemFailed) {
    return MBIM_SUBSCRIBER_READY_FAILURE;
  }
  if (C->ModemState != MbimModemReady || !C->InitDone || C->TransportDown) {
    return MBIM_SUBSCRIBER_READY_NOT_INITIALIZED;
  }
  if (C->SimAbsent || C->Cpin == CpinNotInserted) {
    return MBIM_SUBSCRIBER_READY_SIM_NOT_INSERTED;
  }
  if (C->Cpin == CpinFailure || SimBlocked(C)) {
    return MBIM_SUBSCRIBER_READY_BAD_SIM;
  }
  if (CpinLocked(C->Cpin)) {
    return MBIM_SUBSCRIBER_READY_DEVICE_LOCKED;
  }
  if (C->Cpin == CpinError ||
      (C->Cpin == CpinNoReply && !C->SubscriberAt) ||
      (C->Cpin == CpinBusy && C->SimBusyTries >= MBIM_CORE_SIM_BUSY_TRIES)) {
    return MBIM_SUBSCRIBER_READY_FAILURE;
  }
  return CpinSimUsable(C->Cpin) && C->Imsi[0] != '\0'
             ? MBIM_SUBSCRIBER_READY_INITIALIZED
             : MBIM_SUBSCRIBER_READY_NOT_INITIALIZED;
}

static bool ThreeDigitMnc(const char *Imsi) {
  static const char *const Mcc[] = {"302", "310", "311", "312", "313", "314",
                                    "315", "316", "334", "338", "342", "344",
                                    "346", "348", "354", "356", "358", "360",
                                    "365", "376", "708", "722", "732"};
  size_t I;
  for (I = 0; I < sizeof(Mcc) / sizeof(Mcc[0]); I++) {
    if (memcmp(Imsi, Mcc[I], 3) == 0) {
      return true;
    }
  }
  return false;
}

static void HomeProviderId(const MBIM_CORE *C, char *Out, size_t Cap) {
  size_t Len = StrLen(C->Imsi, sizeof(C->Imsi));
  uint32_t Mnc = C->MncLength;
  Out[0] = '\0';
  if (Len < 6U) {
    return;
  }
  if (Mnc != 2U && Mnc != 3U) {
    Mnc = ThreeDigitMnc(C->Imsi) ? 3U : 2U;
  }
  StrSet(Out, Cap, C->Imsi, 3U + Mnc);
}

/* ------------------------------------------------------------------ */
/* Response queue                                                      */
/* ------------------------------------------------------------------ */

static bool OutPush(MBIM_CORE *C, const uint8_t *Msg, size_t Len) {
  bool WasEmpty = C->OutUsed == 0;
  if (Len + 4U > sizeof(C->Out) - C->OutUsed) {
    return false;
  }
  Wr32(C->Out + C->OutUsed, (uint32_t)Len);
  memcpy(C->Out + C->OutUsed + 4U, Msg, Len);
  C->OutUsed += Len + 4U;
  if (WasEmpty && C->Io.ResponseAvailable != NULL) {
    C->Io.ResponseAvailable(C->Io.Context);
  }
  return true;
}

static void SendStatusMessage(MBIM_CORE *C, uint32_t Type, uint32_t Tid,
                              uint32_t Value) {
  uint8_t Msg[MBIM_STATUS_MSG_SIZE];
  Wr32(Msg, Type);
  Wr32(Msg + 4, MBIM_STATUS_MSG_SIZE);
  Wr32(Msg + 8, Tid);
  Wr32(Msg + 12, Value);
  (void)OutPush(C, Msg, sizeof(Msg));
}

static void FunctionError(MBIM_CORE *C, uint32_t Tid, uint32_t Error) {
  SendStatusMessage(C, MBIM_FUNCTION_ERROR_MSG, Tid, Error);
}

static void InfoBegin(MBIM_CORE *C, MW *W, bool Indication) {
  size_t Header = Indication ? MBIM_INDICATE_STATUS_HEADER_SIZE
                             : MBIM_COMMAND_DONE_HEADER_SIZE;
  MwInit(W, C->Build + Header, sizeof(C->Build) - Header);
}

static bool SendDoneRaw(MBIM_CORE *C, uint32_t Tid, const uint8_t *Uuid,
                        uint32_t Cid, uint32_t Status, const MW *W) {
  uint8_t *M = C->Build;
  size_t InfoLen = 0;
  if (W != NULL) {
    if (W->Overflow) {
      if (Status == MBIM_STATUS_SUCCESS) {
        Status = MBIM_STATUS_FAILURE;
      }
    } else {
      InfoLen = W->Len;
    }
  }
  Wr32(M, MBIM_COMMAND_DONE);
  Wr32(M + 4, (uint32_t)(MBIM_COMMAND_DONE_HEADER_SIZE + InfoLen));
  Wr32(M + 8, Tid);
  Wr32(M + 12, 1);
  Wr32(M + 16, 0);
  memmove(M + 20, Uuid, 16);
  Wr32(M + 36, Cid);
  Wr32(M + 40, Status);
  Wr32(M + 44, (uint32_t)InfoLen);
  if (!OutPush(C, M, MBIM_COMMAND_DONE_HEADER_SIZE + InfoLen)) {
    Wr32(M + 4, MBIM_COMMAND_DONE_HEADER_SIZE);
    Wr32(M + 40, MBIM_STATUS_FAILURE);
    Wr32(M + 44, 0);
    (void)OutPush(C, M, MBIM_COMMAND_DONE_HEADER_SIZE);
    return false;
  }
  return W == NULL || !W->Overflow;
}

/* SMS from the two-line client uses the same serialized AT routines as
 * WWAN. Keep results separate from MBIM transaction IDs and indications. */
static void SimInvalidate(MBIM_CORE *C) {
  if (++C->LineGeneration == 0) ++C->LineGeneration;
  /* Discard both halves of any pre-swap URC. Do not reset a pending
   * solicited transaction: it must drain on the original AT channel. */
  AT_ENGINE *inputs[] = {&C->At, &C->Notifications};
  for (unsigned I = 0; I < 2; I++) {
    AT_ENGINE *A = inputs[I];
    A->UrcExpectPdu = false;
    A->UrcHoldLength = 0;
    memset(A->UrcHold, 0, sizeof(A->UrcHold));
    if (A->LineLength) {
      memset(A->Line, 0, sizeof(A->Line));
      A->LineLength = 0;
      A->LineOverflow = true;
    }
  }
  /* Ticket reuse while the previous AT command is draining must be impossible. */
  uint32_t previous = C->Inbox.Ticket;
  memset(&C->Inbox, 0, sizeof(C->Inbox));
  C->Inbox.Ticket = previous;
  memset(&C->Flash, 0, sizeof(C->Flash));
  C->LastSmsIndex = 0;
  C->FlashUntil = 0;
}

static void SmsClientComplete(MBIM_CORE *C, const MBIM_CORE_COMMAND *Cmd, uint32_t Status) {
  MBIM_APP_SMS *A = &C->Inbox;
  if (Cmd->AppTicket != A->Ticket || A->State != SIM_SMS_WAITING ||
      Cmd->SimGeneration != C->SimGeneration) return;
  A->Error = Status;
  A->State = Status ? SIM_SMS_ERROR : SIM_SMS_DONE;
  if (!Status && Cmd->Routine == RtSmsRead) {
    A->Count = C->SmsRecordCount;
    memcpy(A->Records, C->SmsRecords, A->Count * sizeof(A->Records[0]));
  }
  A->Expire = C->Now + 60000U;
}

static bool SendDone(MBIM_CORE *C, const MBIM_CORE_COMMAND *Cmd,
                     uint32_t Status, const MW *W) {
  if (Cmd->AppTicket) {
    SmsClientComplete(C, Cmd, Status);
    return true;
  }
  return SendDoneRaw(C, Cmd->TransactionId, mServices[Cmd->Service].Uuid, Cmd->Cid,
                     Status, W);
}

static bool Subscribed(const MBIM_CORE *C, uint32_t Service, uint32_t Cid) {
  if (C->SubscribeAll || C->SubscribeServiceAll[Service]) {
    return true;
  }
  return Cid < 32U && (C->SubscribeMask[Service] & (1U << Cid)) != 0;
}

static bool SendIndication(MBIM_CORE *C, uint32_t Service, uint32_t Cid,
                           const MW *W) {
  uint8_t *M = C->Build;
  size_t Total;
  if (!C->Opened || !Subscribed(C, Service, Cid) || W->Overflow) {
    return false;
  }
  Total = MBIM_INDICATE_STATUS_HEADER_SIZE + W->Len;
  if (Total + 4U + MBIM_CORE_INDICATION_HEADROOM >
      sizeof(C->Out) - C->OutUsed) {
    return false;
  }
  Wr32(M, MBIM_INDICATE_STATUS_MSG);
  Wr32(M + 4, (uint32_t)Total);
  Wr32(M + 8, 0);
  Wr32(M + 12, 1);
  Wr32(M + 16, 0);
  memcpy(M + 20, mServices[Service].Uuid, 16);
  Wr32(M + 36, Cid);
  Wr32(M + 40, (uint32_t)W->Len);
  return OutPush(C, M, Total);
}

/* ------------------------------------------------------------------ */
/* Information buffers                                                 */
/* ------------------------------------------------------------------ */

static void BuildDeviceCaps(MBIM_CORE *C, MW *W, bool Extended) {
  size_t DeviceId;
  size_t Firmware;
  size_t Hardware;
  MwU32(W, MBIM_DEVICE_TYPE_EMBEDDED);
  MwU32(W, MBIM_CELLULAR_CLASS_GSM);
  MwU32(W, MBIM_VOICE_CLASS_NO_VOICE);
  MwU32(W, MBIM_SIM_CLASS_REMOVABLE);
  MwU32(W, MBIM_DATA_CLASS_GPRS | MBIM_DATA_CLASS_EDGE | MBIM_DATA_CLASS_UMTS |
               MBIM_DATA_CLASS_HSDPA | MBIM_DATA_CLASS_HSUPA |
               MBIM_DATA_CLASS_LTE);
  MwU32(W, MBIM_SMS_CAPS_PDU_RECEIVE | MBIM_SMS_CAPS_PDU_SEND);
  MwU32(W, MBIM_CTRL_CAPS_REG_MANUAL);
  MwU32(W, C->Config.MaxSessions);
  (void)MwOl(W); /* CustomDataClass */
  DeviceId = MwOl(W);
  Firmware = MwOl(W);
  Hardware = MwOl(W);
  if (Extended) MwU32(W, C->ExecutorIndex);
  MwOlString(W, DeviceId, 0, C->Imei, MBIM_DEVICE_ID_MAX_CHARS);
  MwOlString(W, Firmware, 0, C->Firmware, MBIM_FIRMWARE_INFO_MAX_CHARS);
  MwOlString(W, Hardware, 0, C->Config.HardwareInfo,
             MBIM_HARDWARE_INFO_MAX_CHARS);
}

static void BuildSubscriber(MBIM_CORE *C, MW *W, uint32_t State) {
  size_t Imsi;
  size_t Iccid;
  size_t Refs;
  uint32_t Count = State == MBIM_SUBSCRIBER_READY_INITIALIZED
                       ? C->NumberCount
                       : 0U;
  uint32_t I;
  MwU32(W, State);
  Imsi = MwOl(W);
  Iccid = MwOl(W);
  MwU32(W, 0);
  MwU32(W, Count);
  Refs = W->Len;
  for (I = 0; I < Count; I++) {
    (void)MwOl(W);
  }
  if (State == MBIM_SUBSCRIBER_READY_INITIALIZED) {
    MwOlString(W, Imsi, 0, C->Imsi, MBIM_SUBSCRIBER_ID_MAX_CHARS);
  }
  if (State == MBIM_SUBSCRIBER_READY_INITIALIZED ||
      State == MBIM_SUBSCRIBER_READY_DEVICE_LOCKED) {
    MwOlString(W, Iccid, 0, C->Iccid, MBIM_SIM_ICCID_MAX_CHARS);
  }
  for (I = 0; I < Count; I++) {
    MwOlString(W, Refs + I * 8U, 0, C->Numbers[I],
               MBIM_TELEPHONE_NUMBER_MAX_CHARS);
  }
}

static void BuildRadio(MBIM_CORE *C, MW *W, bool SwOn) {
  (void)C;
  MwU32(W, MBIM_RADIO_ON);
  MwU32(W, SwOn ? MBIM_RADIO_ON : MBIM_RADIO_OFF);
}

/* NDIS_STATUS_WWAN_PIN_INFO: the PIN that is expected now or, when an
   operation on an entered PIN1 was refused, PIN1 and its attempts. */
static void BuildPinInfo(MBIM_CORE *C, MW *W, bool Refused) {
  uint32_t Type = CpinPinType(C->Cpin);
  const uint32_t State = Type == MBIM_PIN_TYPE_NONE ? MBIM_PIN_STATE_UNLOCKED
                                                    : MBIM_PIN_STATE_LOCKED;
  uint32_t Attempts = MBIM_PIN_ATTEMPTS_UNKNOWN;
  if (Type != MBIM_PIN_TYPE_NONE) {
    uint32_t R = mCpinCodes[C->Cpin - CpinLockBase].RetryIndex;
    if (R < 4U) {
      Attempts = C->Retries[R];
    }
  } else if (Refused) {
    Type = MBIM_PIN_TYPE_PIN1;
    Attempts = C->Retries[0];
  }
  MwU32(W, SimBlocked(C) ? MBIM_PIN_TYPE_NONE : Type);
  MwU32(W, State);
  MwU32(W, Attempts);
}

static void BuildPinList(MBIM_CORE *C, MW *W) {
  uint32_t I;
  MwU32(W, C->Pin1Known ? (C->Pin1Enabled ? MBIM_PIN_MODE_ENABLED
                                          : MBIM_PIN_MODE_DISABLED)
                        : MBIM_PIN_MODE_NOT_SUPPORTED);
  MwU32(W, MBIM_PIN_FORMAT_NUMERIC);
  MwU32(W, 4);
  MwU32(W, 8);
  for (I = 1; I < 10U; I++) {
    MwU32(W, MBIM_PIN_MODE_NOT_SUPPORTED);
    MwU32(W, MBIM_PIN_FORMAT_UNKNOWN);
    MwU32(W, 0);
    MwU32(W, 0);
  }
}

static void BuildProvider(MW *W, const char *Id, uint32_t State,
                          const char *Name) {
  size_t Base = W->Len;
  size_t IdOl;
  size_t NameOl;
  IdOl = MwOl(W);
  MwU32(W, State);
  NameOl = MwOl(W);
  MwU32(W, MBIM_CELLULAR_CLASS_GSM);
  MwU32(W, MBIM_RSSI_UNKNOWN);
  MwU32(W, MBIM_ERROR_RATE_UNKNOWN);
  MwOlString(W, IdOl, Base, Id, MBIM_PROVIDER_ID_MAX_CHARS);
  MwOlString(W, NameOl, Base, Name, MBIM_PROVIDER_NAME_MAX_CHARS);
}

static void BuildHomeProvider(MBIM_CORE *C, MW *W) {
  char Id[8];
  const char *Name = C->Spn;
  HomeProviderId(C, Id, sizeof(Id));
  if (Name[0] == '\0' && StrSame(Id, C->ProviderId, sizeof(Id)) &&
      (RegKind(C->Reg[REG_PS].Stat) == 0U ||
       RegKind(C->Reg[REG_CS].Stat) == 0U)) {
    Name = C->ProviderName;
  }
  BuildProvider(W, Id, MBIM_PROVIDER_STATE_HOME, Name);
}

static void BuildProviders(MBIM_CORE *C, MW *W, bool Visible) {
  char Home[8];
  uint32_t Count = Visible ? C->ProviderCount : 0U;
  size_t Refs;
  uint32_t I;
  HomeProviderId(C, Home, sizeof(Home));
  MwU32(W, Count);
  Refs = W->Len;
  for (I = 0; I < Count; I++) {
    (void)MwOl(W);
  }
  for (I = 0; I < Count; I++) {
    const MBIM_CORE_PROVIDER *P = &C->Providers[I];
    uint32_t State = 0;
    size_t Start;
    switch (P->Stat) {
    case 1:
      State = MBIM_PROVIDER_STATE_VISIBLE;
      break;
    case 2:
      State = MBIM_PROVIDER_STATE_VISIBLE | MBIM_PROVIDER_STATE_REGISTERED;
      break;
    case 3:
      State = MBIM_PROVIDER_STATE_VISIBLE | MBIM_PROVIDER_STATE_FORBIDDEN;
      break;
    default:
      break;
    }
    if (Home[0] != '\0' && StrSame(Home, P->Id, sizeof(Home))) {
      State |= MBIM_PROVIDER_STATE_HOME;
    }
    MwPad(W);
    Start = W->Len;
    BuildProvider(W, P->Id, State, P->Name);
    MwSet32(W, Refs + I * 8U, (uint32_t)Start);
    MwSet32(W, Refs + I * 8U + 4U, (uint32_t)(W->Len - Start));
  }
}

static void BuildRegistration(MBIM_CORE *C, MW *W, uint32_t NwError) {
  uint32_t State;
  uint32_t Class;
  size_t Id;
  size_t Name;
  const bool Manual = C->CopsMode == 1U || C->CopsMode == 4U;
  RegistrationNow(C, &State, &Class);
  if (NwError == 0 && State == MBIM_REGISTER_STATE_DENIED) {
    NwError = RejectCauseNow(C);
  }
  MwU32(W, NwError);
  MwU32(W, State);
  MwU32(W, Manual ? MBIM_REGISTER_MODE_MANUAL
                  : (C->CopsMode == 0U ? MBIM_REGISTER_MODE_AUTOMATIC
                                       : MBIM_REGISTER_MODE_UNKNOWN));
  MwU32(W, Class);
  MwU32(W, MBIM_CELLULAR_CLASS_GSM);
  Id = MwOl(W);
  Name = MwOl(W);
  (void)MwOl(W); /* RoamingText */
  MwU32(W, MBIM_REGISTRATION_FLAG_PACKET_SERVICE_AUTOMATIC_ATTACH);
  if (Registered(C)) {
    MwOlString(W, Id, 0, C->ProviderId, MBIM_PROVIDER_ID_MAX_CHARS);
    MwOlString(W, Name, 0, C->ProviderName, MBIM_PROVIDER_NAME_MAX_CHARS);
  } else if (Manual) {
    /* NDIS_STATUS_WWAN_REGISTER_STATE: the provider last asked for. */
    MwOlString(W, Id, 0, C->ManualProviderId, MBIM_PROVIDER_ID_MAX_CHARS);
  }
}

static uint32_t PacketClassNow(const MBIM_CORE *C) {
  uint32_t State;
  uint32_t Class;
  RegistrationNow(C, &State, &Class);
  return PacketStateNow(C) == MBIM_PACKET_SERVICE_STATE_ATTACHED
             ? Class
             : MBIM_DATA_CLASS_NONE;
}

static void BuildPacketService(MBIM_CORE *C, MW *W, uint32_t NwError) {
  const uint32_t Class = PacketClassNow(C);
  const uint32_t Packet = PacketStateNow(C);
  uint64_t Up;
  uint64_t Down;
  if (NwError == 0 && Packet != MBIM_PACKET_SERVICE_STATE_ATTACHED) {
    NwError = C->Reg[REG_PS].RejectCause;
  }
  SpeedsForClass(Class, &Up, &Down);
  MwU32(W, NwError);
  MwU32(W, Packet);
  MwU32(W, Class);
  MwU64(W, Up);
  MwU64(W, Down);
}

static void BuildSignal(MBIM_CORE *C, MW *W) {
  uint32_t Rssi;
  uint32_t Ber;
  SignalNow(C, &Rssi, &Ber);
  MwU32(W, Rssi);
  MwU32(W, Ber);
  MwU32(W, C->SignalInterval);
  MwU32(W, C->RssiThreshold);
  MwU32(W, C->ErrorRateThreshold);
}

static void BuildConnect(MBIM_CORE *C, MW *W, uint32_t SessionId) {
  const MBIM_CORE_SESSION *S = &C->Sessions[SessionId];
  uint32_t State = S->State;
  if (State == MBIM_ACTIVATION_STATE_UNKNOWN) {
    State = MBIM_ACTIVATION_STATE_DEACTIVATED;
  }
  MwU32(W, SessionId);
  MwU32(W, State);
  MwU32(W, MBIM_VOICE_CALL_STATE_NONE);
  MwU32(W, State == MBIM_ACTIVATION_STATE_ACTIVATED ? S->Ip.IpType
                                                    : S->Access.IpType);
  MwBytes(W, S->Access.ContextType, 16);
  MwU32(W, S->NwError);
}

/* MbbCx.sys (MbbIpAddressStatusHandler) drops an IPv4 address that comes
   without a gateway, and makes the default route from the gateway alone. The
   link is point to point: 0.0.0.0 is an on-link route (MIB_IPFORWARD_ROW2).
   IPv6 takes its route from the network's router advertisement. */
static void BuildIpConfiguration(MBIM_CORE *C, MW *W, uint32_t SessionId) {
  const MBIM_CORE_IP_INFO *Ip = &C->Sessions[SessionId].Ip;
  uint32_t V4Flags = 0;
  uint32_t V6Flags = 0;
  uint32_t I;
  MwU32(W, SessionId);
  if (Ip->V4.Present) {
    V4Flags |= MBIM_IP_CONFIGURATION_AVAILABLE_ADDRESS |
               MBIM_IP_CONFIGURATION_AVAILABLE_GATEWAY;
  }
  if (Ip->V4.DnsCount != 0) {
    V4Flags |= MBIM_IP_CONFIGURATION_AVAILABLE_DNS;
  }
  if (Ip->V4.Mtu != 0) {
    V4Flags |= MBIM_IP_CONFIGURATION_AVAILABLE_MTU;
  }
  if (Ip->V6.Present) {
    V6Flags |= MBIM_IP_CONFIGURATION_AVAILABLE_ADDRESS;
  }
  if (Ip->V6.DnsCount != 0) {
    V6Flags |= MBIM_IP_CONFIGURATION_AVAILABLE_DNS;
  }
  if (Ip->V6.Mtu != 0) {
    V6Flags |= MBIM_IP_CONFIGURATION_AVAILABLE_MTU;
  }
  MwU32(W, V4Flags);
  MwU32(W, V6Flags);
  /* Offsets 12..48 are filled once the data is placed. */
  for (I = 0; I < 10U; I++) {
    MwU32(W, 0);
  }
  MwU32(W, Ip->V4.Mtu);
  MwU32(W, Ip->V6.Mtu);
  if (Ip->V4.Present) {
    MwSet32(W, 12, 1);
    MwSet32(W, 16, (uint32_t)W->Len);
    MwU32(W, Ip->V4.PrefixLength);
    MwBytes(W, Ip->V4.Address, 4);
    MwSet32(W, 28, (uint32_t)W->Len);
    MwU32(W, 0);
  }
  if (Ip->V6.Present) {
    MwSet32(W, 20, 1);
    MwSet32(W, 24, (uint32_t)W->Len);
    MwU32(W, Ip->V6.PrefixLength);
    MwBytes(W, Ip->V6.Address, 16);
  }
  if (Ip->V4.DnsCount != 0) {
    MwSet32(W, 36, Ip->V4.DnsCount);
    MwSet32(W, 40, (uint32_t)W->Len);
    for (I = 0; I < Ip->V4.DnsCount; I++) {
      MwBytes(W, Ip->V4.Dns[I], 4);
    }
  }
  if (Ip->V6.DnsCount != 0) {
    MwSet32(W, 44, Ip->V6.DnsCount);
    MwSet32(W, 48, (uint32_t)W->Len);
    for (I = 0; I < Ip->V6.DnsCount; I++) {
      MwBytes(W, Ip->V6.Dns[I], 16);
    }
  }
}

/* AccessString, UserName, Password, Compression and AuthProtocol of the
   structure at Base. */
static void BuildAccess(MW *W, size_t Base, const MBIM_CORE_ACCESS *Access) {
  const size_t Apn = MwOl(W);
  const size_t User = MwOl(W);
  const size_t Password = MwOl(W);
  MwU32(W, MBIM_COMPRESSION_NONE);
  MwU32(W, Access->Auth);
  MwOlString(W, Apn, Base, Access->Apn, sizeof(Access->Apn) - 1U);
  MwOlString(W, User, Base, Access->User, sizeof(Access->User) - 1U);
  MwOlString(W, Password, Base, Access->Password,
             sizeof(Access->Password) - 1U);
}

static void BuildAttachConfig(MBIM_CORE *C, MW *W) {
  size_t Refs;
  uint32_t I;
  MwU32(W, MBIM_CORE_ATTACH_CONTEXTS);
  Refs = W->Len;
  for (I = 0; I < MBIM_CORE_ATTACH_CONTEXTS; I++) {
    (void)MwOl(W);
  }
  for (I = 0; I < MBIM_CORE_ATTACH_CONTEXTS; I++) {
    const size_t Start = W->Len;
    MwU32(W, C->Attach[I].Access.IpType);
    MwU32(W, I); /* Roaming */
    MwU32(W, C->Attach[I].Source);
    BuildAccess(W, Start, &C->Attach[I].Access);
    MwSet32(W, Refs + I * 8U, (uint32_t)Start);
    MwSet32(W, Refs + I * 8U + 4U, (uint32_t)(W->Len - Start));
  }
}

static void BuildAttachStatus(MBIM_CORE *C, MW *W) {
  MwU32(W, PacketClassNow(C) == MBIM_DATA_CLASS_LTE
               ? MBIM_LTE_ATTACH_STATE_ATTACHED
               : MBIM_LTE_ATTACH_STATE_DETACHED);
  MwU32(W, C->LteAccess.IpType);
  BuildAccess(W, 0, &C->LteAccess);
}

static const char *CarrierDefaultApn(const char *Home) {
  static const struct {
    const char *Plmn;
    const char *Apn;
  } Table[] = {
      {"45002", "lte.ktfwing.com"},
      {"45004", "lte.ktfwing.com"},
      {"45005", "lte.sktelecom.com"},
      {"45006", "internet.lguplus.co.kr"},
      {"45008", "lte.ktfwing.com"},
      {"45011", "lte.sktelecom.com"},
  };
  size_t I;
  for (I = 0; I < sizeof(Table) / sizeof(Table[0]); I++) {
    if (StrSame(Home, Table[I].Plmn, 8)) {
      return Table[I].Apn;
    }
  }
  return NULL;
}

static void ProvisionedReset(MBIM_CORE *C) {
  memset(C->Provisioned, 0, sizeof(C->Provisioned));
  C->ProvisionedModified = false;
}

static void ProvisionedSync(MBIM_CORE *C) {
  MBIM_CORE_ACCESS Candidate;
  char Home[8];
  const char *CarrierApn;
  MBIM_CORE_PROVISIONED *Target = NULL;
  uint32_t I;
  if (C->ReadyState != MBIM_SUBSCRIBER_READY_INITIALIZED) {
    return;
  }
  if (!StrSame(C->Imsi, C->ProvisionedImsi, sizeof(C->Imsi))) {
    ProvisionedReset(C);
    memcpy(C->ProvisionedImsi, C->Imsi, sizeof(C->Imsi));
  }
  HomeProviderId(C, Home, sizeof(Home));
  memset(&Candidate, 0, sizeof(Candidate));
  memcpy(Candidate.ContextType, mContextInternet, 16);
  if (C->LteAccess.Apn[0] != '\0') {
    Candidate = C->LteAccess;
    memcpy(Candidate.ContextType, mContextInternet, 16);
  } else if (C->Attach[MBIM_LTE_ATTACH_ROAMING_HOME].Access.Apn[0] != '\0') {
    Candidate = C->Attach[MBIM_LTE_ATTACH_ROAMING_HOME].Access;
    memcpy(Candidate.ContextType, mContextInternet, 16);
  } else if ((CarrierApn = CarrierDefaultApn(Home)) != NULL) {
    Candidate.IpType = MBIM_CONTEXT_IP_TYPE_IPV4V6;
    Candidate.Auth = MBIM_AUTH_PROTOCOL_NONE;
    StrSet(Candidate.Apn, sizeof(Candidate.Apn), CarrierApn,
           StrLen(CarrierApn, sizeof(Candidate.Apn) - 1U));
  } else {
    return;
  }
  for (I = 0; I < MBIM_CORE_PROVISIONED_CONTEXTS; I++) {
    if (C->Provisioned[I].InUse && C->Provisioned[I].Auto) {
      Target = &C->Provisioned[I];
      break;
    }
  }
  if (Target != NULL) {
    Target->Access = Candidate;
    StrSet(Target->ProviderId, sizeof(Target->ProviderId), Home,
           StrLen(Home, sizeof(Target->ProviderId) - 1U));
    return;
  }
  if (C->ProvisionedModified) {
    return;
  }
  for (I = 0; I < MBIM_CORE_PROVISIONED_CONTEXTS; I++) {
    if (!C->Provisioned[I].InUse) {
      Target = &C->Provisioned[I];
      break;
    }
  }
  if (Target == NULL) {
    return;
  }
  memset(Target, 0, sizeof(*Target));
  Target->InUse = true;
  Target->Auto = true;
  Target->ContextId = 1U;
  StrSet(Target->ProviderId, sizeof(Target->ProviderId), Home,
         StrLen(Home, sizeof(Target->ProviderId) - 1U));
  Target->Access = Candidate;
}

static MBIM_CORE_PROVISIONED *ProvisionedFindId(MBIM_CORE *C, uint32_t ContextId) {
  uint32_t I;
  for (I = 0; I < MBIM_CORE_PROVISIONED_CONTEXTS; I++) {
    if (C->Provisioned[I].InUse && C->Provisioned[I].ContextId == ContextId) {
      return &C->Provisioned[I];
    }
  }
  return NULL;
}

static const MBIM_CORE_PROVISIONED *ProvisionedFindType(MBIM_CORE *C,
                                                        const uint8_t *Type) {
  uint32_t I;
  ProvisionedSync(C);
  for (I = 0; I < MBIM_CORE_PROVISIONED_CONTEXTS; I++) {
    if (C->Provisioned[I].InUse &&
        UuidEqual(C->Provisioned[I].Access.ContextType, Type)) {
      return &C->Provisioned[I];
    }
  }
  return NULL;
}

static void BuildProvisionedContexts(const MBIM_CORE *C, MW *W) {
  uint32_t Count = 0;
  size_t Refs;
  uint32_t I;
  uint32_t Out = 0;
  for (I = 0; I < MBIM_CORE_PROVISIONED_CONTEXTS; I++) {
    if (C->Provisioned[I].InUse) {
      Count++;
    }
  }
  MwU32(W, Count);
  Refs = W->Len;
  for (I = 0; I < Count; I++) {
    (void)MwOl(W);
  }
  for (I = 0; I < MBIM_CORE_PROVISIONED_CONTEXTS; I++) {
    const MBIM_CORE_PROVISIONED *P = &C->Provisioned[I];
    size_t Start;
    if (!P->InUse) {
      continue;
    }
    MwPad(W);
    Start = W->Len;
    MwU32(W, P->ContextId);
    MwBytes(W, P->Access.ContextType, 16);
    BuildAccess(W, Start, &P->Access);
    MwSet32(W, Refs + Out * 8U, (uint32_t)Start);
    MwSet32(W, Refs + Out * 8U + 4U, (uint32_t)(W->Len - Start));
    Out++;
  }
}

static void BuildServiceElement(MW *W, size_t RefPos, const uint8_t *Uuid,
                                const uint32_t *Cids, uint32_t Count,
                                bool EventEntry) {
  size_t Start;
  uint32_t I;
  MwPad(W);
  Start = W->Len;
  MwBytes(W, Uuid, 16);
  if (!EventEntry) {
    MwU32(W, 0); /* DssPayload */
    MwU32(W, 0); /* MaxDssInstances */
  }
  MwU32(W, Count);
  for (I = 0; I < Count; I++) {
    MwU32(W, Cids[I]);
  }
  MwSet32(W, RefPos, (uint32_t)Start);
  MwSet32(W, RefPos + 4U, (uint32_t)(W->Len - Start));
}

static void BuildDeviceServices(const MBIM_CORE *C, MW *W) {
  size_t Refs;
  uint32_t I;
  MwU32(W, MBIM_CORE_SERVICES);
  MwU32(W, 0);
  Refs = W->Len;
  for (I = 0; I < MBIM_CORE_SERVICES; I++) {
    (void)MwOl(W);
  }
  for (I = 0; I < MBIM_CORE_SERVICES; I++) {
    BuildServiceElement(W, Refs + I * 8U, mServices[I].Uuid, mServices[I].Cids,
                        I == SVC_EXTENSIONS && (!C->Routes || !C->Routes->ModemId)
                            ? 2U : mServices[I].Count, false);
  }
}

static void BuildSubscribeList(MBIM_CORE *C, MW *W) {
  uint32_t Cids[32];
  uint32_t Count[MBIM_CORE_SERVICES];
  uint32_t Service;
  uint32_t Elements = 0;
  size_t Refs;
  for (Service = 0; Service < MBIM_CORE_SERVICES; Service++) {
    Count[Service] = 0;
    if (C->SubscribeAll || C->SubscribeServiceAll[Service] ||
        C->SubscribeMask[Service] != 0) {
      Elements++;
    }
  }
  MwU32(W, Elements);
  Refs = W->Len;
  for (Service = 0; Service < Elements; Service++) {
    (void)MwOl(W);
  }
  Elements = 0;
  for (Service = 0; Service < MBIM_CORE_SERVICES; Service++) {
    uint32_t Cid;
    if (!(C->SubscribeAll || C->SubscribeServiceAll[Service] ||
          C->SubscribeMask[Service] != 0)) {
      continue;
    }
    if (!C->SubscribeAll && !C->SubscribeServiceAll[Service]) {
      for (Cid = 0; Cid < 32U; Cid++) {
        if ((C->SubscribeMask[Service] & (1U << Cid)) != 0) {
          Cids[Count[Service]++] = Cid;
        }
      }
    }
    BuildServiceElement(W, Refs + Elements * 8U, mServices[Service].Uuid, Cids,
                        Count[Service], true);
    Elements++;
  }
}

/* OID_WWAN_SMS_CONFIGURATION: not initialized until messages can be read. */
static uint32_t SmsStorageNow(const MBIM_CORE *C) {
  return C->SmsReady && C->SmsStorageKnown ? MBIM_SMS_STORAGE_INITIALIZED
                                           : MBIM_SMS_STORAGE_NOT_INITIALIZED;
}

static void BuildSmsConfiguration(MBIM_CORE *C, MW *W) {
  size_t Sc;
  MwU32(W, SmsStorageNow(C));
  MwU32(W, MBIM_SMS_FORMAT_PDU);
  MwU32(W, C->SmsStorageKnown ? C->SmsTotal : 0U);
  MwU32(W, 0);
  Sc = MwOl(W);
  MwOlString(W, Sc, 0, C->Smsc, sizeof(C->Smsc) - 1U);
}

static void BuildSmsRead(MW *W, const MBIM_CORE_SMS_RECORD *Records,
                         uint32_t Count) {
  size_t Refs;
  uint32_t I;
  MwU32(W, MBIM_SMS_FORMAT_PDU);
  MwU32(W, Count);
  Refs = W->Len;
  for (I = 0; I < Count; I++) {
    (void)MwOl(W);
  }
  for (I = 0; I < Count; I++) {
    size_t Start;
    size_t Pdu;
    MwPad(W);
    Start = W->Len;
    MwU32(W, Records[I].AtIndex == AT_INDEX_NONE ? MBIM_MESSAGE_INDEX_NONE
                                                 : Records[I].AtIndex + 1U);
    MwU32(W, Records[I].Status);
    Pdu = MwOl(W);
    MwOlBytes(W, Pdu, Start, Records[I].Pdu, Records[I].PduLength);
    MwSet32(W, Refs + I * 8U, (uint32_t)Start);
    MwSet32(W, Refs + I * 8U + 4U, (uint32_t)(W->Len - Start));
  }
}

static void BuildSmsStatus(MW *W, uint32_t Flag, uint32_t Index) {
  MwU32(W, Flag);
  MwU32(W, Index);
}

/* ------------------------------------------------------------------ */
/* Commands owed to the modem                                          */
/* ------------------------------------------------------------------ */

static void TaskPush(MBIM_CORE *C, uint32_t AtId, uint32_t A, uint32_t B) {
  const bool Release = AtId == MbimAtContextDeactivate ||
                       (AtId == MbimAtAccessLock && A == 0);
  const size_t Limit = Release ? sizeof(C->Tasks) / sizeof(C->Tasks[0]) : MBIM_CORE_TASKS;
  if (Release) {
    for (uint32_t I = 0; I < C->TaskCount; ++I) {
      const MBIM_CORE_TASK *T = &C->Tasks[I];
      if (T->AtId == AtId && T->Args[0] == A && T->Args[1] == B) return;
    }
  }
  if (C->TaskCount >= Limit) {
    C->Stats.FailedAtId = AtId;
    C->Stats.FailedAtResult = AtResultAborted;
    C->Stats.FailedAtError = AT_ENGINE_NO_ERROR_CODE;
    return;
  }
  MBIM_CORE_TASK *T = &C->Tasks[C->TaskCount++];
  T->AtId = AtId;
  T->Args[0] = A;
  T->Args[1] = B;
}

/* The modem still holds the PDNs of a session that ends here. */
static void ReleaseContexts(MBIM_CORE *C, MBIM_CORE_SESSION *S) {
  while (S->AidCount != 0) {
    TaskPush(C, MbimAtContextDeactivate, S->Aids[--S->AidCount], 0);
  }
}

static MBIM_CORE_SESSION *SessionByAid(MBIM_CORE *C, uint32_t Aid) {
  uint32_t I;
  uint32_t J;
  for (I = 0; I < C->Config.MaxSessions; I++) {
    for (J = 0; J < C->Sessions[I].AidCount; J++) {
      if (C->Sessions[I].Aids[J] == Aid) {
        return &C->Sessions[I];
      }
    }
  }
  return NULL;
}

static MBIM_CORE_SESSION *SessionByInterface(MBIM_CORE *C, uint32_t Id) {
  uint32_t I;
  for (I = 0; I < C->Config.MaxSessions; I++) {
    if (C->Sessions[I].State == MBIM_ACTIVATION_STATE_ACTIVATED &&
        C->Sessions[I].InterfaceId == Id) {
      return &C->Sessions[I];
    }
  }
  return NULL;
}

/* ------------------------------------------------------------------ */
/* Indications                                                         */
/* ------------------------------------------------------------------ */

/* ReadyState follows the physical card. IndicatedReadyState belongs to
   the open Windows link, including the answers to early startup queries. */
static void ReportSubscriber(MBIM_CORE *C, const MBIM_CORE_COMMAND *Cmd, uint32_t State) {
  if (!C->Opened) return;
  MW W;
  InfoBegin(C, &W, Cmd == NULL);
  BuildSubscriber(C, &W, State);
  const bool Queued = Cmd ? SendDone(C, Cmd, MBIM_STATUS_SUCCESS, &W)
                          : SendIndication(C, SVC_BASIC, MBIM_CID_SUBSCRIBER_READY_STATUS, &W);
  C->IndicatedReadyState = Queued ? State : VALUE_UNKNOWN;
}

/* Rebuild from the current slot after resubscription or queue pressure.
   Never retain the contents of a previous card's notification. */
static void RetrySubscriberNotice(MBIM_CORE *C) {
  if (C->IndicatedReadyState == VALUE_UNKNOWN && C->Op.Routine != RtSubscriber &&
      Subscribed(C, SVC_BASIC, MBIM_CID_SUBSCRIBER_READY_STATUS))
    ReportSubscriber(C, NULL, C->ReadyState);
}

static void IndicateSubscriber(MBIM_CORE *C) {
  C->ReadyState = ReadyStateNow(C);
  ReportSubscriber(C, NULL, C->ReadyState);
}

static void IndicateConnect(MBIM_CORE *C, uint32_t SessionId) {
  MW W;
  InfoBegin(C, &W, true);
  BuildConnect(C, &W, SessionId);
  SendIndication(C, SVC_BASIC, MBIM_CID_CONNECT, &W);
}

static void IndicateIpConfiguration(MBIM_CORE *C, uint32_t SessionId) {
  MW W;
  InfoBegin(C, &W, true);
  BuildIpConfiguration(C, &W, SessionId);
  SendIndication(C, SVC_BASIC, MBIM_CID_IP_CONFIGURATION, &W);
}

static void IndicateRadio(MBIM_CORE *C) {
  MW W;
  InfoBegin(C, &W, true);
  BuildRadio(C, &W, C->SwRadioOn);
  SendIndication(C, SVC_BASIC, MBIM_CID_RADIO_STATE, &W);
}

static bool SignalMoved(uint32_t Now, uint32_t Last, uint32_t Threshold) {
  if (Now == Last || Threshold == MBIM_SIGNAL_THRESHOLD_DISABLED) {
    return false;
  }
  if (Now == MBIM_RSSI_UNKNOWN || Last == MBIM_RSSI_UNKNOWN) {
    return true;
  }
  return (Now > Last ? Now - Last : Last - Now) >= Threshold;
}

/* NDIS_STATUS_WWAN_SIGNAL_STATE: a change beyond a threshold, at most once
   per interval, and nothing without a network. */
static void SignalEvaluate(MBIM_CORE *C) {
  const uint32_t Interval = C->SignalInterval != MBIM_SIGNAL_THRESHOLD_DISABLED
                                ? C->SignalInterval
                                : SIGNAL_INTERVAL_DEFAULT;
  const uint64_t Due = C->LastSignalIndication + Interval * 1000ULL;
  uint32_t Rssi;
  uint32_t Ber;
  MW W;
  SignalNow(C, &Rssi, &Ber);
  C->SignalAt = 0;
  if (!C->Opened) {
    return;
  }
  if (!C->SwRadioOn || !Registered(C)) {
    C->IndicatedRssi = MBIM_RSSI_UNKNOWN;
    C->IndicatedErrorRate = MBIM_ERROR_RATE_UNKNOWN;
    return;
  }
  /* While the display sleeps, keep the latest sample for queries and
     coalesce the default signal-bar indications. Honor custom thresholds. */
  if ((C->Standby & MbimStandbyDisplayOff) &&
      C->SignalInterval == SIGNAL_INTERVAL_DEFAULT && C->RssiThreshold == RSSI_THRESHOLD_DEFAULT &&
      C->ErrorRateThreshold == MBIM_SIGNAL_THRESHOLD_DISABLED)
    return;
  if (!SignalMoved(Rssi, C->IndicatedRssi, C->RssiThreshold) &&
      !SignalMoved(Ber, C->IndicatedErrorRate, C->ErrorRateThreshold)) {
    return;
  }
  if (C->LastSignalIndication != 0 && C->Now < Due) {
    C->SignalAt = Due;
    return;
  }
  InfoBegin(C, &W, true);
  BuildSignal(C, &W);
  SendIndication(C, SVC_BASIC, MBIM_CID_SIGNAL_STATE, &W);
  C->IndicatedRssi = Rssi;
  C->IndicatedErrorRate = Ber;
  C->LastSignalIndication = C->Now;
}

/* The modem does not tell a partner's network from another: "MB LTE Attach
   Operations" has the context for non-partners apply then. */
static void AttachCondition(MBIM_CORE *C, uint32_t RegisterState) {
  const uint32_t Previous = C->AttachRoaming;
  if (RegisterState == MBIM_REGISTER_STATE_HOME) {
    C->AttachRoaming = MBIM_LTE_ATTACH_ROAMING_HOME;
  } else if (RegisterState == MBIM_REGISTER_STATE_ROAMING) {
    C->AttachRoaming = MBIM_LTE_ATTACH_ROAMING_NON_PARTNER;
  }
  if (memcmp(&C->Attach[C->AttachRoaming].Access, &C->Attach[Previous].Access,
             sizeof(MBIM_CORE_ACCESS)) != 0) {
    C->Jobs |= JOB_ATTACH;
  }
}

/* Preserve the last queued state until the host can receive a change. */
static void IndicateRegistrationState(MBIM_CORE *C, uint32_t State,
                                      uint32_t Class, MW *W) {
  C->RegisterNoticePending = State != C->IndicatedRegisterState ||
      Class != C->IndicatedDataClass ||
      !StrSame(C->ProviderId, C->IndicatedProviderId, sizeof(C->ProviderId));
  if (!C->RegisterNoticePending || !Subscribed(C, SVC_BASIC, MBIM_CID_REGISTER_STATE))
    return;
  InfoBegin(C, W, true);
  BuildRegistration(C, W, 0);
  if (SendIndication(C, SVC_BASIC, MBIM_CID_REGISTER_STATE, W)) {
    C->RegisterNoticePending = false;
    C->IndicatedRegisterState = State;
    C->IndicatedDataClass = Class;
    StrSet(C->IndicatedProviderId, sizeof(C->IndicatedProviderId), C->ProviderId,
           StrLen(C->ProviderId, sizeof(C->ProviderId)));
  }
}

static void IndicatePacketState(MBIM_CORE *C, uint32_t Packet,
                                uint32_t PacketClass, MW *W) {
  C->PacketNoticePending = Packet != C->IndicatedPacketState ||
                           PacketClass != C->IndicatedPacketClass;
  if (!C->PacketNoticePending || !Subscribed(C, SVC_BASIC, MBIM_CID_PACKET_SERVICE))
    return;
  InfoBegin(C, W, true);
  BuildPacketService(C, W, 0);
  if (SendIndication(C, SVC_BASIC, MBIM_CID_PACKET_SERVICE, W)) {
    C->PacketNoticePending = false;
    C->IndicatedPacketState = Packet;
    C->IndicatedPacketClass = PacketClass;
  }
}

/* Retry only notices that could not be queued. Rebuild from the live
   state so an older notice cannot follow a newer SIM or network state. */
static void RetryNetworkIndications(MBIM_CORE *C) {
  if (!C->Opened) return;
  MW W;
  if (C->RegisterNoticePending) {
    uint32_t State, Class;
    RegistrationNow(C, &State, &Class);
    IndicateRegistrationState(C, State, Class, &W);
  }
  if (C->PacketNoticePending)
    IndicatePacketState(C, PacketStateNow(C), PacketClassNow(C), &W);
}

/* Sends REGISTER_STATE, PACKET_SERVICE, LTE_ATTACH_STATUS and SIGNAL_STATE
   indications that changed. */
static void IndicateNetworkChanges(MBIM_CORE *C) {
  uint32_t State;
  uint32_t Class;
  const uint32_t Packet = PacketStateNow(C);
  const uint32_t PacketClass = PacketClassNow(C);
  const bool Lte = PacketClass == MBIM_DATA_CLASS_LTE;
  MW W;
  RegistrationNow(C, &State, &Class);
  if ((C->Standby & MbimStandbyDisplayOff) && (C->Standby & MbimStandbyRegisteredAtEntry) &&
      (!C->SwRadioOn || !Registered(C)))
    C->Standby |= MbimStandbyRegistrationLost;
  AttachCondition(C, State);
  if (C->ReadyState == MBIM_SUBSCRIBER_READY_INITIALIZED && C->SwRadioOn &&
      Registered(C) && !C->Stats.RegistrationElapsedMs && C->InitStartedAt)
    C->Stats.RegistrationElapsedMs = (uint32_t)(C->Now - C->InitStartedAt);
  if (!C->Opened) {
    return;
  }
  IndicateRegistrationState(C, State, Class, &W);
  IndicatePacketState(C, Packet, PacketClass, &W);
  if (Lte != C->IndicatedLte || (Lte && C->LteChanged)) {
    InfoBegin(C, &W, true);
    BuildAttachStatus(C, &W);
    SendIndication(C, SVC_EXTENSIONS, MBIM_CID_LTE_ATTACH_STATUS, &W);
    C->IndicatedLte = Lte;
    C->LteChanged = false;
  }
  SignalEvaluate(C);
}

static void SessionDown(MBIM_CORE *C, uint32_t SessionId, bool Indicate) {
  MBIM_CORE_SESSION *S = &C->Sessions[SessionId];
  bool WasUp = S->State == MBIM_ACTIVATION_STATE_ACTIVATED ||
               S->State == MBIM_ACTIVATION_STATE_DEACTIVATING;
  S->State = MBIM_ACTIVATION_STATE_DEACTIVATED;
  S->AidCount = 0;
  S->InterfaceId = INTERFACE_NONE;
  memset(&S->Ip, 0, sizeof(S->Ip));
  if (WasUp) {
    if (C->Standby & MbimStandbyDisplayOff)
      C->Standby |= MbimStandbySessionEnded;
    if (C->Io.DataSessionChanged != NULL) {
      C->Io.DataSessionChanged(C->Io.Context, SessionId, false, NULL);
    }
    if (Indicate) {
      IndicateConnect(C, SessionId);
    }
  }
}

static void AllSessionsDown(MBIM_CORE *C) {
  uint32_t I;
  for (I = 0; I < C->Config.MaxSessions; I++) {
    SessionDown(C, I, true);
  }
}

/* The public sequence is also the fence for commands waiting for the port.
   Keep it across radio and SIM resets. No numbers enter MBIM_CORE_SNAPSHOT. */
static void PhoneChanged(MBIM_CORE *C) {
  if (++C->Phone.Sequence == 0) {
    C->Phone.Sequence = 1;
  }
}

static void PhoneFinish(MBIM_CORE *C, uint32_t Result) {
  memset(C->QueuedDial, 0, sizeof(C->QueuedDial));
  C->PhoneQueueUntil = 0;
  C->QueuedSequence = 0;
  C->Phone.Pending = 0;
  C->Phone.Result = Result;
  PhoneChanged(C);
}

static void PhoneReset(MBIM_CORE *C, bool ClearSms) {
  uint32_t Sequence = C->Phone.Sequence;
  uint32_t Events = C->Phone.SmsEvents;
  bool Interrupted = C->Phone.Pending != 0;
  memset(&C->Phone, 0, sizeof(C->Phone));
  C->Phone.Version = MDM_PHONE_VERSION;
  C->Phone.Sequence = Sequence;
  C->Phone.SmsEvents = ClearSms ? 0 : Events;
  C->CallId = 0;
  C->VoiceValidUntil = 0;
  C->CallCheckAt = 0;
  C->Jobs &= ~(JOB_IMS_QUERY | JOB_CALL_QUERY);
  PhoneFinish(C, Interrupted ? AtResultAborted : AtResultOk);
}

static bool PhoneOnline(const MBIM_CORE *C) {
  return C->ModemState == MbimModemReady && C->InitDone && C->SwRadioOn &&
         !C->SimAbsent && C->ReadyState == MBIM_SUBSCRIBER_READY_INITIALIZED;
}

static bool PhoneNumberValid(const char *Text, size_t Length) {
  size_t Start = Length && Text[0] == '+' ? 1U : 0U;
  return Length < sizeof(((MDM_PHONE_REQUEST *)0)->Number) &&
         AllDigits(Text + Start, Length - Start);
}

static bool PhoneAllowed(const MBIM_CORE *C, uint32_t Action) {
  if (!PhoneOnline(C) || (C->Jobs & JOB_SUBSCRIBER) ||
      ReadyStateNow(C) != MBIM_SUBSCRIBER_READY_INITIALIZED) {
    return false;
  }
  switch (Action) {
  case MDM_PHONE_ACTION_DIAL:
    return C->Phone.State == MDM_PHONE_STATE_IDLE &&
           C->Phone.Ims == MDM_PHONE_IMS_REGISTERED &&
           !(C->Jobs & JOB_IMS_QUERY);
  case MDM_PHONE_ACTION_ANSWER:
    return C->Phone.State == MDM_PHONE_STATE_RINGING;
  case MDM_PHONE_ACTION_HANGUP:
    return C->Phone.State != MDM_PHONE_STATE_IDLE &&
           C->Phone.State != MDM_PHONE_STATE_ENDING;
  case MDM_PHONE_ACTION_REFRESH:
    return true;
  default:
    return false;
  }
}

static void PhoneIms(MBIM_CORE *C, uint32_t Ims) {
  if (C->Phone.Ims != Ims) {
    C->Phone.Ims = Ims;
    PhoneChanged(C);
  }
}

/* TS 27.007 8.71. +CIREG: <n>,<reg_info>[,<ext_info>] vs
   +CIREGU: <reg_info>[,<ext_info>]. The capability bitmap is not a
   registration flag. */
static uint32_t ParseIms(const char *Body, size_t Len, bool Query) {
  FIELD F[4];
  size_t N = AtFields(Body, Len, F, 4);
  size_t I = Query ? 1U : 0U;
  uint32_t V;
  if (N <= I || N > I + 2U ||
      (Query && (F[0].Quoted || !FieldU32(&F[0], &V) || V > 2U)) ||
      F[I].Quoted || !FieldU32(&F[I], &V) || V > 1U) {
    return MDM_PHONE_IMS_UNKNOWN;
  }
  return V == 1U ? MDM_PHONE_IMS_REGISTERED : MDM_PHONE_IMS_NOT_REGISTERED;
}

static void PhoneState(MBIM_CORE *C, uint32_t State, uint32_t Id) {
  if (State == MDM_PHONE_STATE_IDLE || (C->CallId && Id && C->CallId != Id) ||
      (State == MDM_PHONE_STATE_RINGING && C->Phone.State == MDM_PHONE_STATE_DIALING) ||
      (State == MDM_PHONE_STATE_DIALING && C->Phone.State == MDM_PHONE_STATE_RINGING)) {
    memset(C->Phone.Number, 0, sizeof(C->Phone.Number));
  }
  if (State != C->Phone.State || C->CallId != Id) {
    if (++C->CallEpoch == 0) ++C->CallEpoch;
    if (State != MDM_PHONE_STATE_ACTIVE) C->VoiceValidUntil = 0;
    C->Phone.State = State;
    C->CallId = Id;
    PhoneChanged(C);
  }
  C->CallCheckAt = 0;
  if (State == MDM_PHONE_STATE_DIALING) {
    C->CallCheckAt = C->Now + PHONE_DIAL_POLL_MS;
  } else if (State == MDM_PHONE_STATE_RINGING) {
    C->CallCheckAt = C->Now + PHONE_RING_POLL_MS;
  } else if (State == MDM_PHONE_STATE_ACTIVE) {
    /* The AP must not run a microphone indefinitely on one old CLCC. */
    C->CallCheckAt = C->Now + 4000U;
  }
}

static void PhoneRing(MBIM_CORE *C, uint32_t Id) {
  if (C->Phone.State == MDM_PHONE_STATE_IDLE) {
    C->Phone.Result = AtResultOk;
    PhoneState(C, MDM_PHONE_STATE_RINGING, Id);
    if ((C->Op.Routine == RtPhone || C->Op.Routine == RtCallQuery) &&
        C->Op.AtId != MbimAtImsQuery) {
      C->Op.Superseded = true;
    }
  } else if (C->Phone.State == MDM_PHONE_STATE_RINGING &&
             (!Id || !C->CallId || Id == C->CallId)) {
    PhoneState(C, MDM_PHONE_STATE_RINGING, Id ? Id : C->CallId);
  }
}

/* +CLIP follows RING. Never copy the alpha tag, subaddress, a withheld
   number or a truncated dial string into the status interface. */
static void PhoneClip(MBIM_CORE *C, const char *Body, size_t Len) {
  FIELD F[6];
  uint32_t Type, Validity;
  size_t N = AtFields(Body, Len, F, 6);
  char Number[sizeof(C->Phone.Number)] = {0};
  if (C->Phone.State != MDM_PHONE_STATE_RINGING) {
    return;
  }
  if (N >= 2U && FieldU32(&F[1], &Type) &&
      (N < 6U || (FieldU32(&F[5], &Validity) && Validity == 0)) &&
      PhoneNumberValid(F[0].P, F[0].N)) {
    size_t Prefix = Type == 145U && F[0].P[0] != '+' ? 1U : 0U;
    if (F[0].N + Prefix < sizeof(Number)) {
      if (Prefix) {
        Number[0] = '+';
      }
      memcpy(Number + Prefix, F[0].P, F[0].N);
    }
  }
  if (memcmp(C->Phone.Number, Number, sizeof(Number)) != 0) {
    memcpy(C->Phone.Number, Number, sizeof(Number));
    PhoneChanged(C);
  }
}

static void PhoneDisconnected(MBIM_CORE *C, AT_RESULT Result) {
  if ((C->Op.Routine == RtPhone || C->Op.Routine == RtCallQuery) &&
      C->Op.AtId != MbimAtImsQuery) {
    C->Op.Superseded = true;
  }
  C->Jobs &= ~JOB_CALL_QUERY;
  if (C->Phone.State != MDM_PHONE_STATE_IDLE) {
    bool NormalRelease = C->Phone.State == MDM_PHONE_STATE_ENDING ||
        (C->Phone.State == MDM_PHONE_STATE_ACTIVE && Result == AtResultNoCarrier);
    C->Phone.Result = NormalRelease ? AtResultOk : Result;
    PhoneState(C, MDM_PHONE_STATE_IDLE, 0);
  }
}

static void PhoneUrc(MBIM_CORE *C, const char *Line, size_t Len,
                     const char *Body, size_t BodyLen) {
  FIELD F[2];
  size_t N;
  uint32_t Id, Event;
  AT_RESULT Result;
  uint32_t Error;
  if (!PhoneOnline(C)) {
    return;
  }
  if (LineIs(Line, Len, "+CIREGU")) {
    uint32_t Ims = ParseIms(Body, BodyLen, false);
    if (Ims != MDM_PHONE_IMS_UNKNOWN) {
      if (C->Op.AtId == MbimAtImsQuery) {
        C->Op.Superseded = true;
      }
      PhoneIms(C, Ims);
    }
  } else if (LineIs(Line, Len, "+CLCCS") || LineIs(Line, Len, "+CLCC")) {
    /* A mismatched prefix was dispatched as a URC, not a query row. */
    if (C->Op.AtId == MbimAtCallList || C->Op.AtId == MbimAtCallListExtended) {
      C->Op.QueryInvalid = true;
    }
  } else if (LineIs(Line, Len, "+EIMSREGINFO")) {
    /* Stock enables report_eimsreginfo_urc but reads registration with
       CIREG?. Do not interpret vendor-specific fields or retain URIs. */
    C->Jobs |= JOB_IMS_QUERY;
  } else if (Len == 4U && memcmp(Line, "RING", 4) == 0) {
    PhoneRing(C, 0);
  } else if (LineIs(Line, Len, "+CRING")) {
    N = AtFields(Body, BodyLen, F, 2);
    if (N && FieldIs(&F[0], "VOICE") &&
        (N == 1U || (FieldU32(&F[1], &Id) && Id && Id <= 7U))) {
      PhoneRing(C, N == 1U ? 0 : Id);
    }
  } else if (LineIs(Line, Len, "+CLIP")) {
    PhoneClip(C, Body, BodyLen);
  } else if (LineIs(Line, Len, "+ECPI")) {
    /* libmtk-ril RmcCallControlUrcHandler::handleECPI and
       shouldNotifyCallStateChanged. A progress event requests a fresh
       list. Even event 6 alone is insufficient to declare an active call. */
    if (AtFields(Body, BodyLen, F, 2) != 2U || !FieldU32(&F[0], &Id) ||
        !Id || Id > 7U || !FieldU32(&F[1], &Event)) {
      return;
    }
    if (Event == 0) {
      PhoneRing(C, Id);
    } else if (Event == 133U) {
      if (!C->CallId || C->CallId == Id) {
        PhoneDisconnected(C, AtResultNoCarrier);
      }
    } else if (Event == 2U || Event == 6U || Event == 254U ||
               (Event >= 130U && Event <= 132U)) {
      C->Jobs |= JOB_CALL_QUERY;
    }
  } else if (AtEngineParseFinal(Line, Len, &Result, &Error) &&
             (Result == AtResultNoCarrier || Result == AtResultBusy ||
              Result == AtResultNoAnswer || Result == AtResultNoDialtone)) {
    PhoneDisconnected(C, Result);
  }
}

enum { RecoveryIdle, RecoveryRadio, RecoveryPacket };
static const uint32_t mRecoveryDelays[] = {1000U, 3000U, 10000U};
#define RECOVERY_ATTEMPTS (sizeof(mRecoveryDelays) / sizeof(mRecoveryDelays[0]))

static bool IsDeferredActivation(const MBIM_CORE_COMMAND *Cmd) {
  return Cmd->Routine == RtConnect && Cmd->DueMs != 0;
}

static bool RecoveryAllowedWhileIdle(const MBIM_CORE *C) {
  if (!(C->Standby & MbimStandbyDisplayOff)) return true;
  for (uint32_t I = 0; I < C->PendingCount; ++I)
    if (IsDeferredActivation(&C->Pending[I])) return true;
  return false;
}

static void SetRecovery(MBIM_CORE *C, uint32_t Phase) {
  C->Stats.RecoveryPhase = Phase;
  C->RecoveryAt = 0;
  C->RecoveryTries = 0;
}

/* Poll for RF or registration with a finite budget. A new Windows OFF
   cancels the pending work. Never select a network or activate data here. */
static void RetryRecovery(MBIM_CORE *C) {
  if (!C->RecoveryAt && C->DesiredRadioOn && C->AcceptedRadioOn &&
      C->ReadyState == MBIM_SUBSCRIBER_READY_INITIALIZED &&
      RecoveryAllowedWhileIdle(C) && C->RecoveryTries < RECOVERY_ATTEMPTS)
    C->RecoveryAt = C->Now + mRecoveryDelays[C->RecoveryTries++];
}

static void ClearSimCache(MBIM_CORE *C) {
  uint32_t I;
  SimInvalidate(C);
  C->Imsi[0] = '\0';
  C->Iccid[0] = '\0';
  C->NumberCount = 0;
  C->Pin1Known = false;
  C->StandbyDataInterrupted = false;
  SetRecovery(C, RecoveryIdle);
  C->MncLength = 0;
  C->Spn[0] = '\0';
  for (I = 0; I < 4U; I++) {
    C->Retries[I] = MBIM_PIN_ATTEMPTS_UNKNOWN;
  }
  C->Smsc[0] = '\0';
  C->SmsUsed = 0;
  C->SmsTotal = 0;
  C->SmsReady = false;
  C->SmsStorageKnown = false;
  C->IndicatedSmsStorage = 0;
  C->SmsRecordCount = 0;
  PhoneReset(C, true);
  C->SubscriberAt = C->SimNoticeQuietUntil = 0;
  C->SimBusyTries = C->SimTimeoutTries = 0;
  C->AttachRoaming = MBIM_LTE_ATTACH_ROAMING_HOME;
  memset(&C->LteAccess, 0, sizeof(C->LteAccess));
}

static void ClearSubscriberNetwork(MBIM_CORE *C) {
  C->Jobs &= ~JOB_DEFERRED_REGISTRATION;
  memset(C->Reg, 0, sizeof(C->Reg));
  C->ProviderId[0] = '\0';
  C->ProviderName[0] = '\0';
  C->AttachState = 0;
  C->Rssi = C->ErrorRate = VALUE_UNKNOWN;
  C->SignalAt = 0;
  AllSessionsDown(C);
}

static void ConfirmSimRemoval(MBIM_CORE *C) {
  /* Outstanding AT commands can finish on the wire without publishing old SIM state. */
  C->SimGeneration++;
  C->SimAbsent = true;
  C->Cpin = CpinNotInserted;
  ClearSimCache(C);
  C->Jobs &= ~(JOB_REGISTRATION | JOB_INITIAL_REGISTRATION | JOB_SMS_SETUP | JOB_ATTACH);
  ClearSubscriberNetwork(C);
  C->ReadyState = ReadyStateNow(C);
  if (C->ReadyState != C->IndicatedReadyState) {
    IndicateSubscriber(C);
  }
  IndicateNetworkChanges(C);
}

/* ------------------------------------------------------------------ */
/* Operations                                                          */
/* ------------------------------------------------------------------ */

static bool OpUsesSim(uint32_t Routine) {
  switch (Routine) {
  case RtSubscriber:
  case RtPinQuery:
  case RtPinSet:
  case RtPinList:
  case RtHomeProvider:
  case RtRegistration:
  case RtRegisterSet:
  case RtPacketQuery:
  case RtPacketSet:
  case RtConnect:
  case RtDisconnect:
  case RtAttach:
  case RtAttachSet:
  case RtSmsSetup:
  case RtSmsConfigQuery:
  case RtSmsConfigSet:
  case RtSmsRead:
  case RtSmsSend:
  case RtSmsDelete:
  case RtSmsStoreStatus:
  case RtPhone:
  case RtImsQuery:
  case RtCallQuery:
    return true;
  default:
    return false;
  }
}

static bool OpLostSim(const MBIM_CORE *C) {
  return OpUsesSim(C->Op.Routine) && C->Op.SimGeneration != C->SimGeneration;
}

static void OpGoto(MBIM_CORE *C, uint32_t Step) {
  C->Op.Step = Step;
  C->Op.Result = AtResultOk;
  C->Op.Error = AT_ENGINE_NO_ERROR_CODE;
}

static void OpStart(MBIM_CORE *C, uint32_t Routine,
                    const MBIM_CORE_COMMAND *Cmd) {
  memset(&C->Op, 0, sizeof(C->Op));
  C->Op.Routine = Routine;
  C->Op.SimGeneration = Cmd != NULL ? Cmd->SimGeneration : C->SimGeneration;
  if (Cmd != NULL) {
    C->Op.Command = *Cmd;
    C->Op.HasCommand = true;
  }
  OpGoto(C, 0);
}

static void OpDone(MBIM_CORE *C) {
  C->Op.Routine = RtNone;
  C->Op.InFlight = false;
  C->Op.HasCommand = false;
}

static void RecordFailure(MBIM_CORE *C) {
  C->Stats.FailedAtId = C->Op.AtId;
  C->Stats.FailedAtResult = C->Op.Result;
  C->Stats.FailedAtError = C->Op.Error;
}

/* Send command Id; step Next sees its result. */
static void OpIssue(MBIM_CORE *C, uint32_t Next, uint32_t Id,
                    const AT_ARG *Args, size_t Count) {
  const AT_ENTRY *E = &mAt[Id];
  MBIM_CORE_OP *Op = &C->Op;
  char Text[AT_ENGINE_MAX_COMMAND];
  OpGoto(C, Next);
  Op->AtId = Id;
  Op->GotLine = false;
  Op->QueryInvalid = false;
  Op->Tag = (++C->AtSeq << 8) | Id;
  if (Op->Routine == RtInit)
    C->Stats.LastInitAtId = Id;
  if (!AtFormat(Text, sizeof(Text), E->Format, Args, Count)) {
    Op->Result = AtResultError;
    RecordFailure(C);
  } else if (AtEngineSubmit(&C->At, Text, E->Prefix, NULL, E->TimeoutMs,
                            Op->Tag, C->Now) != AtSubmitOk) {
    Op->Result = AtResultIoError;
    RecordFailure(C);
  } else {
    Op->InFlight = true;
  }
}

static bool OpOk(const MBIM_CORE *C) {
  return C->Op.Result == AtResultOk || C->Op.Result == AtResultConnect;
}

static uint32_t OpStatus(const MBIM_CORE *C) {
  return StatusFromAt(C->Op.Result, C->Op.Error);
}

static bool OpRespond(MBIM_CORE *C, uint32_t Status, const MW *W) {
  return C->Op.HasCommand && SendDone(C, &C->Op.Command, Status, W);
}

static void OpRespondStatus(MBIM_CORE *C, uint32_t Status) {
  OpRespond(C, Status, NULL);
}

/* ------------------------------------------------------------------ */
/* AT line parsers                                                     */
/* ------------------------------------------------------------------ */

/*
 * +EREG:  [<n>,]<stat>[,<lac>,<ci>,<eAct>,<existence>,<roam>
 *         [,<cause_type>,<reject_cause>]]
 * +EGREG: [<n>,]<stat>[,<tac>,<ci>,<eAct>,<rac>,<existence>,<roam>
 *         [,<cause_type>,<reject_cause>]]
 * <n> only answers a query, but an unsolicited line can arrive inside one.
 */
static void ParseRegistration(MBIM_CORE *C, uint32_t Domain, const char *Body,
                              size_t Len, bool Query) {
  MBIM_CORE_REGISTRATION *R = &C->Reg[Domain];
  const size_t Cause = Domain == REG_PS ? 7U : 6U;
  FIELD F[MAX_FIELDS];
  size_t K = AtFields(Body, Len, F, MAX_FIELDS);
  size_t S = 0;
  uint32_t V;
  uint32_t Stat;
  if (Query && K >= 2U && !F[1].Quoted && FieldU32(&F[1], &V)) {
    S = 1;
  }
  if (!FieldU32(&F[S], &Stat)) {
    return;
  }
  if (Domain == REG_PS && RegKind(R->Stat) <= 1U && RegKind(Stat) > 1U) {
    memset(&C->LteAccess, 0, sizeof(C->LteAccess)); /* LTE_ATTACH_STATUS */
  }
  R->Stat = Stat;
  if (Domain == REG_PS && RegKind(Stat) <= 1U && C->SwRadioOn &&
      C->DesiredRadioOn && C->Stats.RecoveryPhase == RecoveryPacket) {
    C->StandbyDataInterrupted = false;
    SetRecovery(C, RecoveryIdle);
  }
  if (K > S + 3U && FieldU32(&F[S + 3U], &V)) {
    R->Act = V;
  } else if (RegKind(Stat) > 1U) {
    R->Act = 0;
  }
  R->RejectCause = 0;
  if (RegKind(Stat) > 1U && K > S + Cause + 1U &&
      FieldU32(&F[S + Cause], &V) && V == 0 &&
      FieldU32(&F[S + Cause + 1U], &V)) {
    R->RejectCause = V;
  }
  if (Domain == REG_PS && RegKind(Stat) > 1U && C->AttachState == 1U) {
    C->AttachState = ATTACH_UNKNOWN;
  }
}

static void ParseOperator(MBIM_CORE *C, const char *Body, size_t Len) {
  FIELD F[MAX_FIELDS];
  size_t K = AtFields(Body, Len, F, MAX_FIELDS);
  uint32_t Mode;
  uint32_t Format;
  if (FieldU32(&F[0], &Mode)) {
    C->CopsMode = Mode;
  }
  if (K < 3U || F[2].N == 0 || !FieldU32(&F[1], &Format)) {
    C->ProviderId[0] = '\0';
    C->ProviderName[0] = '\0';
    return;
  }
  if (Format == 2U) {
    if (AllDigits(F[2].P, F[2].N) && F[2].N <= 6U) {
      StrSet(C->ProviderId, sizeof(C->ProviderId), F[2].P, F[2].N);
    }
  } else {
    FieldCopyPrintable(&F[2], C->ProviderName, sizeof(C->ProviderName));
  }
}

static void ParseProviderScan(MBIM_CORE *C, const char *Body, size_t Len) {
  size_t I = 0;
  while (I < Len && C->ProviderCount < MBIM_CORE_PROVIDERS) {
    size_t Open;
    size_t Close;
    bool Quote = false;
    FIELD F[6];
    size_t K;
    uint32_t Stat;
    while (I < Len && Body[I] != '(') {
      I++;
    }
    if (I >= Len) {
      break;
    }
    Open = I;
    Close = Open + 1U;
    while (Close < Len && (Quote || Body[Close] != ')')) {
      if (Body[Close] == '"') {
        Quote = !Quote;
      }
      Close++;
    }
    if (Close >= Len) {
      break;
    }
    K = AtFields(Body + Open + 1U, Close - Open - 1U, F, 6);
    if (K >= 4U && F[1].Quoted && FieldU32(&F[0], &Stat) &&
        AllDigits(F[3].P, F[3].N) && F[3].N <= 6U) {
      uint32_t J;
      bool Duplicate = false;
      for (J = 0; J < C->ProviderCount; J++) {
        if (StrLen(C->Providers[J].Id, 8) == F[3].N &&
            memcmp(C->Providers[J].Id, F[3].P, F[3].N) == 0) {
          if (Stat == 2U) {
            C->Providers[J].Stat = 2U;
          }
          Duplicate = true;
          break;
        }
      }
      if (!Duplicate) {
        MBIM_CORE_PROVIDER *P = &C->Providers[C->ProviderCount++];
        memset(P, 0, sizeof(*P));
        StrSet(P->Id, sizeof(P->Id), F[3].P, F[3].N);
        FieldCopyPrintable(F[1].N != 0 ? &F[1] : &F[2], P->Name,
                           sizeof(P->Name));
        P->Stat = Stat;
      }
    }
    I = Close + 1U;
  }
}

static bool CrsmBytes(const char *Body, size_t Len, uint8_t *Out, size_t Cap,
                      size_t *Count) {
  FIELD F[4];
  size_t K = AtFields(Body, Len, F, 4);
  uint32_t Sw1;
  size_t N;
  if (K < 3U || !FieldU32(&F[0], &Sw1) || Sw1 < 0x90U || Sw1 > 0x92U) {
    return false;
  }
  N = HexDecode(F[2].P, F[2].N, Out, Cap);
  if (N == SIZE_MAX) {
    return false;
  }
  *Count = N;
  return true;
}

static void SetIccid(MBIM_CORE *C, const char *S, size_t N) {
  char Out[24];
  size_t O = 0;
  size_t I;
  for (I = 0; I < N && O + 1U < sizeof(Out); I++) {
    if (HexValue(S[I]) >= 0) {
      Out[O++] = S[I];
    }
  }
  while (O != 0 && (Out[O - 1U] == 'F' || Out[O - 1U] == 'f')) {
    O--;
  }
  if (O >= 10U && O <= MBIM_SIM_ICCID_MAX_CHARS) {
    StrSet(C->Iccid, sizeof(C->Iccid), Out, O);
  }
}

static void ParseSpn(MBIM_CORE *C, const uint8_t *B, size_t N) {
  size_t O = 0;
  size_t I;
  if (N < 2U) {
    return;
  }
  if (B[1] == 0x80U) {
    for (I = 2; I + 1U < N && O + 1U < sizeof(C->Spn); I += 2) {
      uint16_t U = (uint16_t)((B[I] << 8) | B[I + 1U]);
      if (U == 0xFFFFU || U == 0) {
        break;
      }
      C->Spn[O++] = U >= 0x20U && U < 0x7FU ? (char)U : '?';
    }
  } else {
    for (I = 1; I < N && O + 1U < sizeof(C->Spn); I++) {
      uint8_t G = B[I];
      char Ch;
      if (G == 0xFFU) {
        break;
      }
      if ((G >= 0x41U && G <= 0x5AU) || (G >= 0x61U && G <= 0x7AU) ||
          (G >= 0x25U && G <= 0x3FU) || G == 0x20U || G == 0x21U ||
          G == 0x22U || G == 0x23U) {
        Ch = (char)G;
      } else if (G == 0x00U) {
        Ch = '@';
      } else if (G == 0x02U) {
        Ch = '$';
      } else if (G == 0x11U) {
        Ch = '_';
      } else {
        Ch = '?';
      }
      C->Spn[O++] = Ch;
    }
  }
  C->Spn[O] = '\0';
}

/* +CGCONTRDP: <aid>,<bearer>,<apn>,<address>,<gateway>,<dns1>,<dns2>. Only
   the name servers matter: +EPDN has the rest. */
static void ParseNameServers(MBIM_CORE *C, const char *Body, size_t Len) {
  FIELD F[MAX_FIELDS];
  size_t K = AtFields(Body, Len, F, MAX_FIELDS);
  uint32_t Aid;
  size_t I;
  if (!FieldU32(&F[0], &Aid) || Aid != C->Op.Aux) {
    return;
  }
  for (I = 5; I < 7U && I < K; I++) {
    uint8_t Addr[16];
    uint32_t Prefix;
    uint32_t Family = ParseAddress(F[I].P, F[I].N, Addr, &Prefix);
    if (Family != 0) {
      IpAddDns(&C->Op.Ip, Family, Addr);
    }
  }
}

/*
 * +EPDN: <aid>, "new", <rat>, <interface>, <mtu>, <type>[, "<address>"]...
 * +EPDN: <aid>, "update", <interface>, <type>[, "<address>"]...
 * +EPDN: <aid>, "deact_info", <cause>
 * +EPDN: <aid>, "err", <cause>
 */
static void ParsePdn(MBIM_CORE *C, const char *Body, size_t Len) {
  MBIM_CORE_OP *Op = &C->Op;
  FIELD F[MAX_FIELDS];
  size_t K = AtFields(Body, Len, F, MAX_FIELDS);
  uint32_t V;
  uint32_t Mtu = 0;
  size_t I;
  if (K < 3U || !FieldU32(&F[0], &V) || V != Op->Aux) {
    return;
  }
  if (FieldIs(&F[1], "err") || FieldIs(&F[1], "deact_info")) {
    (void)FieldU32(&F[2], &Op->Cause);
    return;
  }
  if (FieldIs(&F[1], "new") && K >= 6U && FieldU32(&F[3], &V)) {
    (void)FieldU32(&F[4], &Mtu);
    I = 6;
  } else if (FieldIs(&F[1], "update") && K >= 4U && FieldU32(&F[2], &V)) {
    I = 4;
  } else {
    return;
  }
  Op->InterfaceId = V;
  for (; I < K; I++) {
    uint8_t Addr[16];
    uint32_t Prefix;
    const uint32_t Family = ParseAddress(F[I].P, F[I].N, Addr, &Prefix);
    if (Family != 0) {
      IpSetAddress(&Op->Ip, Family, Addr, Prefix);
      *(Family == 4U ? &Op->Ip.V4.Mtu : &Op->Ip.V6.Mtu) = Mtu;
    }
  }
}

static void ParseSmsLine(MBIM_CORE *C, const char *Line, size_t Len) {
  MBIM_CORE_OP *Op = &C->Op;
  if (Line[0] == '+') {
    const char *Body;
    size_t BodyLen;
    FIELD F[4];
    size_t K;
    uint32_t A;
    uint32_t B;
    AtBody(Line, Len, &Body, &BodyLen);
    K = AtFields(Body, BodyLen, F, 4);
    Op->SmsHeaderPending = false;
    if (LineIs(Line, Len, "+CMGL")) {
      if (K >= 2U && FieldU32(&F[0], &A) && FieldU32(&F[1], &B)) {
        Op->SmsHeaderIndex = A;
        Op->SmsHeaderStatus = B;
        Op->SmsHeaderPending = true;
      }
    } else if (LineIs(Line, Len, "+CMGR")) {
      if (K >= 1U && FieldU32(&F[0], &B)) {
        Op->SmsHeaderIndex = Op->Aux;
        Op->SmsHeaderStatus = B;
        Op->SmsHeaderPending = true;
      }
    }
    return;
  }
  if (Op->SmsHeaderPending) {
    Op->SmsHeaderPending = false;
    if (C->SmsRecordCount >= MBIM_CORE_SMS_RECORDS) {
      return;
    }
    {
      MBIM_CORE_SMS_RECORD *R = &C->SmsRecords[C->SmsRecordCount];
      size_t N = HexDecode(Line, Len, R->Pdu, sizeof(R->Pdu));
      if (N == SIZE_MAX || N == 0) {
        return;
      }
      R->AtIndex = Op->SmsHeaderIndex;
      R->Status = Op->SmsHeaderStatus <= 3U ? Op->SmsHeaderStatus
                                            : MBIM_SMS_STATUS_OLD;
      R->PduLength = (uint32_t)N;
      C->SmsRecordCount++;
    }
  }
}

/*
 * +ECSQ: <sig1>,<sig2>,<rssi>,<rscp>,<ecn0>,<rsrq>,<rsrp>,<eAct>,...; powers
 * in quarter dBm, 1 = none. libmtk-ril.so updateSignalStrength takes the RSCP
 * for UMTS and the RSSI otherwise, and <sig2> as the GSM bit error rate.
 */
static void ParseSignal(MBIM_CORE *C, const char *Body, size_t Len) {
  FIELD F[MAX_FIELDS];
  size_t K = AtFields(Body, Len, F, MAX_FIELDS);
  uint32_t Act;
  uint32_t Ber;
  int32_t Power;
  if (K < 8U || !FieldU32(&F[7], &Act)) {
    return;
  }
  C->Rssi = VALUE_UNKNOWN;
  C->ErrorRate = VALUE_UNKNOWN;
  if (FieldI32(&F[(Act & 0xFCU) != 0 ? 3 : 2], &Power) && Power != 1) {
    /* ((Power >> 2) + 113) >> 1 */
    Power = (Power < 0 ? -((3 - Power) / 4) : Power / 4) + 113;
    C->Rssi = Power <= 0 ? 0U : Power >= 62 ? 31U : (uint32_t)Power / 2U;
  }
  if ((Act & 0x3U) != 0 && FieldU32(&F[1], &Ber)) {
    C->ErrorRate = Ber;
  }
}

/* The fields after "<Event>" of a +CGEV line; 0 for another event. */
static size_t EventFields(const char *Body, size_t Len, const char *Event,
                          FIELD *F, size_t Max) {
  const size_t N = StrLen(Event, 32);
  return Len > N && memcmp(Body, Event, N) == 0
             ? AtFields(Body + N, Len - N, F, Max)
             : 0;
}

/* "ME PDN ACT <aid>[, <reason>[, <other aid>]]", once or twice, answers
   +EAPNACT=1. FALSE for another event. */
static bool ParseActivated(MBIM_CORE *C, const char *Body, size_t Len) {
  MBIM_CORE_SESSION *S = &C->Sessions[C->Op.Command.P.Connect.SessionId];
  FIELD F[3];
  const size_t K = EventFields(Body, Len, "ME PDN ACT ", F, 3);
  size_t I;
  for (I = 0; I < K; I += 2) {
    uint32_t Aid;
    if (FieldU32(&F[I], &Aid) && SessionByAid(C, Aid) == NULL &&
        S->AidCount < MBIM_CORE_AIDS) {
      S->Aids[S->AidCount++] = Aid;
    }
  }
  return K != 0;
}

static void PacketEvent(MBIM_CORE *C, const char *Body, size_t Len);

/* TS 27.007 8.74 and 7.18. This interface can control one voice call.
   Refuse ambiguous lists, multiparty, held, data and unsupported calls
   before issuing any command with side effects. Do not retain SDP or URIs. */
static void ParseCallList(MBIM_CORE_OP *Op, const char *Line, size_t Len,
                          const char *Body, size_t BodyLen) {
  FIELD F[8];
  bool Extended = Op->AtId == MbimAtCallListExtended;
  size_t N = AtFields(Body, BodyLen, F, 8);
  uint32_t Id, Dir, Mode, Stat, Mpty, State;
  if (Op->QueryInvalid || Op->QueryCallId ||
      !LineIs(Line, Len, Extended ? "+CLCCS" : "+CLCC") ||
      N < (Extended ? 8U : 5U) ||
      !FieldU32(&F[0], &Id) || Id == 0 || Id > 7U ||
      !FieldU32(&F[1], &Dir) || Dir > 1U ||
      !FieldU32(&F[Extended ? 5 : 3], &Mode) ||
      !FieldU32(&F[Extended ? 6 : 2], &Stat) ||
      !FieldU32(&F[Extended ? 7 : 4], &Mpty) || Mpty != 0) {
    Op->QueryInvalid = true;
    return;
  }
  if (Extended) {
    uint32_t Present, Negotiation;
    /* CS voice, or an IMS audio media description without CS mode. */
    bool Audio = Mode == 0 && F[4].Quoted && F[4].N >= 7U &&
                 memcmp(F[4].P, "m=audio", 7) == 0 &&
                 (F[4].N == 7U || F[4].P[7] == ' ' || F[4].P[7] == '\\');
    if (!FieldU32(&F[2], &Present) || Present > 1U ||
        !FieldU32(&F[3], &Negotiation) || Negotiation > 4U ||
        (Mode != 1U && !Audio)) {
      Op->QueryInvalid = true;
      return;
    }
    if (Stat == 6U) {
      State = MDM_PHONE_STATE_ACTIVE;
    } else if (!Dir && Stat >= 2U && Stat <= 4U) {
      State = MDM_PHONE_STATE_DIALING;
    } else if (Dir && Stat == 5U) {
      State = MDM_PHONE_STATE_RINGING;
    } else if (Stat == 1U || (Stat >= 7U && Stat <= 10U)) {
      return;
    } else {
      Op->QueryInvalid = true;
      return;
    }
  } else if (Mode != 0) {
    Op->QueryInvalid = true;
    return;
  } else if (Stat == 0) {
    State = MDM_PHONE_STATE_ACTIVE;
  } else if (!Dir && (Stat == 2U || Stat == 3U)) {
    State = MDM_PHONE_STATE_DIALING;
  } else if (Dir && Stat == 4U) {
    State = MDM_PHONE_STATE_RINGING;
  } else {
    Op->QueryInvalid = true;
    return;
  }
  Op->QueryCallId = Id;
  Op->QueryCallState = State;
}

static void ParseAtLine(MBIM_CORE *C, const char *Line, size_t Len) {
  MBIM_CORE_OP *Op = &C->Op;
  const char *Body;
  size_t BodyLen;
  FIELD F[MAX_FIELDS];
  size_t K;
  uint32_t V;
  uint8_t Bytes[32];
  size_t N;
  AtBody(Line, Len, &Body, &BodyLen);
  switch (Op->AtId) {
  case MbimAtImsQuery:
    if (LineIs(Line, Len, "+CIREG") && !Op->GotLine) {
      Op->QueryIms = ParseIms(Body, BodyLen, true);
    } else {
      Op->QueryInvalid = true;
    }
    break;
  case MbimAtCallListExtended:
  case MbimAtCallList:
    ParseCallList(Op, Line, Len, Body, BodyLen);
    break;
  case MbimAtImei:
    if (!Op->GotLine) {
      CopyIdentity(C->Imei, sizeof(C->Imei), Line, Len);
    }
    break;
  case MbimAtFirmware:
    if (!Op->GotLine) {
      CopyIdentity(C->Firmware, sizeof(C->Firmware), Line, Len);
    }
    break;
  case MbimAtRadioQuery:
    K = AtFields(Body, BodyLen, F, 2);
    Op->QueryInvalid = K < 1U || !FieldU32(&F[0], &V);
    if (!Op->QueryInvalid) Op->Aux = V;
    break;
  case MbimAtPinQuery:
    if (LineIs(Line, Len, "+CPIN")) {
      C->Cpin = CpinFromText(Body, BodyLen);
      if (C->Cpin == CpinNotInserted) {
        ConfirmSimRemoval(C);
      }
    }
    break;
  case MbimAtPinRetries: /* PIN1, PIN2, PUK1, PUK2 */
    K = AtFields(Body, BodyLen, F, 4);
    if (K >= 4U) {
      uint32_t I;
      for (I = 0; I < 4U; I++) {
        if (FieldU32(&F[I], &V)) {
          C->Retries[I] = V;
        }
      }
    }
    break;
  case MbimAtFacilityQuery:
    K = AtFields(Body, BodyLen, F, 2);
    if (K >= 1U && FieldU32(&F[0], &V)) {
      C->Pin1Enabled = V == 1U;
      C->Pin1Known = true;
    }
    break;
  case MbimAtImsi:
    if (!Op->GotLine) {
      char Imsi[24];
      CopyIdentity(Imsi, sizeof(Imsi), Line, Len);
      N = StrLen(Imsi, sizeof(Imsi));
      if (N >= 6U && N <= 15U && AllDigits(Imsi, N)) {
        StrSet(C->Imsi, sizeof(C->Imsi), Imsi, N);
      }
    }
    break;
  case MbimAtIccid:
    K = AtFields(Body, BodyLen, F, 2);
    if (K >= 1U) {
      SetIccid(C, F[0].P, F[0].N);
    }
    break;
  case MbimAtOwnNumbers:
    K = AtFields(Body, BodyLen, F, 3);
    if (K >= 2U && F[1].N != 0 && C->NumberCount < 2U) {
      FieldCopyPrintable(&F[1], C->Numbers[C->NumberCount],
                         sizeof(C->Numbers[0]));
      C->NumberCount++;
    }
    break;
  case MbimAtSimAd:
    if (CrsmBytes(Body, BodyLen, Bytes, sizeof(Bytes), &N) && N >= 4U) {
      V = Bytes[3] & 0x0FU;
      if (V == 2U || V == 3U) {
        C->MncLength = V;
      }
    }
    break;
  case MbimAtSimSpn:
    if (CrsmBytes(Body, BodyLen, Bytes, sizeof(Bytes), &N)) {
      ParseSpn(C, Bytes, N);
    }
    break;
  case MbimAtCsQuery:
    ParseRegistration(C, REG_CS, Body, BodyLen, true);
    break;
  case MbimAtPsQuery:
    ParseRegistration(C, REG_PS, Body, BodyLen, true);
    break;
  case MbimAtCopsQuery:
    ParseOperator(C, Body, BodyLen);
    break;
  case MbimAtCopsScan:
    ParseProviderScan(C, Body, BodyLen);
    break;
  case MbimAtAttachQuery:
    K = AtFields(Body, BodyLen, F, 2);
    if (K >= 1U && FieldU32(&F[0], &V)) {
      C->AttachState = V != 0 ? 1U : 0U;
    }
    break;
  case MbimAtSignal:
    ParseSignal(C, Body, BodyLen);
    break;
  case MbimAtContextActivate:
    if (!ParseActivated(C, Body, BodyLen)) {
      PacketEvent(C, Body, BodyLen);
    }
    break;
  case MbimAtContextDeactivate:
    if (EventFields(Body, BodyLen, "ME PDN DEACT ", F, 1) == 0 ||
        !FieldU32(&F[0], &V) || V != Op->Aux) {
      PacketEvent(C, Body, BodyLen);
    }
    break;
  case MbimAtInterfaceInfo:
  case MbimAtContextCause:
    ParsePdn(C, Body, BodyLen);
    break;
  case MbimAtContextRead:
    ParseNameServers(C, Body, BodyLen);
    break;
  case MbimAtSmscQuery:
    K = AtFields(Body, BodyLen, F, 2);
    if (K >= 1U) {
      FieldCopyPrintable(&F[0], C->Smsc, sizeof(C->Smsc));
    }
    break;
  case MbimAtSmsStorage:
    /* +CPMS? returns store,used,total. The numeric-only +CPMS= reply
       selects the stores and is not used as a capacity query. */
    K = AtFields(Body, BodyLen, F, 3);
    if (Op->GotLine || !LineIs(Line, Len, "+CPMS") || K != 3U ||
        !F[0].Quoted || !F[0].N || !FieldU32(&F[1], &Op->QuerySmsUsed) ||
        !FieldU32(&F[2], &Op->QuerySmsTotal) ||
        Op->QuerySmsUsed > Op->QuerySmsTotal) {
      Op->QueryInvalid = true;
    }
    break;
  case MbimAtSmsList:
  case MbimAtSmsReadIndex:
    ParseSmsLine(C, Line, Len);
    break;
  case MbimAtSmsSend:
    K = AtFields(Body, BodyLen, F, 2);
    if (K >= 1U && FieldU32(&F[0], &V)) {
      Op->SmsReference = V;
    }
    break;
  default:
    break;
  }
}

/* ------------------------------------------------------------------ */
/* AtEngine callbacks                                                  */
/* ------------------------------------------------------------------ */

static bool CoreAtWrite(void *Context, const uint8_t *Data, size_t Length) {
  MBIM_CORE *Core = Context;
  return Core->Io.AtWrite != NULL &&
         Core->Io.AtWrite(Core->Io.Context, Data, Length);
}

static void CoreAtLine(void *Context, uint32_t Tag, const char *Line,
                       size_t Length) {
  MBIM_CORE *C = Context;
  MBIM_CORE_OP *Op = &C->Op;
  if (!Op->InFlight || Tag != Op->Tag) {
    return;
  }
  if (!OpLostSim(C)) {
    ParseAtLine(C, Line, Length);
    Op->GotLine = true;
  } else if (LineIs(Line, Length, "+CGEV")) {
    const char *Body;
    size_t BodyLen;
    AtBody(Line, Length, &Body, &BodyLen);
    PacketEvent(C, Body, BodyLen);
  }
}

static void CoreAtComplete(void *Context, uint32_t Tag, AT_RESULT Result,
                           uint32_t ErrorCode, uint32_t Flags) {
  MBIM_CORE *C = Context;
  MBIM_CORE_OP *Op = &C->Op;
  if (!Op->InFlight || Tag != Op->Tag) {
    return;
  }
  if (Flags & AT_COMPLETE_TRUNCATED) {
    Op->QueryInvalid = true;
  }
  Op->InFlight = false;
  Op->Result = Result;
  Op->Error = ErrorCode;
  if (Op->AtId == MbimAtRadioQuery && Result == AtResultOk && Op->GotLine && !Op->QueryInvalid) {
    /* CFUN can confirm that the modem is off. CFUN=1 cannot
       confirm which radio bits are on in a shared modem. */
    const bool Shared = C->Routes && C->Routes->Available == SIM_COUNT;
    if (Op->Aux == 1U && !Shared)
      C->SwRadioOn = true;
    else if (Op->Aux == 0U || Op->Aux == 4U)
      C->SwRadioOn = false;
  }
  /* A new RING may follow the final in this same receive buffer. */
  if (Op->Routine == RtPhone && !OpLostSim(C) &&
      (Result == AtResultNoCarrier ||
       ((Op->AtId == MbimAtDial || Op->AtId == MbimAtAnswer) &&
        (Result == AtResultBusy || Result == AtResultNoAnswer ||
         Result == AtResultNoDialtone)))) {
    PhoneDisconnected(C, Result);
  }
  if (Op->Routine == RtInit && Op->AtId == MbimAtImei &&
      Result == AtResultOk && Op->GotLine && C->Imei[0])
    C->Stats.InitFlags |= MbimInitDeviceIdRead;
  if (Op->Routine == RtInit && Op->AtId == MbimAtFirmware && Result != AtResultAborted) {
    C->Stats.InitFlags |= MbimInitFirmwareQueryDone;
    if (Result == AtResultOk && Op->GotLine && C->Firmware[0])
      C->Stats.InitFlags |= MbimInitFirmwareRead;
  }
  if (Op->AtId == MbimAtSmsStorage && !OpLostSim(C)) {
    C->SmsStorageKnown = Result == AtResultOk && Op->GotLine &&
                         !Op->QueryInvalid && Op->QuerySmsTotal != 0;
    C->SmsUsed = C->SmsStorageKnown ? Op->QuerySmsUsed : 0;
    C->SmsTotal = C->SmsStorageKnown ? Op->QuerySmsTotal : 0;
  }
  if (Result == AtResultTimeout) {
    C->Stats.AtTimeouts++;
  }
  if (Result != AtResultOk && Result != AtResultConnect) {
    RecordFailure(C);
    if (OpUsesSim(Op->Routine) && !OpLostSim(C) &&
        StatusFromAt(Result, ErrorCode) == MBIM_STATUS_SIM_NOT_INSERTED) {
      ConfirmSimRemoval(C);
    }
  }
}

/* A class-0 message comes with the event, NDIS_STATUS_WWAN_SMS_RECEIVE. */
static void UrcNewMessage(MBIM_CORE *C, const char *Pdu, size_t PduLen) {
  MBIM_CORE_SMS_RECORD Record;
  size_t N;
  MW W;
  memset(&Record, 0, sizeof(Record));
  N = HexDecode(Pdu, PduLen, Record.Pdu, sizeof(Record.Pdu));
  if (N == SIZE_MAX || N == 0) {
    return;
  }
  C->Phone.SmsEvents++;
  PhoneChanged(C);
  Record.AtIndex = AT_INDEX_NONE;
  Record.Status = MBIM_SMS_STATUS_NEW;
  Record.PduLength = (uint32_t)N;
  C->LastSmsIndex = UINT32_MAX;
  C->Flash = Record;
  C->FlashUntil = C->Now + 60000U;
  InfoBegin(C, &W, true);
  BuildSmsRead(&W, &Record, 1);
  SendIndication(C, SVC_SMS, MBIM_CID_SMS_READ, &W);
}

/* confirmPdnUsage in libmtk-ril.so: the modem holds a change of a context
   until it is answered with +EAPNACT=<mode>,<aid>. */
static void PacketEvent(MBIM_CORE *C, const char *Body, size_t Len) {
  static const struct {
    const char *Event;
    uint32_t Field; /* of the aid */
    uint32_t Mode;
    bool Down;
  } Events[] = {{"NW PDN ACT ", 0, 2, false},
                {"NW PDN DEACT ", 0, 2, true},
                {"ME PDN DEACT ", 0, 2, true},
                {"NW ACT ", 1, 3, false},
                {"NW DEACT ", 1, 2, true}};
  FIELD F[2];
  uint32_t Aid;
  size_t I;
  if (Len >= 9U && (memcmp(Body, "NW DETACH", 9) == 0 ||
                    memcmp(Body, "ME DETACH", 9) == 0)) {
    C->AttachState = 0;
    C->Jobs |= JOB_REGISTRATION;
    AllSessionsDown(C);
    return;
  }
  for (I = 0; I < sizeof(Events) / sizeof(Events[0]); I++) {
    if (EventFields(Body, Len, Events[I].Event, F, 2) > Events[I].Field &&
        FieldU32(&F[Events[I].Field], &Aid)) {
      if (Events[I].Down && SessionByAid(C, Aid) != NULL) {
        TaskPush(C, MbimAtContextCause, Aid, 0); /* ends the session */
      }
      TaskPush(C, MbimAtContextConfirm, Events[I].Mode, Aid);
      return;
    }
  }
}

/* NetAgentService in libmtk-ril.so: the modem activates an interface only
   after the host reported it up, and takes it back the same way.
   +EIF: <id>, ifup, <type>, ... / <id>, ifdown, <n> / <id>, mtu, <n> */
static void InterfaceEvent(MBIM_CORE *C, const char *Body, size_t Len) {
  FIELD F[3];
  uint32_t Id;
  uint32_t V;
  if (AtFields(Body, Len, F, 3) < 3U || !FieldU32(&F[0], &Id) ||
      !FieldU32(&F[2], &V)) {
    return;
  }
  if (FieldIs(&F[1], "ifup")) {
    C->Op.InterfaceUp = true;
    TaskPush(C, MbimAtInterfaceUp, Id, V);
  } else if (FieldIs(&F[1], "ifdown")) {
    TaskPush(C, MbimAtInterfaceDown, Id, 0);
  } else if (FieldIs(&F[1], "mtu")) {
    MBIM_CORE_SESSION *S = SessionByInterface(C, Id);
    if (S != NULL) {
      S->Ip.V4.Mtu = V;
      S->Ip.V6.Mtu = V;
      IndicateIpConfiguration(C, S->Ip.SessionId);
    }
  }
}

/* With mode 3 enabled a readback starts with 3,<stat>, followed
 * by the two location strings when present. URCs start with <stat>.
 * A delayed readback must never turn mode 3 into a registration denial. */
static bool RegistrationReadback(const char *Body, size_t Len) {
  FIELD Fields[MAX_FIELDS];
  const size_t N = AtFields(Body, Len, Fields, MAX_FIELDS);
  uint32_t Mode, State;
  if (N < 2 || Fields[0].Quoted || Fields[1].Quoted ||
      !FieldU32(&Fields[0], &Mode) || Mode != 3U ||
      !FieldU32(&Fields[1], &State) ||
      (State > 10U && State != 103U && State != 104U)) return false;
  return N == 2 || (N >= 4 && (Fields[2].Quoted || !Fields[2].N) &&
                    (Fields[3].Quoted || !Fields[3].N));
}

static void CoreAtUrc(void *Context, const char *Line, size_t Length,
                      const char *Pdu, size_t PduLength) {
  MBIM_CORE *C = Context;
  const char *Body;
  size_t BodyLen;
  FIELD F[3];
  uint32_t V;
  MW W;
  AtBody(Line, Length, &Body, &BodyLen);
  if (LineIs(Line, Length, "+EREG") || LineIs(Line, Length, "+EGREG")) {
    if (!C->SimAbsent) {
      const uint32_t Domain = LineIs(Line, Length, "+EREG") ? REG_CS : REG_PS;
      if (RegistrationReadback(Body, BodyLen)) {
        const uint32_t Expected = Domain == REG_CS ? MbimAtCsQuery : MbimAtPsQuery;
        C->Stats.RegistrationReadbacks++;
        if (C->Op.InFlight && C->Op.AtId == Expected &&
            !C->Op.GotLine && !OpLostSim(C)) {
          ParseRegistration(C, Domain, Body, BodyLen, true);
          C->Op.GotLine = true;
        }
        return;
      }
      const MBIM_CORE_REGISTRATION Before = C->Reg[Domain];
      ParseRegistration(C, Domain, Body, BodyLen, false);
      const MBIM_CORE_REGISTRATION *Current = &C->Reg[Domain];
      /* A notification echo during the refresh already in progress
         cannot require another identical set of registration queries. */
      if (C->Op.Routine == RtRegistration && Current->Stat == Before.Stat &&
          Current->Act == Before.Act && Current->RejectCause == Before.RejectCause)
        return;
      /* A repeated home registration normally initiates six AT commands.
         Only defer it when both service and radio technology are unchanged.
         A real change, including roaming, still refreshes the operator now. */
      const bool Repeat = RegKind(Current->Stat) == 0U && Current->Stat == Before.Stat &&
                          Current->Act == Before.Act && !Before.RejectCause;
      if (Repeat && C->SwRadioOn && C->DesiredRadioOn && C->ProviderId[0] &&
          C->ReadyState == MBIM_SUBSCRIBER_READY_INITIALIZED &&
          ((C->Standby & MbimStandbyDisplayOff) || C->IdleHint))
        C->Jobs |= JOB_DEFERRED_REGISTRATION;
      else
        C->Jobs |= JOB_REGISTRATION;
    }
  } else if (LineIs(Line, Length, "+CPIN") ||
             LineIs(Line, Length, "+ESIMS")) {
    const bool Pin = Line[1] == 'C';
    const uint32_t State = Pin ? CpinFromText(Body, BodyLen) : CpinUnknown;
    MBIM_CORE_OP *Op = &C->Op;
    if (State == CpinNotInserted) {
      if (!C->SimAbsent) {
        ConfirmSimRemoval(C);
        C->Jobs |= JOB_SUBSCRIBER;
      }
      return;
    }
    /* The event pipe and the command pipe have independent ordering.
       A status belongs only to this live query on this physical card.
       Removal and an explicit command failure always take precedence. */
    if (Op->Routine == RtSubscriber && Op->Step == 1 &&
        Op->AtId == MbimAtPinQuery && !OpLostSim(C) &&
        !Op->GotLine && State != CpinUnknown &&
        Op->InFlight) {
      C->Cpin = State;
      Op->GotLine = true;
      C->Stats.PinFromEvent++;
      return;
    }
    /* Do not let each poll create another chain of polls. Keep the
       original deadline and retry budget, even for repeated ESIMS. */
    if (!OpLostSim(C) &&
        (Op->Routine == RtSubscriber || C->SubscriberAt ||
         C->Now < C->SimNoticeQuietUntil)) {
      C->Stats.SimNoticesMerged++;
      return;
    }
    C->SimBusyTries = C->SimTimeoutTries = 0;
    C->Jobs |= JOB_SUBSCRIBER;
  } else if (LineIs(Line, Length, "+ECSQ")) {
    ParseSignal(C, Body, BodyLen);
    if (C->InitDone) {
      SignalEvaluate(C);
    }
  } else if (LineIs(Line, Length, "+CMTI")) {
    /* Any other is in the store: the host reads it (NDIS_STATUS_WWAN_SMS_
       STATUS). */
    if (!C->SimAbsent && C->ReadyState == MBIM_SUBSCRIBER_READY_INITIALIZED &&
        AtFields(Body, BodyLen, F, 3) == 2U && F[0].Quoted && F[0].N &&
        FieldU32(&F[1], &V)) {
      if (V >= UINT32_MAX - 1U) return;
      C->LastSmsIndex = V + 1U;
      C->Phone.SmsEvents++;
      PhoneChanged(C);
      InfoBegin(C, &W, true);
      BuildSmsStatus(&W, MBIM_SMS_STATUS_FLAG_NEW_MESSAGE, V + 1U);
      SendIndication(C, SVC_SMS, MBIM_CID_SMS_MESSAGE_STORE_STATUS, &W);
    }
  } else if (LineIs(Line, Length, "+CMT")) {
    if (!C->SimAbsent && C->ReadyState == MBIM_SUBSCRIBER_READY_INITIALIZED &&
        Pdu && AtFields(Body, BodyLen, F, 3) == 2U &&
        FieldU32(&F[1], &V) && V && V <= PduLength / 2U) {
      UrcNewMessage(C, Pdu, PduLength);
    }
  } else if (LineIs(Line, Length, "+CGEV")) {
    PacketEvent(C, Body, BodyLen);
  } else if (LineIs(Line, Length, "+EIF")) {
    InterfaceEvent(C, Body, BodyLen);
  } else if (LineIs(Line, Length, "+EIAREG")) {
    /* ME ATTACH "<apn>",<type>,<number> */
    if (EventFields(Body, BodyLen, "ME ATTACH ", F, 2) == 2U) {
      FieldCopyPrintable(&F[0], C->LteAccess.Apn, sizeof(C->LteAccess.Apn));
      C->LteAccess.IpType =
          FieldIs(&F[1], "IP")     ? MBIM_CONTEXT_IP_TYPE_IPV4
          : FieldIs(&F[1], "IPV6") ? MBIM_CONTEXT_IP_TYPE_IPV6
                                   : MBIM_CONTEXT_IP_TYPE_IPV4V6;
      ProvisionedSync(C);
      C->LteChanged = true;
      C->Jobs |= JOB_REGISTRATION;
    }
  } else if (LineIs(Line, Length, "+EIND")) {
    if (AtFields(Body, BodyLen, F, 1) >= 1U && FieldU32(&F[0], &V)) {
      if (V == 128U) { /* the modem takes commands */
        C->ModemReadyUrc = true;
        C->Stats.InitFlags |= MbimInitReadyUrc;
        C->InitAt = 0;
      } else if (V == 1U && !C->SimAbsent &&
                 C->ReadyState == MBIM_SUBSCRIBER_READY_INITIALIZED) {
        C->Jobs |= JOB_SMS_SETUP;
      }
    }
  } else {
    PhoneUrc(C, Line, Length, Body, BodyLen);
  }
}

/* ------------------------------------------------------------------ */
/* Routines                                                            */
/* ------------------------------------------------------------------ */

static bool Dual(const MBIM_CORE *C) {
  return C->Routes && C->Routes->Available == SIM_COUNT;
}

static void Pump(MBIM_CORE *C);

static bool DataOwner(const MBIM_CORE *C) {
  return !C->Routes || C->Routes->DataSlot == C->Slot;
}

static void StartRadio(MBIM_CORE *C) {
  uint32_t Mask = C->AcceptedRadioOn ? 1U : 0U;
  if (Dual(C)) {
    const bool Second = C->Routes->Executors == SIM_COUNT
        ? C->Routes->Lines[1]->AcceptedRadioOn : C->AcceptedRadioOn;
    if (Second) Mask |= 2U;
  }
  if (Mask == 2U) {
    const AT_ARG Slot = {Mask, NULL};
    OpIssue(C, 3, MbimAtRadioMask, &Slot, 1);
  } else {
    const uint32_t Id = Mask == 3U ? MbimAtBothOn : Mask ? MbimAtRadioOn : MbimAtRadioOff;
    OpIssue(C, 3, Id, NULL, 0);
  }
}

static void RunInit(MBIM_CORE *C) {
  MBIM_CORE_OP *Op = &C->Op;
  switch (Op->Step) {
  case 0:
    OpIssue(C, 1, MbimAtSync, NULL, 0);
    return;
  case 1:
    if (!OpOk(C)) {
      if (++Op->Index < MBIM_CORE_SYNC_ATTEMPTS) {
        OpIssue(C, 1, MbimAtSync, NULL, 0);
        return;
      }
      /* gsm0710muxd exits here and init starts it over. */
      C->Stats.InitFailures++;
      C->ModemReadyUrc = false;
      C->InitAt = C->Now + MBIM_CORE_MODEM_READY_WAIT_MS;
      OpDone(C);
      return;
    }
    Op->Index = 0;
    OpGoto(C, 2);
    return;
  case 2:
    if (Dual(C) && (Op->AtId == MbimAtDataAllow || Op->AtId == MbimAtDataSettings) &&
        !OpOk(C))
      C->DataSetupPending = true;
    /* Never authorize a new packet session on an unconfirmed data assignment. */
    if (Dual(C) && Op->AtId == MbimAtSelectData && !OpOk(C)) {
      C->Routes->SwitchError = OpStatus(C);
      C->Routes->Uncertain = true;
    }
    while (Op->Index < INIT_SEQUENCE_COUNT) {
      if (Dual(C) && C->Slot && Op->Index == 5U && !C->Routes->Lines[0]->InitDone) {
        /* IMEI and firmware are already read for DEVICE_CAPS_V2; wait for
         * slot 0 to finish EBOOT/EPOC/EFUN before configuring slot 1. */
        OpGoto(C, 6);
        Op->WaitUntil = UINT64_MAX;
        return;
      }
      uint32_t Id = mInitSequence[Op->Index++];
      /* Mux negotiation already initialized the physical port. A second
       * ATZ, EBOOT, EPOC or EFUN on the companion line would reset both.
       * Both SIM slots still query firmware (CGMR) and enable attach events
       * (EIAREG) so SIM2 can act as data host on cold boot and attach LTE. */
      if (Id == MbimAtPowerOnCheck && (!Dual(C) || C->Slot)) continue;
      if (Dual(C) && (Id == MbimAtResetProfile ||
          (C->Slot && (Id == MbimAtProtocols || Id == MbimAtBootMode ||
                       Id == MbimAtRadioOff)) ||
          (!DataOwner(C) && (Id == MbimAtDataAllow || Id == MbimAtDataSim ||
                             Id == MbimAtDataSettings)))) continue;
      if (C->Routes && C->Routes->Uncertain &&
          (Id == MbimAtDataSim || Id == MbimAtDataSettings || Id == MbimAtDataAllow)) continue;
      if (Dual(C) && Id == MbimAtDataSim) {
        const AT_ARG Slot = {C->Slot + 1U, NULL};
        OpIssue(C, 2, MbimAtSelectData, &Slot, 1);
      } else {
        OpIssue(C, 2, Id, NULL, 0);
      }
      return;
    }
    if (Dual(C) && C->Slot) {
      const MBIM_CORE *Primary = C->Routes->Lines[0];
      if (C->Routes->Executors < SIM_COUNT) {
        C->DesiredRadioOn = Primary->DesiredRadioOn;
        C->AcceptedRadioOn = Primary->AcceptedRadioOn;
      }
      C->SwRadioOn = C->Routes->DualRadio && C->AcceptedRadioOn &&
                     (Primary->SwRadioOn || !Primary->AcceptedRadioOn);
      OpGoto(C, 4);
      return;
    }
    Op->Index = 0;
    StartRadio(C);
    return;
  case 3:
    if (Op->AtId != MbimAtRadioOff && !OpOk(C) &&
        (Op->Result == AtResultError || Op->Result == AtResultCmeError ||
         Op->Result == AtResultBusy)) {
      if (Op->Index < 2U) {
        Op->Index++;
        Op->WaitUntil = C->Now + 1000U;
        OpGoto(C, 5);
        return;
      }
      if (Op->AtId == MbimAtBothOn) {
        C->Routes->DualRadio = false;
        OpIssue(C, 3, MbimAtRadioOn, NULL, 0);
        return;
      }
    }
    if (OpOk(C)) {
      C->SwRadioOn = Op->AtId == MbimAtBothOn || Op->AtId == MbimAtRadioOn;
      if (Dual(C) && (Op->AtId == MbimAtBothOn || Op->AtId == MbimAtRadioMask))
        C->Routes->DualRadio = true;
    }
    OpIssue(C, 4, MbimAtRadioQuery, NULL, 0);
    return;
  case 5:
    StartRadio(C);
    return;
  case 6:
    if (Dual(C) && C->Routes->Lines[0]->InitDone) {
      OpGoto(C, 2);
      Op->WaitUntil = 0;
    } else {
      Op->WaitUntil = UINT64_MAX;
    }
    return;
  default:
    C->InitDone = true;
    C->Stats.InitFlags |= MbimInitCompleted;
    C->Stats.InitElapsedMs = (uint32_t)(C->Now - C->InitStartedAt);
    C->InitPending = false;
    if (Dual(C) && !C->Slot && Op->AtId == MbimAtRadioQuery &&
        OpOk(C) && Op->GotLine && !Op->QueryInvalid &&
        (Op->Aux == 0U || Op->Aux == 4U))
      C->Routes->DualRadio = false;
    if (C->AcceptedRadioOn && !C->SwRadioOn &&
        (!Dual(C) || !C->Slot || C->Routes->Executors == SIM_COUNT))
      SetRecovery(C, RecoveryRadio);
    C->Jobs |= JOB_SUBSCRIBER | JOB_REGISTRATION | JOB_SIGNAL;
    IndicateRadio(C);
    OpDone(C);
    if (Dual(C) && !C->Slot) {
      MBIM_CORE *Peer = C->Routes->Lines[1];
      if (Peer->Op.Routine == RtInit && Peer->Op.Step == 6U) {
        Peer->Now = C->Now;
        Peer->Op.WaitUntil = 0;
        OpGoto(Peer, 2);
        Pump(Peer);
      }
    }
    return;
  }
}

/* Sends the oldest command owed to the modem. */
static void TaskIssue(MBIM_CORE *C, uint32_t Next) {
  const MBIM_CORE_TASK Task = C->Tasks[0];
  const AT_ARG Args[2] = {{Task.Args[0], NULL}, {Task.Args[1], NULL}};
  C->TaskCount--;
  memmove(&C->Tasks[0], &C->Tasks[1], C->TaskCount * sizeof(C->Tasks[0]));
  C->Op.Aux = Task.Args[0];
  C->Op.Cause = 0;
  OpIssue(C, Next, Task.AtId, Args, 2);
}

/* Its result: a context that is gone ends its session. */
static void TaskFinish(MBIM_CORE *C) {
  MBIM_CORE_SESSION *S;
  uint32_t I;
  if (C->Op.AtId != MbimAtContextCause ||
      (S = SessionByAid(C, C->Op.Aux)) == NULL) {
    return;
  }
  for (I = 0; S->Aids[I] != C->Op.Aux; I++) {
  }
  S->Aids[I] = S->Aids[--S->AidCount];
  ReleaseContexts(C, S);
  S->NwError = NwErrorFromCause(C->Op.Cause);
  SessionDown(C, (uint32_t)(S - C->Sessions), true);
}

static void RunTask(MBIM_CORE *C) {
  if (C->Op.Step == 0) {
    TaskIssue(C, 1);
    return;
  }
  TaskFinish(C);
  OpDone(C);
}

/* "MB LTE Attach Operations": without a configuration the network names the
   access point. */
static void AttachDefaults(MBIM_CORE_ATTACH *Contexts) {
  uint32_t I;
  memset(Contexts, 0, MBIM_CORE_ATTACH_CONTEXTS * sizeof(Contexts[0]));
  for (I = 0; I < MBIM_CORE_ATTACH_CONTEXTS; I++) {
    Contexts[I].Source = MBIM_CONTEXT_SOURCE_MODEM;
  }
}

static void FinishSubscriber(MBIM_CORE *C) {
  /* A lost SIM response takes five seconds to time out. Back off after
     the two fast retries and leave the next attempt to a wake or SIM event. */
  static const uint32_t NoReplyDelay[] = {
      MBIM_CORE_SIM_BUSY_MS, MBIM_CORE_SIM_BUSY_MS, 2000U, 5000U, 15000U};
  const uint32_t Previous = C->ReadyState;
  bool NewCard = false;
  uint32_t State;
  uint32_t I;
  if (!OpLostSim(C) && C->Cpin != CpinNotInserted) {
    C->SimAbsent = false;
  }
  C->SubscriberAt = 0;
  if (C->Cpin == CpinNoReply) {
    if (C->SwRadioOn && C->DesiredRadioOn &&
        C->SimTimeoutTries < sizeof(NoReplyDelay) / sizeof(NoReplyDelay[0])) {
      C->SubscriberAt = C->Now + NoReplyDelay[C->SimTimeoutTries++];
    }
  } else if (C->Cpin == CpinBusy) {
    if (++C->SimBusyTries < MBIM_CORE_SIM_BUSY_TRIES)
      C->SubscriberAt = C->Now + MBIM_CORE_SIM_BUSY_MS;
  } else {
    C->SimBusyTries = C->SimTimeoutTries = 0;
  }
  if (C->Cpin == CpinBusy || C->Cpin == CpinNoReply) {
    C->Jobs &= ~JOB_SUBSCRIBER;
    if (!C->SubscriberAt && C->Cpin == CpinNoReply)
      C->SimNoticeQuietUntil = C->Now + 5000U;
  } else {
    C->SimNoticeQuietUntil = 0;
  }
  if (CpinLocked(C->Cpin)) { /* PIN1 blocked during a session */
    for (I = 0; I < C->Config.MaxSessions; I++) {
      ReleaseContexts(C, &C->Sessions[I]);
    }
    AllSessionsDown(C);
  }
  State = ReadyStateNow(C);
  if (State != MBIM_SUBSCRIBER_READY_INITIALIZED &&
      C->ReadyState == MBIM_SUBSCRIBER_READY_INITIALIZED) {
    if (!C->SimAbsent) SimInvalidate(C);
    C->SmsReady = false;
    C->SmsStorageKnown = false;
    C->Jobs &= ~JOB_SMS_SETUP;
    PhoneReset(C, true);
  }
  C->ReadyState = State;
  if (State == MBIM_SUBSCRIBER_READY_INITIALIZED) {
    if (!C->Stats.SubscriberElapsedMs && C->InitStartedAt)
      C->Stats.SubscriberElapsedMs = (uint32_t)(C->Now - C->InitStartedAt);
    if (!StrSame(C->Imsi, C->AttachImsi, sizeof(C->Imsi))) { /* another SIM */
      NewCard = C->AttachImsi[0] != '\0';
      if (NewCard) {
        SimInvalidate(C);
        ++C->SimGeneration;
        PhoneReset(C, true);
        C->SmsReady = C->SmsStorageKnown = false;
        /* A replacement can be reported without a preceding removal event. */
        ClearSubscriberNetwork(C);
        memset(&C->LteAccess, 0, sizeof(C->LteAccess));
      }
      AttachDefaults(C->Attach);
      memcpy(C->AttachImsi, C->Imsi, sizeof(C->Imsi));
      ProvisionedReset(C);
      memcpy(C->ProvisionedImsi, C->Imsi, sizeof(C->Imsi));
    }
    ProvisionedSync(C);
    if (Previous != State || NewCard) {
      if (C->Stats.RecoveryPhase == RecoveryRadio && C->DesiredRadioOn &&
          !(C->Standby & MbimStandbyDisplayOff))
        C->Jobs |= JOB_RADIO_RESUME;
      C->Jobs |= JOB_ATTACH | JOB_SMS_SETUP | JOB_INITIAL_REGISTRATION;
      if (C->SwRadioOn) {
        C->Jobs |= JOB_IMS_QUERY;
      }
    } else if (!C->Op.HasCommand) { /* the modem reported the SIM anew */
      C->Jobs |= JOB_ATTACH;
    }
  }
  if (C->Op.HasCommand) {
    ReportSubscriber(C, &C->Op.Command, State);
    /* Windows may already have timed out the query behind radio setup.
       An actual transition to ready still warrants its own notification. */
    if (State == MBIM_SUBSCRIBER_READY_INITIALIZED && (Previous != State || NewCard))
      ReportSubscriber(C, NULL, State);
  } else if (State != C->IndicatedReadyState || NewCard) {
    ReportSubscriber(C, NULL, State);
  }
  if (NewCard) IndicateNetworkChanges(C);
  OpDone(C);
}

static void RunSubscriber(MBIM_CORE *C) {
  MBIM_CORE_OP *Op = &C->Op;
  const bool NoReply = Op->Result == AtResultTimeout || Op->Result == AtResultIoError;
  switch (Op->Step) {
  case 0:
    C->SubscriberAt = 0;
    C->Cpin = CpinUnknown;
    OpIssue(C, 1, MbimAtPinQuery, NULL, 0);
    return;
  case 1:
    if (!OpOk(C)) {
      C->Cpin = NoReply ? CpinNoReply : CpinFromError(Op->Result, Op->Error);
    } else if (!Op->GotLine || Op->QueryInvalid || C->Cpin == CpinUnknown) {
      if (!Op->GotLine) C->Stats.PinNoLine++;
      else C->Stats.PinUnparsed++;
      C->Stats.IncompletePin++;
      C->Cpin = CpinNoReply;
    }
    C->NumberCount = 0;
    C->Imsi[0] = '\0';
    C->Iccid[0] = '\0';
    if (CpinSimUsable(C->Cpin)) {
      OpIssue(C, 2, MbimAtImsi, NULL, 0);
    } else if (CpinLocked(C->Cpin)) {
      OpIssue(C, 4, MbimAtIccid, NULL, 0);
    } else {
      OpGoto(C, 4);
    }
    return;
  case 2:
    if (!OpOk(C) || C->Imsi[0] == '\0') {
      /* A partial line without a final OK cannot establish readiness. */
      C->Imsi[0] = '\0';
      if (OpOk(C)) C->Stats.EmptySubscriber++;
      /* After CPIN reported a usable card, allow a bare ERROR on the
         subscriber read to use the bounded retry budget. Preserve errors
         that specifically describe a missing, failed or busy card. */
      if (NoReply || Op->Result == AtResultError)
        C->Cpin = CpinNoReply;
      else
        C->Cpin = OpOk(C) ? CpinBusy : CpinFromError(Op->Result, Op->Error);
      OpGoto(C, 4);
      return;
    }
    OpIssue(C, 3, MbimAtIccid, NULL, 0);
    return;
  case 3:
    OpIssue(C, 4, MbimAtOwnNumbers, NULL, 0);
    return;
  default:
    FinishSubscriber(C);
    return;
  }
}

/* Android ends the data calls before it detaches or powers the radio off.
   TRUE while a command for that is under way; the step then runs again. */
static bool ReleaseSessions(MBIM_CORE *C) {
  uint32_t I;
  TaskFinish(C);
  for (I = 0; I < C->Config.MaxSessions; I++) {
    ReleaseContexts(C, &C->Sessions[I]);
  }
  AllSessionsDown(C);
  if (C->TaskCount == 0) {
    return false;
  }
  TaskIssue(C, C->Op.Step);
  return true;
}

/* A network client can rebind while the parent and its SIM state live
   on. Allow a new probe after failure even if RF never went off. */
static void RecoverSubscriber(MBIM_CORE *C) {
  if (C->ReadyState == MBIM_SUBSCRIBER_READY_FAILURE ||
      (C->ReadyState == MBIM_SUBSCRIBER_READY_NOT_INITIALIZED && !C->SubscriberAt)) {
    C->SimBusyTries = C->SimTimeoutTries = 0;
    C->Jobs |= JOB_SUBSCRIBER;
  }
}

enum {
  RadioResumeQuery = 3,
  RadioResumeEnable,
  RadioVerifyOn
};

static void RunRadio(MBIM_CORE *C, bool Set) {
  MBIM_CORE_OP *Op = &C->Op;
  const bool Resume = Op->Routine == RtRadioResume;
  const bool On = Set && (Resume || Op->Command.P.Radio.State == MBIM_RADIO_ON);
  const bool TwoExec = Dual(C) && C->Routes->Executors == SIM_COUNT;
  MW W;
  if (TwoExec && !Resume && On && Op->Step == 0 && C->SwRadioOn && C->AcceptedRadioOn) {
    /* A new MBBCx client requests ON during binding. A matching live
       response avoids rewriting the shared RF mask on both SIMs. */
    OpIssue(C, RadioVerifyOn, MbimAtRadioQuery, NULL, 0);
    return;
  }
  if (Op->Step == RadioVerifyOn) {
    if (Op->Superseded || !C->DesiredRadioOn) {
      OpRespondStatus(C, MBIM_STATUS_BUSY);
      OpDone(C);
      return;
    }
    if (!OpOk(C) || !Op->GotLine || Op->QueryInvalid || Op->Aux != 1U)
      OpGoto(C, RadioResumeEnable);
  }
  if (Resume && Op->Step == 0) {
    if (!C->DesiredRadioOn || Op->Superseded) {
      OpDone(C);
      return;
    }
    OpIssue(C, RadioResumeQuery, MbimAtRadioQuery, NULL, 0);
    return;
  }
  if (Resume && Op->Step == RadioResumeQuery) {
    if (!C->DesiredRadioOn || Op->Superseded) {
      OpDone(C);
      return;
    }
    if (!OpOk(C) || !Op->GotLine || Op->QueryInvalid ||
        (Op->Aux != 0U && Op->Aux != 1U && Op->Aux != 4U)) {
      if (C->Stats.RecoveryPhase == RecoveryRadio) RetryRecovery(C);
      OpDone(C);
      return;
    }
    /* An ON readback cannot replace a successful per-slot RF request.
       Legacy dual SIM exposes one switch for both lines. */
    if (Op->Aux == 1U && (C->SwRadioOn || (Dual(C) && !TwoExec))) {
      if (C->Stats.RecoveryPhase == RecoveryRadio) SetRecovery(C, RecoveryPacket);
      if (C->Stats.RecoveryPhase == RecoveryPacket || !Registered(C))
        C->Jobs |= JOB_INITIAL_REGISTRATION;
      OpDone(C);
      return;
    }
    if (C->Stats.RecoveryPhase != RecoveryRadio)
      SetRecovery(C, RecoveryRadio);
    ClearSubscriberNetwork(C);
    PhoneReset(C, false);
    IndicateNetworkChanges(C);
    OpGoto(C, RadioResumeEnable);
  }
  const bool Retry = Op->Step == 2;
  if (Op->Step == 0 || Op->Step == RadioResumeEnable || Retry) {
    if (Retry) {
      if (!C->DesiredRadioOn || Op->Superseded) {
        OpRespondStatus(C, MBIM_STATUS_BUSY);
        OpDone(C);
        return;
      }
    } else {
      Op->Index = 0;
      if (!Set) {
        OpIssue(C, 1, MbimAtRadioQuery, NULL, 0);
        return;
      }
      if (!On && ReleaseSessions(C)) return;
    }
    if (TwoExec) {
      const MBIM_CORE *Other = C->Routes->Lines[1U - C->Slot];
      const uint32_t LocalMask = On ? 1U << C->Slot : 0U;
      const uint32_t PeerMask = Other->SwRadioOn && Other->AcceptedRadioOn
          ? 1U << (1U - C->Slot) : 0U;
      const AT_ARG Arg = {LocalMask | PeerMask, NULL};
      Op->Aux = LocalMask | PeerMask;
      OpIssue(C, 1, MbimAtRadioMask, &Arg, 1);
    } else {
      const uint32_t Id = Retry ? Op->AtId :
          On ? (Dual(C) ? MbimAtBothOn : MbimAtRadioOn) : MbimAtRadioOff;
      OpIssue(C, 1, Id, NULL, 0);
    }
    return;
  }
  if (On && !OpOk(C) && C->DesiredRadioOn && !Op->Superseded &&
      (Op->Result == AtResultError || Op->Result == AtResultCmeError ||
       Op->Result == AtResultBusy)) {
    if (Op->Index < 2U) {
      Op->Index++;
      Op->WaitUntil = C->Now + 1000U;
      OpGoto(C, 2);
      return;
    }
    if (Op->AtId == MbimAtBothOn && !TwoExec) {
      OpIssue(C, 1, MbimAtRadioOn, NULL, 0);
      return;
    }
  }
  if (Set && !Resume && Op->HasCommand) {
    if (OpOk(C)) C->AcceptedRadioOn = On;
    else if (!Op->Superseded) C->DesiredRadioOn = C->AcceptedRadioOn;
    if (!On && !OpOk(C)) {
      C->Stats.FailedRadioOff++;
      /* A failed off after session teardown leaves both RF and PS
         unconfirmed. Windows can request CONNECT before this SET ends. */
      if (C->DesiredRadioOn && C->AcceptedRadioOn &&
          (Op->Result == AtResultTimeout || Op->Result == AtResultIoError ||
           (C->Standby & MbimStandbyHostRadioOff))) {
        SetRecovery(C, RecoveryRadio);
        ClearSubscriberNetwork(C);
        IndicateNetworkChanges(C);
        if (!(C->Standby & MbimStandbyDisplayOff) && !Op->Superseded &&
            C->ReadyState == MBIM_SUBSCRIBER_READY_INITIALIZED)
          C->Jobs |= JOB_RADIO_RESUME;
      }
    }
  }
  if (Set && OpOk(C)) {
    const bool RadioRestored = On && !C->SwRadioOn;
    if (!On) SetRecovery(C, RecoveryIdle);
    else if (RadioRestored || C->Stats.RecoveryPhase == RecoveryRadio)
      SetRecovery(C, RecoveryPacket);
    if (TwoExec && RadioRestored && DataOwner(C)) C->DataSetupPending = true;
    if (On && C->DesiredRadioOn) RecoverSubscriber(C);
    C->SwRadioOn = On;
    if (TwoExec) {
      if (Op->Aux == 3U || Op->Aux == 2U) C->Routes->DualRadio = true;
    } else if (Dual(C)) {
      const bool BothOk = On && Op->AtId == MbimAtBothOn;
      C->Routes->DualRadio = BothOk;
      MBIM_CORE *other = C->Routes->Lines[1U - C->Slot];
      other->SwRadioOn = BothOk;
      other->DesiredRadioOn = C->DesiredRadioOn;
      other->AcceptedRadioOn = C->AcceptedRadioOn;
      if (!BothOk) PhoneReset(other, false);
      other->Jobs |= JOB_REGISTRATION |
                     (BothOk ? JOB_IMS_QUERY | JOB_SUBSCRIBER | JOB_SIGNAL : 0);
    }
    C->Jobs |= RadioRestored ? JOB_INITIAL_REGISTRATION : JOB_REGISTRATION;
  }
  if (!C->SwRadioOn) {
    PhoneReset(C, false);
  } else if (Set && On && OpOk(C) && PhoneOnline(C)) {
    C->Jobs |= JOB_IMS_QUERY;
  }
  /* Keep trying an already accepted ON after a failed RF write or
     a readback that found the modem off. Reuse the recovery budget. */
  if ((!Set || !OpOk(C)) && !Op->Superseded && !C->SwRadioOn &&
      C->DesiredRadioOn && C->AcceptedRadioOn) {
    if (C->Stats.RecoveryPhase != RecoveryRadio) {
      SetRecovery(C, RecoveryRadio);
      ClearSubscriberNetwork(C);
      IndicateNetworkChanges(C);
    }
    RetryRecovery(C);
  }
  if (Resume) {
    IndicateRadio(C);
  } else {
    InfoBegin(C, &W, false);
    BuildRadio(C, &W, C->SwRadioOn);
    OpRespond(C, OpStatus(C), &W);
  }
  OpDone(C);
}

/* NDIS_WWAN_PIN_INFO: the statuses a refused operation may have. */
static uint32_t PinStatus(const MBIM_CORE *C) {
  const uint32_t Status = OpStatus(C);
  switch (Status) {
  case MBIM_STATUS_SUCCESS:
  case MBIM_STATUS_BAD_SIM:
  case MBIM_STATUS_NO_DEVICE_SUPPORT:
    return Status;
  case MBIM_STATUS_BUSY: /* the SIM is starting */
    return MBIM_STATUS_NOT_INITIALIZED;
  default:
    return MBIM_STATUS_FAILURE;
  }
}

static void RunPinTail(MBIM_CORE *C, bool Query) {
  MBIM_CORE_OP *Op = &C->Op;
  MW W;
  uint32_t I;
  switch (Op->Step) {
  case STEP_PIN_TAIL:
    for (I = 0; I < 4U; I++) {
      C->Retries[I] = MBIM_PIN_ATTEMPTS_UNKNOWN;
    }
    OpIssue(C, STEP_PIN_TAIL + 1U, MbimAtPinQuery, NULL, 0);
    return;
  case STEP_PIN_TAIL + 1U:
    if (!OpOk(C)) {
      C->Cpin = CpinFromError(Op->Result, Op->Error);
      if (Query) {
        OpRespondStatus(C, PinStatus(C));
        OpDone(C);
        return;
      }
    }
    OpIssue(C, STEP_PIN_TAIL + 2U, MbimAtPinRetries, NULL, 0);
    return;
  default:
    InfoBegin(C, &W, false);
    BuildPinInfo(C, &W,
                 !Query && Op->FinalStatus == MBIM_STATUS_FAILURE &&
                     Op->Command.P.Pin.Operation != MBIM_PIN_OPERATION_ENTER);
    OpRespond(C, Op->FinalStatus, &W);
    if (ReadyStateNow(C) != C->ReadyState) { /* PIN1 or PUK1 blocked */
      C->Jobs |= JOB_SUBSCRIBER;
    }
    OpDone(C);
    return;
  }
}

static void RunPin(MBIM_CORE *C, bool Set) {
  MBIM_CORE_OP *Op = &C->Op;
  const MBIM_CORE_COMMAND *Cmd = &Op->Command;
  const uint32_t Operation = Cmd->P.Pin.Operation;
  AT_ARG Args[2];
  if (Op->Step >= STEP_PIN_TAIL) {
    RunPinTail(C, !Set);
    return;
  }
  memset(Args, 0, sizeof(Args));
  Args[0].S = Cmd->P.Pin.Pin;
  Args[1].S = Cmd->P.Pin.NewPin;
  switch (Op->Step) {
  case 0:
    if (!Set) {
      Op->FinalStatus = MBIM_STATUS_SUCCESS;
      break;
    }
    if (Operation == MBIM_PIN_OPERATION_ENTER) {
      OpIssue(C, 2,
              Cmd->P.Pin.Type == MBIM_PIN_TYPE_PUK1 ? MbimAtPinUnblock
                                                    : MbimAtPinEnter,
              Args, 2);
      return;
    }
    if (Cmd->P.Pin.Type != MBIM_PIN_TYPE_PIN1) { /* as in PIN_LIST */
      OpRespondStatus(C, MBIM_STATUS_NO_DEVICE_SUPPORT);
      OpDone(C);
      return;
    }
    if (CpinLocked(C->Cpin)) {
      Op->FinalStatus = MBIM_STATUS_PIN_REQUIRED;
      break;
    }
    C->Pin1Known = false;
    OpIssue(C, 1, MbimAtFacilityQuery, NULL, 0);
    return;
  case 1:
    if (!C->Pin1Known) {
      Op->FinalStatus = OpOk(C) ? MBIM_STATUS_FAILURE : PinStatus(C);
      break;
    }
    if (Operation == MBIM_PIN_OPERATION_CHANGE) {
      if (!C->Pin1Enabled) {
        Op->FinalStatus = MBIM_STATUS_PIN_DISABLED;
        break;
      }
      OpIssue(C, 2, MbimAtPinChange, Args, 2);
      return;
    }
    if (C->Pin1Enabled == (Operation == MBIM_PIN_OPERATION_ENABLE)) {
      Op->FinalStatus = MBIM_STATUS_SUCCESS; /* nothing to change */
      break;
    }
    Args[0].U = Operation == MBIM_PIN_OPERATION_ENABLE ? 1U : 0U;
    Args[1].S = Cmd->P.Pin.Pin;
    OpIssue(C, 2, MbimAtFacilityLock, Args, 2);
    return;
  default:
    Op->FinalStatus = PinStatus(C);
    if (OpOk(C) && Operation == MBIM_PIN_OPERATION_ENTER) {
      C->SimBusyTries = C->SimTimeoutTries = 0;
      C->Jobs |= JOB_SUBSCRIBER;
    }
    break;
  }
  OpGoto(C, STEP_PIN_TAIL);
}

static void RunPinList(MBIM_CORE *C) {
  const uint32_t Type = CpinPinType(C->Cpin);
  MW W;
  if (Type == MBIM_PIN_TYPE_PIN1 || Type == MBIM_PIN_TYPE_PUK1) {
    C->Pin1Enabled = true; /* and a locked SIM need not answer +CLCK */
    C->Pin1Known = true;
  } else if (C->Op.Step == 0) {
    OpIssue(C, 1, MbimAtFacilityQuery, NULL, 0);
    return;
  } else if (!OpOk(C)) {
    OpRespondStatus(C, OpStatus(C));
    OpDone(C);
    return;
  }
  InfoBegin(C, &W, false);
  BuildPinList(C, &W);
  OpRespond(C, MBIM_STATUS_SUCCESS, &W);
  OpDone(C);
}

static void RunHomeProvider(MBIM_CORE *C) {
  MW W;
  switch (C->Op.Step) {
  case 0:
    if (C->Imsi[0] == '\0') {
      OpIssue(C, 1, MbimAtImsi, NULL, 0);
    } else {
      OpGoto(C, 1);
    }
    return;
  case 1:
    if (C->Imsi[0] == '\0') {
      OpRespondStatus(C, OpOk(C) ? MBIM_STATUS_READ_FAILURE : OpStatus(C));
      OpDone(C);
      return;
    }
    OpIssue(C, 2, MbimAtSimAd, NULL, 0);
    return;
  case 2:
    C->Spn[0] = '\0';
    OpIssue(C, 3, MbimAtSimSpn, NULL, 0);
    return;
  default:
    InfoBegin(C, &W, false);
    BuildHomeProvider(C, &W);
    OpRespond(C, MBIM_STATUS_SUCCESS, &W);
    OpDone(C);
    return;
  }
}

static void RunVisibleProviders(MBIM_CORE *C) {
  uint32_t I;
  MW W;
  if (C->Op.Step == 0) {
    if (!C->SwRadioOn) {
      OpRespondStatus(C, MBIM_STATUS_RADIO_POWER_OFF);
      OpDone(C);
      return;
    }
    /* The scan keeps the one AT channel that a session needs for minutes.
       OID_WWAN_VISIBLE_PROVIDERS has this answer for it. */
    for (I = 0; I < C->Config.MaxSessions; I++) {
      if (C->Sessions[I].State == MBIM_ACTIVATION_STATE_ACTIVATED) {
        OpRespondStatus(C, MBIM_STATUS_BUSY);
        OpDone(C);
        return;
      }
    }
    C->ProviderCount = 0;
    OpIssue(C, 1, MbimAtCopsScan, NULL, 0);
    return;
  }
  if (!OpOk(C)) {
    OpRespondStatus(C, OpStatus(C));
  } else {
    InfoBegin(C, &W, false);
    BuildProviders(C, &W, true);
    OpRespond(C, MBIM_STATUS_SUCCESS, &W);
  }
  OpDone(C);
}

static void RunRegistrationTail(MBIM_CORE *C) {
  MBIM_CORE_OP *Op = &C->Op;
  MW W;
  switch (Op->Step) {
  case STEP_REG_TAIL:
    /* A host query also satisfies scheduled registration refreshes. */
    C->Jobs &= ~(JOB_INITIAL_REGISTRATION | JOB_REGISTRATION | JOB_DEFERRED_REGISTRATION);
    OpIssue(C, STEP_REG_TAIL + 1U, MbimAtPsQuery, NULL, 0);
    return;
  case STEP_REG_TAIL + 1U:
    OpIssue(C, STEP_REG_TAIL + 2U, MbimAtCsQuery, NULL, 0);
    return;
  case STEP_REG_TAIL + 2U:
    if (!Registered(C)) {
      C->ProviderId[0] = '\0';
      C->ProviderName[0] = '\0';
      OpIssue(C, STEP_REG_TAIL + 6U, MbimAtCopsQuery, NULL, 0);
      return;
    }
    OpIssue(C, STEP_REG_TAIL + 3U, MbimAtCopsNumeric, NULL, 0);
    return;
  case STEP_REG_TAIL + 3U:
    OpIssue(C, STEP_REG_TAIL + 4U, MbimAtCopsQuery, NULL, 0);
    return;
  case STEP_REG_TAIL + 4U:
    OpIssue(C, STEP_REG_TAIL + 5U, MbimAtCopsLong, NULL, 0);
    return;
  case STEP_REG_TAIL + 5U:
    OpIssue(C, STEP_REG_TAIL + 6U, MbimAtCopsQuery, NULL, 0);
    return;
  default:
    if (Op->HasCommand) {
      InfoBegin(C, &W, false);
      BuildRegistration(C, &W, Op->Cause);
      OpRespond(C, Op->FinalStatus, &W);
    }
    IndicateNetworkChanges(C);
    if (C->Stats.RecoveryPhase == RecoveryPacket) RetryRecovery(C);
    OpDone(C);
    return;
  }
}

static void RunRegistration(MBIM_CORE *C, bool Set) {
  MBIM_CORE_OP *Op = &C->Op;
  AT_ARG Args[1];
  MW W;
  if (Op->Step >= STEP_REG_TAIL) {
    RunRegistrationTail(C);
    return;
  }
  if (!Set) {
    Op->FinalStatus = MBIM_STATUS_SUCCESS;
    OpGoto(C, STEP_REG_TAIL);
    return;
  }
  if (Op->Step == 0) {
    if (!C->SwRadioOn) {
      InfoBegin(C, &W, false);
      BuildRegistration(C, &W, 0);
      OpRespond(C, MBIM_STATUS_RADIO_POWER_OFF, &W);
      OpDone(C);
      return;
    }
    if (Op->Command.P.Register.Action == MBIM_REGISTER_ACTION_MANUAL) {
      memset(Args, 0, sizeof(Args));
      Args[0].S = Op->Command.P.Register.ProviderId;
      StrSet(C->ManualProviderId, sizeof(C->ManualProviderId), Args[0].S,
             StrLen(Args[0].S, sizeof(Op->Command.P.Register.ProviderId)));
      OpIssue(C, 1, MbimAtCopsManual, Args, 1);
    } else {
      OpIssue(C, 1, MbimAtCopsAuto, NULL, 0);
    }
    return;
  }
  Op->FinalStatus = OpStatus(C);
  Op->Cause = NwErrorFromAt(Op->Result, Op->Error);
  OpGoto(C, STEP_REG_TAIL);
}

static void RunPacket(MBIM_CORE *C, bool Set) {
  MBIM_CORE_OP *Op = &C->Op;
  const bool Attach =
      Op->Command.P.Packet.Action == MBIM_PACKET_SERVICE_ACTION_ATTACH;
  AT_ARG Args[1];
  MW W;
  switch (Op->Step) {
  case 0:
    if (!Set) {
      Op->FinalStatus = MBIM_STATUS_SUCCESS;
      OpGoto(C, STEP_PACKET_TAIL);
      return;
    }
    if (!C->SwRadioOn) {
      InfoBegin(C, &W, false);
      BuildPacketService(C, &W, 0);
      OpRespond(C, MBIM_STATUS_RADIO_POWER_OFF, &W);
      OpDone(C);
      return;
    }
    if (!Attach && ReleaseSessions(C)) {
      return;
    }
    memset(Args, 0, sizeof(Args));
    Args[0].U = Attach ? 1U : 0U;
    OpIssue(C, 1, MbimAtAttachSet, Args, 1);
    return;
  case 1:
    Op->FinalStatus = OpStatus(C);
    Op->Cause = NwErrorFromAt(Op->Result, Op->Error);
    if (OpOk(C)) {
      C->AttachState = Attach ? 1U : 0U;
    }
    OpGoto(C, STEP_PACKET_TAIL);
    return;
  case STEP_PACKET_TAIL:
    OpIssue(C, STEP_PACKET_TAIL + 1U, MbimAtAttachQuery, NULL, 0);
    return;
  case STEP_PACKET_TAIL + 1U:
    OpIssue(C, STEP_PACKET_TAIL + 2U, MbimAtPsQuery, NULL, 0);
    return;
  default:
    InfoBegin(C, &W, false);
    BuildPacketService(C, &W, Op->Cause);
    if (OpRespond(C, Op->FinalStatus, &W) && Op->FinalStatus == MBIM_STATUS_SUCCESS) {
      C->IndicatedPacketState = PacketStateNow(C);
      C->IndicatedPacketClass = PacketClassNow(C);
    }
    IndicateNetworkChanges(C);
    OpDone(C);
    return;
  }
}

static void RunSignal(MBIM_CORE *C) {
  MW W;
  if (C->Op.Step == 0) {
    OpIssue(C, 1, MbimAtSignal, NULL, 0);
    return;
  }
  if (C->Op.HasCommand) {
    InfoBegin(C, &W, false);
    BuildSignal(C, &W);
    OpRespond(C, MBIM_STATUS_SUCCESS, &W);
    SignalNow(C, &C->IndicatedRssi, &C->IndicatedErrorRate);
  } else {
    SignalEvaluate(C);
  }
  OpDone(C);
}

static const MBIM_CORE_ACCESS *SessionAccess(const MBIM_CORE *C, uint32_t Id) {
  const MBIM_CORE_SESSION *S = &C->Sessions[Id];
  return S->State == MBIM_ACTIVATION_STATE_ACTIVATED ||
                 S->State == MBIM_ACTIVATION_STATE_ACTIVATING
             ? &S->Access
             : NULL;
}

/* For the LTE attach on the present network; what a host request brings
   counts before it is stored. */
static const MBIM_CORE_ACCESS *AttachAccess(const MBIM_CORE *C) {
  const MBIM_CORE_ATTACH *Contexts =
      C->Op.Routine == RtAttachSet ? C->Op.Command.P.Attach.Contexts
                                   : C->Attach;
  return &Contexts[C->AttachRoaming].Access;
}

static char Lower(char C) {
  return C >= 'A' && C <= 'Z' ? (char)(C + ('a' - 'A')) : C;
}

/* The modem compares the names in lower case. */
static bool SameAccessPoint(const char *A, const char *B) {
  while (*A != '\0' && Lower(*A) == Lower(*B)) {
    A++;
    B++;
  }
  return *A == *B;
}

/* The sessions before Limit with this access point. */
static uint32_t AccessCount(const MBIM_CORE *C, const char *Apn,
                            uint32_t Limit) {
  uint32_t Count = 0;
  uint32_t I;
  for (I = 0; I < Limit; I++) {
    const MBIM_CORE_ACCESS *Access = SessionAccess(C, I);
    if (Access != NULL && SameAccessPoint(Access->Apn, Apn)) {
      Count++;
    }
  }
  return Count;
}

/* An entry of the modem's list of access points, NULL for none: those of the
   sessions, then the one of the LTE attach. The modem has an entry for the
   empty name itself. */
static const MBIM_CORE_ACCESS *AccessEntry(const MBIM_CORE *C, uint32_t Index) {
  const MBIM_CORE_ACCESS *A;
  if (Index < C->Config.MaxSessions) {
    return SessionAccess(C, Index);
  }
  A = AttachAccess(C);
  if ((A->Apn[0] == '\0' && A->User[0] == '\0' && A->Password[0] == '\0' &&
       A->IpType == MBIM_CONTEXT_IP_TYPE_DEFAULT &&
       A->Auth == MBIM_AUTH_PROTOCOL_NONE) ||
      AccessCount(C, A->Apn, C->Config.MaxSessions) != 0) {
    return NULL;
  }
  return A;
}

static const char *AccessType(const uint8_t *ContextType) {
  static const uint8_t Mms[16] = MBIM_CONTEXT_TYPE_MMS_BYTES;
  static const uint8_t Ims[16] = MBIM_CONTEXT_TYPE_IMS_BYTES;
  return UuidEqual(ContextType, Mms)   ? "mms"
         : UuidEqual(ContextType, Ims) ? "ims"
                                       : "default";
}

/* Issues +EAPNSET (name or parameters) or +EAPNACT=1 for an entry. It has the
   numbers 1 and 2, a further one with the same name 101 and 102 and so on;
   +EAPNACT and +EIAAPN take the first of them less 1. */
static void AccessIssue(MBIM_CORE *C, uint32_t Next, uint32_t Id,
                        uint32_t Index) {
  const MBIM_CORE_ACCESS *Access = AccessEntry(C, Index);
  const uint32_t Number = 1U + 100U * AccessCount(C, Access->Apn, Index);
  AT_ARG Args[5];
  memset(Args, 0, sizeof(Args));
  Args[0].S = Access->Apn;
  if (Id == MbimAtAccessName) {
    Args[1].U = Number;
    Args[2].S = Access->User;
    Args[3].S = Access->Password;
  } else if (Id == MbimAtAccessParameters) {
    Args[1].U = Number + 1U;
    Args[2].S = AccessType(Access->ContextType);
    Args[3].S = Access->IpType == MBIM_CONTEXT_IP_TYPE_IPV4   ? "IP"
                : Access->IpType == MBIM_CONTEXT_IP_TYPE_IPV6 ? "IPV6"
                                                              : "IPV4V6";
    Args[4].U = Access->Auth;
  } else {
    Args[1].S = AccessType(Access->ContextType);
    Args[2].U = Number - 1U;
  }
  OpIssue(C, Next, Id, Args, 5);
}

/* requestSyncApnTable in libmtk-ril.so: the list is replaced as a whole, under
   a lock, before a command refers to it. FALSE when the modem refused. */
static bool RunAccess(MBIM_CORE *C, uint32_t Next) {
  MBIM_CORE_OP *Op = &C->Op;
  AT_ARG Args[1];
  if (!OpOk(C)) {
    return false;
  }
  memset(Args, 0, sizeof(Args));
  switch (Op->Step) {
  case STEP_ACCESS:
    Op->Index = 0;
    Op->AccessLocked = true;
    Args[0].U = 1;
    OpIssue(C, STEP_ACCESS + 1U, MbimAtAccessLock, Args, 1);
    break;
  case STEP_ACCESS + 1U:
    OpIssue(C, STEP_ACCESS + 2U, MbimAtAccessClear, NULL, 0);
    break;
  case STEP_ACCESS + 2U:
    while (Op->Index <= C->Config.MaxSessions &&
           AccessEntry(C, Op->Index) == NULL) {
      Op->Index++;
    }
    if (Op->Index <= C->Config.MaxSessions) {
      AccessIssue(C, STEP_ACCESS + 3U, MbimAtAccessName, Op->Index);
    } else {
      OpIssue(C, STEP_ACCESS + 4U, MbimAtAccessLock, Args, 1);
    }
    break;
  case STEP_ACCESS + 3U:
    if (AccessEntry(C, Op->Index) != NULL) { /* a detach ends the sessions */
      AccessIssue(C, STEP_ACCESS + 2U, MbimAtAccessParameters, Op->Index);
    } else {
      OpGoto(C, STEP_ACCESS + 2U);
    }
    Op->Index++;
    break;
  default:
    Op->AccessLocked = false;
    OpGoto(C, Next);
    break;
  }
  return true;
}

enum { AttachStart = 0, AttachListed, AttachAnswered };

/* handleSetInitialAttachApnRequest in libmtk-ril.so: the modem does not attach
   to LTE before it has an access point for the SIM in use. For an empty name
   the network chooses. */
static void RunAttach(MBIM_CORE *C, bool Set) {
  MBIM_CORE_OP *Op = &C->Op;
  AT_ARG Args[2];
  MW W;
  if (Op->Step == AttachStart) {
    OpGoto(C, AccessEntry(C, C->Config.MaxSessions) != NULL ? STEP_ACCESS
                                                            : AttachListed);
    return;
  }
  if (Op->Step >= STEP_ACCESS && RunAccess(C, AttachListed)) {
    return;
  }
  if (Op->Step == AttachListed) {
    memset(Args, 0, sizeof(Args)); /* the first entry of the name */
    Args[0].S = AttachAccess(C)->Apn;
    OpIssue(C, AttachAnswered, MbimAtAttachAccess, Args, 2);
    return;
  }
  C->Stats.AttachAccess = OpOk(C) ? 1U : 0U;
  if (!OpOk(C)) {
    if (Op->AccessLocked) {
      TaskPush(C, MbimAtAccessLock, 0, 0);
    }
    if (Set) {
      C->Jobs |= JOB_ATTACH; /* the stored one again */
    }
    OpRespondStatus(C, MBIM_STATUS_WRITE_FAILURE);
  } else if (Set) {
    memcpy(C->Attach, Op->Command.P.Attach.Contexts, sizeof(C->Attach));
    ProvisionedSync(C);
    InfoBegin(C, &W, false);
    BuildAttachConfig(C, &W);
    OpRespond(C, MBIM_STATUS_SUCCESS, &W);
  }
  OpDone(C);
}

static void ConnectRespond(MBIM_CORE *C, uint32_t Status) {
  MW W;
  InfoBegin(C, &W, false);
  BuildConnect(C, &W, C->Op.Command.P.Connect.SessionId);
  OpRespond(C, Status, &W);
  OpDone(C);
}

/* WWAN_CONTEXT_STATE: the causes that name what the user has to correct. */
static uint32_t ConnectStatus(uint32_t NwError, uint32_t Status) {
  switch (NwError) {
  case 27: /* missing or unknown APN */
  case 43: /* unknown PDP context */
    return MBIM_STATUS_INVALID_ACCESS_STRING;
  case 29: /* user authentication failed */
  case 30:
  case 31:
    return MBIM_STATUS_INVALID_USER_NAME_PWD;
  case 33: /* service option not subscribed */
    return MBIM_STATUS_SERVICE_NOT_ACTIVATED;
  default:
    return Status;
  }
}

/* Undo what the modem did so far, and answer the host. */
static void ConnectAbort(MBIM_CORE *C) {
  MBIM_CORE_OP *Op = &C->Op;
  const uint32_t Session = Op->Command.P.Connect.SessionId;
  MBIM_CORE_SESSION *S = &C->Sessions[Session];
  const uint32_t Status = Op->Superseded ? Op->FinalStatus :
                          OpOk(C) ? MBIM_STATUS_FAILURE : OpStatus(C);
  C->Stats.ConnectAtId = Op->AtId;
  C->Stats.ConnectResult = Op->Result;
  C->Stats.ConnectError = Op->Error;
  C->Stats.ConnectCause = Op->Cause;
  /* Preserve an unclassified rejection (observed CME 5847) verbatim.
     Do not infer an APN, repeat activation or cycle either radio. */
  if (!Op->Superseded && Dual(C) && C->Routes->Executors == SIM_COUNT && DataOwner(C) &&
      Op->AtId == MbimAtContextActivate && Op->Result == AtResultCmeError &&
      !S->AidCount && !Op->Cause && !NwErrorFromAt(Op->Result, Op->Error))
    C->DataSetupPending = true;
  if (Op->Superseded) {
    S->NwError = 0;
  } else if (S->State == MBIM_ACTIVATION_STATE_ACTIVATING) {
    S->NwError = Op->Cause != 0 ? NwErrorFromCause(Op->Cause)
                                : NwErrorFromAt(Op->Result, Op->Error);
  } /* otherwise whatever ended the session has set it */
  if (Op->AccessLocked) {
    TaskPush(C, MbimAtAccessLock, 0, 0);
  }
  ReleaseContexts(C, S);
  SessionDown(C, Session, false);
  ConnectRespond(C, ConnectStatus(S->NwError, Status));
}

enum {
  ConnectStart = 0,
  ConnectSelected,
  ConnectAllowed,
  ConnectConfigured,
  ConnectListed,
  ConnectActivated,
  ConnectWait,
  ConnectTask,
  ConnectInterface,
  ConnectServers
};

static bool HasData(const MBIM_CORE *C);

/* activatePdn and updatePdnInformation in libmtk-ril.so. */
static void RunConnect(MBIM_CORE *C) {
  MBIM_CORE_OP *Op = &C->Op;
  const uint32_t Session = Op->Command.P.Connect.SessionId;
  MBIM_CORE_SESSION *S = &C->Sessions[Session];
  AT_ARG Args[1];
  memset(Args, 0, sizeof(Args));
  if (Op->Superseded || (Op->Step != ConnectStart &&
                        S->State != MBIM_ACTIVATION_STATE_ACTIVATING)) {
    ConnectAbort(C); /* the network or the host ended it meanwhile */
    return;
  }
  if (Op->Step >= STEP_ACCESS) {
    if (!RunAccess(C, ConnectListed)) {
      ConnectAbort(C);
    }
    return;
  }
  switch (Op->Step) {
  case ConnectStart:
    if (S->State == MBIM_ACTIVATION_STATE_ACTIVATED) {
      ConnectRespond(C, MBIM_STATUS_SUCCESS);
      return;
    }
    S->Access = Op->Command.P.Connect.Access;
    S->NwError = 0;
    if (!C->SwRadioOn) {
      S->State = MBIM_ACTIVATION_STATE_DEACTIVATED;
      ConnectRespond(C, MBIM_STATUS_RADIO_POWER_OFF);
      return;
    }
    /* Reapply the existing DSDS assignment only for a fresh request
       with both bearers down. A slot change belongs to RunSelectData. */
    if (C->DataSetupPending && Dual(C) && C->Routes->Executors == SIM_COUNT &&
        DataOwner(C) && !C->Routes->Uncertain && !HasData(C) &&
        !HasData(C->Routes->Lines[1U - C->Slot])) {
      S->State = MBIM_ACTIVATION_STATE_ACTIVATING;
      Args[0].U = C->Slot + 1U;
      OpIssue(C, ConnectSelected, MbimAtSelectData, Args, 1);
      return;
    }
    S->State = MBIM_ACTIVATION_STATE_ACTIVATING;
    OpGoto(C, STEP_ACCESS);
    return;
  case ConnectSelected:
  case ConnectAllowed:
  case ConnectConfigured:
    if (!OpOk(C)) {
      ConnectAbort(C);
    } else if (Op->Step == ConnectSelected) {
      OpIssue(C, ConnectAllowed, MbimAtDataAllow, NULL, 0);
    } else if (Op->Step == ConnectAllowed) {
      OpIssue(C, ConnectConfigured, MbimAtDataSettings, NULL, 0);
    } else {
      C->DataSetupPending = false;
      OpGoto(C, STEP_ACCESS);
    }
    return;
  case ConnectListed:
    AccessIssue(C, ConnectActivated, MbimAtContextActivate, Session);
    return;
  case ConnectActivated:
    if (!OpOk(C) || S->AidCount == 0) {
      ConnectAbort(C);
      return;
    }
    Op->Index = 0;
    Op->Deadline = C->Now + MBIM_CORE_INTERFACE_WAIT_MS;
    OpGoto(C, ConnectWait);
    return;
  case ConnectTask:
    TaskFinish(C);
    OpGoto(C, ConnectWait);
    return;
  case ConnectWait:
    /* +EPDN "ifst" holds the channel until the interface is up, and the
       modem brings it up only after its "+EIF: ifup" was answered. */
    if (C->TaskCount != 0) {
      TaskIssue(C, ConnectTask);
      return;
    }
    if (!Op->InterfaceUp && C->Now < Op->Deadline) {
      Op->WaitUntil = Op->Deadline;
      return;
    }
    Args[0].U = S->Aids[Op->Index++];
    Op->Aux = Args[0].U;
    Op->Cause = 0;
    OpIssue(C, ConnectInterface, MbimAtInterfaceInfo, Args, 1);
    return;
  case ConnectInterface:
    if (Op->Index < S->AidCount) {
      OpGoto(C, ConnectWait);
      return;
    }
    if (!Op->Ip.V4.Present && !Op->Ip.V6.Present) {
      ConnectAbort(C);
      return;
    }
    Op->Index = 0;
    OpGoto(C, ConnectServers);
    return;
  default:
    if (Op->Index < S->AidCount) {
      Args[0].U = S->Aids[Op->Index++];
      Op->Aux = Args[0].U;
      OpIssue(C, ConnectServers, MbimAtContextRead, Args, 1);
      return;
    }
    if (Op->Ip.V4.Mtu == 0) {
      Op->Ip.V4.Mtu = C->Config.DefaultMtu;
    }
    if (Op->Ip.V6.Mtu == 0) {
      Op->Ip.V6.Mtu = C->Config.DefaultMtu;
    }
    S->InterfaceId = Op->InterfaceId;
    S->Ip = Op->Ip;
    S->Ip.SessionId = Session;
    S->Ip.Interface = Op->InterfaceId % 100U; /* getInterfaceId */
    S->Ip.IpType = !Op->Ip.V6.Present   ? MBIM_CONTEXT_IP_TYPE_IPV4
                   : !Op->Ip.V4.Present ? MBIM_CONTEXT_IP_TYPE_IPV6
                                        : MBIM_CONTEXT_IP_TYPE_IPV4V6;
    S->State = MBIM_ACTIVATION_STATE_ACTIVATED;
    if (C->Io.DataSessionChanged != NULL) {
      C->Io.DataSessionChanged(C->Io.Context, Session, true, &S->Ip);
    }
    ConnectRespond(C, MBIM_STATUS_SUCCESS);
    return;
  }
}

static void RunDisconnect(MBIM_CORE *C) {
  MBIM_CORE_OP *Op = &C->Op;
  const uint32_t Session = Op->Command.P.Connect.SessionId;
  MBIM_CORE_SESSION *S = &C->Sessions[Session];
  AT_ARG Args[1];
  if (Op->Step == 0) {
    if (S->State != MBIM_ACTIVATION_STATE_ACTIVATED) {
      S->State = MBIM_ACTIVATION_STATE_DEACTIVATED;
      ConnectRespond(C, MBIM_STATUS_CONTEXT_NOT_ACTIVATED);
      return;
    }
    S->State = MBIM_ACTIVATION_STATE_DEACTIVATING;
    S->NwError = 0;
  } else if (!OpOk(C) && Op->Result != AtResultError &&
             Op->Result != AtResultCmeError) {
    /* No answer; a refusal means that the context is already gone. */
    S->State = MBIM_ACTIVATION_STATE_ACTIVATED;
    ConnectRespond(C, OpStatus(C));
    return;
  }
  if (Op->Index < S->AidCount) {
    memset(Args, 0, sizeof(Args));
    Args[0].U = S->Aids[Op->Index++];
    Op->Aux = Args[0].U;
    OpIssue(C, 1, MbimAtContextDeactivate, Args, 1);
    return;
  }
  SessionDown(C, Session, false);
  ConnectRespond(C, MBIM_STATUS_SUCCESS);
}

/* notifySmsReady in libmtk-ril.so. "+EIND: 1" starts it again when the modem
   was not ready for it. */
static void RunSmsSetup(MBIM_CORE *C) {
  static const uint32_t Commands[] = {MbimAtSmsPduMode, MbimAtSmsIndications,
                                      MbimAtSmsStorageSelect};
  if (C->Op.Step == 0) {
    C->SmsReady = false;
    C->SmsStorageKnown = false;
  }
  if (C->Op.Result != AtResultOk || C->Op.QueryInvalid) {
    C->SmsStorageKnown = false;
    OpDone(C);
  } else if (C->Op.Step < sizeof(Commands) / sizeof(Commands[0])) {
    OpIssue(C, C->Op.Step + 1U, Commands[C->Op.Step], NULL, 0);
  } else {
    C->SmsReady = true;
    C->Op.Routine = RtSmsConfigQuery;
    OpGoto(C, STEP_SMS_CONFIG_TAIL);
  }
}

static void RunSmsConfig(MBIM_CORE *C, bool Set) {
  MBIM_CORE_OP *Op = &C->Op;
  AT_ARG Args[2];
  MW W;
  switch (Op->Step) {
  case 0:
    if (!Set) {
      Op->FinalStatus = MBIM_STATUS_SUCCESS;
      OpGoto(C, STEP_SMS_CONFIG_TAIL);
      return;
    }
    memset(Args, 0, sizeof(Args));
    Args[0].S = Op->Command.P.Smsc.Address;
    Args[1].U = Op->Command.P.Smsc.Type;
    OpIssue(C, 1, MbimAtSmscSet, Args, 2);
    return;
  case 1:
    Op->FinalStatus = OpStatus(C);
    OpGoto(C, STEP_SMS_CONFIG_TAIL);
    return;
  case STEP_SMS_CONFIG_TAIL:
    C->SmsStorageKnown = false;
    OpIssue(C, STEP_SMS_CONFIG_TAIL + 1U, MbimAtSmsStorage, NULL, 0);
    return;
  case STEP_SMS_CONFIG_TAIL + 1U:
    if (!OpOk(C)) {
      C->SmsStorageKnown = false;
    }
    OpIssue(C, STEP_SMS_CONFIG_TAIL + 2U, MbimAtSmscQuery, NULL, 0);
    return;
  default: {
    const uint32_t Storage = SmsStorageNow(C);
    if (Op->HasCommand) {
      InfoBegin(C, &W, false);
      BuildSmsConfiguration(C, &W);
      OpRespond(C, Op->FinalStatus, &W);
    } else if (Storage != C->IndicatedSmsStorage) {
      InfoBegin(C, &W, true);
      BuildSmsConfiguration(C, &W);
      SendIndication(C, SVC_SMS, MBIM_CID_SMS_CONFIGURATION, &W);
    }
    C->IndicatedSmsStorage = Storage;
    OpDone(C);
    return;
  }
  }
}

static uint32_t SmsListStat(uint32_t Flag) {
  switch (Flag) {
  case MBIM_SMS_FLAG_NEW:
    return 0;
  case MBIM_SMS_FLAG_OLD:
    return 1;
  case MBIM_SMS_FLAG_DRAFT:
    return 2;
  case MBIM_SMS_FLAG_SENT:
    return 3;
  default:
    return 4;
  }
}

static void SmsRecordsReset(MBIM_CORE *C) {
  C->SmsRecordCount = 0;
  C->Op.SmsHeaderPending = false;
}

static void RunSmsRead(MBIM_CORE *C) {
  MBIM_CORE_OP *Op = &C->Op;
  AT_ARG Args[1];
  MW W;
  if (Op->Step == 0) {
    SmsRecordsReset(C);
    memset(Args, 0, sizeof(Args));
    if (Op->Command.P.Sms.Flag == MBIM_SMS_FLAG_INDEX) {
      Op->Aux = Op->Command.P.Sms.Index - 1U;
      Args[0].U = Op->Aux;
      OpIssue(C, 1, MbimAtSmsReadIndex, Args, 1);
    } else {
      Args[0].U = SmsListStat(Op->Command.P.Sms.Flag);
      OpIssue(C, 1, MbimAtSmsList, Args, 1);
    }
    return;
  }
  if (!OpOk(C)) {
    OpRespondStatus(C, OpStatus(C));
  } else if (Op->Command.P.Sms.Flag == MBIM_SMS_FLAG_INDEX &&
             C->SmsRecordCount == 0) {
    OpRespondStatus(C, MBIM_STATUS_INVALID_MEMORY_INDEX);
  } else {
    InfoBegin(C, &W, false);
    BuildSmsRead(&W, C->SmsRecords, C->SmsRecordCount);
    OpRespond(C, MBIM_STATUS_SUCCESS, &W);
  }
  OpDone(C);
}

static void RunSmsSend(MBIM_CORE *C) {
  MBIM_CORE_OP *Op = &C->Op;
  AT_ARG Args[2];
  MW W;
  if (Op->Step == 0) {
    /* A change notification can overtake a queued send before we know
     * whether the card was replaced. Never issue CMGS on that uncertainty. */
    if (C->Jobs & JOB_SUBSCRIBER) {
      OpRespondStatus(C, MBIM_STATUS_NOT_INITIALIZED);
      OpDone(C);
      return;
    }
    memset(Args, 0, sizeof(Args));
    Args[0].U = Op->Command.P.SmsSend.TpduLength;
    Args[1].S = Op->Command.P.SmsSend.Hex;
    Op->SmsReference = 0;
    OpIssue(C, 1, MbimAtSmsSend, Args, 2);
    return;
  }
  if (!OpOk(C)) {
    OpRespondStatus(C, OpStatus(C));
  } else {
    InfoBegin(C, &W, false);
    MwU32(&W, Op->SmsReference);
    OpRespond(C, MBIM_STATUS_SUCCESS, &W);
  }
  OpDone(C);
}

static void RunSmsDelete(MBIM_CORE *C) {
  MBIM_CORE_OP *Op = &C->Op;
  uint32_t Flag = Op->Command.P.Sms.Flag;
  AT_ARG Args[1];
  memset(Args, 0, sizeof(Args));
  switch (Op->Step) {
  case 0:
    if (Flag == MBIM_SMS_FLAG_INDEX) {
      Args[0].U = Op->Command.P.Sms.Index - 1U;
      OpIssue(C, 9, MbimAtSmsDeleteIndex, Args, 1);
    } else if (Flag == MBIM_SMS_FLAG_ALL || Flag == MBIM_SMS_FLAG_OLD) {
      Args[0].U = Flag == MBIM_SMS_FLAG_ALL ? 4U : 1U;
      OpIssue(C, 9, MbimAtSmsDeleteFlag, Args, 1);
    } else {
      SmsRecordsReset(C);
      Args[0].U = SmsListStat(Flag);
      OpIssue(C, 1, MbimAtSmsList, Args, 1);
    }
    return;
  case 1:
    if (!OpOk(C)) {
      OpRespondStatus(C, OpStatus(C));
      OpDone(C);
      return;
    }
    Op->Index = 0;
    OpGoto(C, 2);
    return;
  case 2:
    if (Op->Index < C->SmsRecordCount) {
      Args[0].U = C->SmsRecords[Op->Index].AtIndex;
      OpIssue(C, 3, MbimAtSmsDeleteIndex, Args, 1);
    } else {
      OpRespondStatus(C, MBIM_STATUS_SUCCESS);
      OpDone(C);
    }
    return;
  case 3:
    if (!OpOk(C)) {
      OpRespondStatus(C, OpStatus(C));
      OpDone(C);
      return;
    }
    Op->Index++;
    OpGoto(C, 2);
    return;
  default:
    OpRespondStatus(C, OpStatus(C));
    OpDone(C);
    return;
  }
}

static void RunSmsStoreStatus(MBIM_CORE *C) {
  MW W;
  if (C->Op.Step == 0) {
    OpIssue(C, 1, MbimAtSmsStorage, NULL, 0);
    return;
  }
  if (!OpOk(C)) {
    OpRespondStatus(C, OpStatus(C));
  } else {
    InfoBegin(C, &W, false);
    BuildSmsStatus(&W,
                   C->SmsTotal != 0 && C->SmsUsed >= C->SmsTotal
                       ? MBIM_SMS_STATUS_FLAG_MESSAGE_STORE_FULL
                       : MBIM_SMS_STATUS_FLAG_NONE,
                   MBIM_MESSAGE_INDEX_NONE);
    OpRespond(C, MBIM_STATUS_SUCCESS, &W);
  }
  OpDone(C);
}

static void IssueCallList(MBIM_CORE *C, uint32_t Next) {
  C->CallCheckAt = 0;
  C->Jobs &= ~JOB_CALL_QUERY;
  C->Op.QueryCallId = 0;
  C->Op.QueryCallState = MDM_PHONE_STATE_IDLE;
  C->Op.Superseded = false;
  OpIssue(C, Next, C->UseClcc ? MbimAtCallList : MbimAtCallListExtended,
          NULL, 0);
}

/* A successful write or final OK only acknowledges a command. A solicited
   list with its own OK confirms an active call, not the PCM path. */
static void RunPhone(MBIM_CORE *C) {
  enum { Start, Ims, Before, Sent, After };
  MBIM_CORE_OP *Op = &C->Op;
  uint32_t Action = Op->Routine == RtPhone ? C->Phone.Pending : 0;
  uint32_t Result = Op->Result == AtResultConnect ? AtResultError : Op->Result;
  AT_ARG Arg = {0, NULL};
  if (!PhoneOnline(C)) {
    if (Action) {
      PhoneFinish(C, AtResultAborted);
    }
    OpDone(C);
    return;
  }
  switch (Op->Step) {
  case Start:
    if (Op->Routine == RtImsQuery || Action == MDM_PHONE_ACTION_REFRESH) {
      C->Jobs &= ~JOB_IMS_QUERY;
      OpIssue(C, Ims, MbimAtImsQuery, NULL, 0);
    } else {
      IssueCallList(C, Before);
    }
    return;
  case Ims:
    if (!Op->Superseded) {
      if (!Result && (Op->QueryInvalid || !Op->QueryIms)) {
        Result = AtResultError;
      }
      PhoneIms(C, Result ? MDM_PHONE_IMS_UNKNOWN : Op->QueryIms);
      Op->FinalStatus = Result;
    }
    if (!Action || Result == AtResultTimeout || Result == AtResultIoError) {
      break;
    }
    IssueCallList(C, Before);
    return;
  case Before:
  case After:
    if (Op->Superseded) {
      Result = Op->Step == After && Action == MDM_PHONE_ACTION_HANGUP
                   ? AtResultOk : AtResultAborted;
      break;
    }
    /* requestGetCurrentCalls falls back to CLCC if CLCCS is unavailable.
       Never retry a mutating command or infer an empty list from a failure. */
    if (Op->AtId == MbimAtCallListExtended && !Op->GotLine && !Op->QueryInvalid &&
        (Op->Result == AtResultError ||
         (Op->Result == AtResultCmeError && Op->Error == 4U))) {
      C->UseClcc = true;
      IssueCallList(C, Op->Step);
      return;
    }
    if (Result || Op->QueryInvalid) {
      C->VoiceValidUntil = 0;
      if (C->Phone.State == MDM_PHONE_STATE_ACTIVE)
        C->CallCheckAt = C->Now + 4000U;
      if (!Result) {
        Result = AtResultError;
      }
      if (C->Phone.State == MDM_PHONE_STATE_ENDING) {
        PhoneState(C, Op->PreviousCallState, C->CallId);
      }
      break;
    }
    C->VoiceValidUntil = Op->QueryCallState == MDM_PHONE_STATE_ACTIVE && Op->QueryCallId
                             ? C->Now + 10000U : 0;
    if (!Action || Action == MDM_PHONE_ACTION_REFRESH || Op->Step == After) {
      if (Op->Step == After) {
        if (Action == MDM_PHONE_ACTION_HANGUP) {
          Result = Op->QueryCallId == C->CallId ? AtResultError : AtResultOk;
        } else if (!Op->QueryCallId) {
          Result = AtResultNoCarrier;
        } else if ((C->CallId && C->CallId != Op->QueryCallId) ||
                   (Action == MDM_PHONE_ACTION_ANSWER &&
                    Op->QueryCallState != MDM_PHONE_STATE_ACTIVE) ||
                   (Action == MDM_PHONE_ACTION_DIAL &&
                    Op->QueryCallState == MDM_PHONE_STATE_RINGING)) {
          Result = AtResultError;
        }
      } else {
        Result = Op->FinalStatus;
      }
      PhoneState(C, Op->QueryCallState, Op->QueryCallId);
      break;
    }

    /* Even a request that passed Sequence validation on entry may now
       address a different call. Compare the modem's current call first. */
    if (C->Jobs & JOB_CALL_QUERY) {
      Result = AtResultAborted; /* another +ECPI arrived during this list */
      break;
    }
    if (C->QueuedSequence != C->Phone.Sequence || !PhoneAllowed(C, Action) ||
        Op->QueryCallState != C->Phone.State ||
        (C->CallId && C->CallId != Op->QueryCallId)) {
      if (C->QueuedSequence == C->Phone.Sequence) {
        PhoneState(C, Op->QueryCallState, Op->QueryCallId);
      }
      Result = AtResultAborted;
      break;
    }
    Op->PreviousCallState = C->Phone.State;
    if (Action == MDM_PHONE_ACTION_DIAL) {
      PhoneState(C, MDM_PHONE_STATE_DIALING, 0);
      memcpy(C->Phone.Number, C->QueuedDial, sizeof(C->Phone.Number));
      memset(C->QueuedDial, 0, sizeof(C->QueuedDial));
      Arg.S = C->Phone.Number;
      OpIssue(C, Sent, MbimAtDial, &Arg, 1);
    } else if (Action == MDM_PHONE_ACTION_ANSWER) {
      PhoneState(C, MDM_PHONE_STATE_RINGING, Op->QueryCallId);
      OpIssue(C, Sent, MbimAtAnswer, NULL, 0);
    } else {
      PhoneState(C, MDM_PHONE_STATE_ENDING, Op->QueryCallId);
      Arg.U = C->CallId;
      OpIssue(C, Sent, Op->PreviousCallState == MDM_PHONE_STATE_RINGING
                           ? MbimAtReject : MbimAtRelease, &Arg, 1);
    }
    C->CallCheckAt = 0;
    return;
  case Sent:
    if (Op->Superseded) {
      if (Action == MDM_PHONE_ACTION_HANGUP) {
        Result = AtResultOk;
      } else if (!Result) {
        Result = AtResultNoCarrier;
      }
      break;
    }
    if (Result == AtResultOk) {
      IssueCallList(C, After);
      return;
    }
    if (Action == MDM_PHONE_ACTION_DIAL) {
      PhoneState(C, MDM_PHONE_STATE_IDLE, 0);
    } else {
      PhoneState(C, Op->PreviousCallState, C->CallId);
    }
    if (Result == AtResultTimeout) {
      C->Jobs |= JOB_CALL_QUERY;
    }
    break;
  }
  if (Action) {
    PhoneFinish(C, Result);
    /* A failed command or verification must not cancel the recheck
       of a previously observed incoming or outgoing call. */
    if (Result && !C->CallCheckAt) {
      PhoneState(C, C->Phone.State, C->CallId);
    }
  } else if (Op->Routine == RtCallQuery && Result && !Op->Superseded) {
    C->Phone.Result = Result;
    PhoneChanged(C);
  }
  OpDone(C);
}

static void RunSelectData(MBIM_CORE *C);
static void RunOp(MBIM_CORE *C) {
  uint32_t Routine = C->Op.Routine;
  MW W;
  if (OpLostSim(C) ||
      (C->SimAbsent && Routine != RtSubscriber && OpUsesSim(Routine))) {
    if (C->Op.AccessLocked) {
      TaskPush(C, MbimAtAccessLock, 0, 0);
    }
    switch (Routine) {
    case RtSubscriber:
      FinishSubscriber(C);
      return;
    case RtRegistration:
      InfoBegin(C, &W, false);
      BuildRegistration(C, &W, 0);
      OpRespond(C, MBIM_STATUS_SUCCESS, &W);
      break;
    case RtPacketQuery:
      InfoBegin(C, &W, false);
      BuildPacketService(C, &W, 0);
      OpRespond(C, MBIM_STATUS_SUCCESS, &W);
      break;
    default:
      OpRespondStatus(C, MBIM_STATUS_SIM_NOT_INSERTED);
      break;
    }
    OpDone(C);
    return;
  }
  switch (Routine) {
  case RtSelectData:
    RunSelectData(C);
    break;
  case RtInit:
    RunInit(C);
    break;
  case RtTask:
    RunTask(C);
    break;
  case RtSubscriber:
    RunSubscriber(C);
    break;
  case RtRadioQuery:
    RunRadio(C, false);
    break;
  case RtRadioSet:
  case RtRadioResume:
    RunRadio(C, true);
    break;
  case RtPinQuery:
    RunPin(C, false);
    break;
  case RtPinSet:
    RunPin(C, true);
    break;
  case RtPinList:
    RunPinList(C);
    break;
  case RtHomeProvider:
    RunHomeProvider(C);
    break;
  case RtVisibleProviders:
    RunVisibleProviders(C);
    break;
  case RtRegistration:
    RunRegistration(C, false);
    break;
  case RtRegisterSet:
    RunRegistration(C, true);
    break;
  case RtPacketQuery:
    RunPacket(C, false);
    break;
  case RtPacketSet:
    RunPacket(C, true);
    break;
  case RtSignal:
    RunSignal(C);
    break;
  case RtConnect:
    RunConnect(C);
    break;
  case RtDisconnect:
    RunDisconnect(C);
    break;
  case RtAttach:
    RunAttach(C, false);
    break;
  case RtAttachSet:
    RunAttach(C, true);
    break;
  case RtSmsSetup:
    RunSmsSetup(C);
    break;
  case RtSmsConfigQuery:
    RunSmsConfig(C, false);
    break;
  case RtSmsConfigSet:
    RunSmsConfig(C, true);
    break;
  case RtSmsRead:
    RunSmsRead(C);
    break;
  case RtSmsSend:
    RunSmsSend(C);
    break;
  case RtSmsDelete:
    RunSmsDelete(C);
    break;
  case RtSmsStoreStatus:
    RunSmsStoreStatus(C);
    break;
  case RtPhone:
  case RtCallQuery:
  case RtImsQuery:
    RunPhone(C);
    break;
  default:
    OpDone(C);
    break;
  }
}

/* ------------------------------------------------------------------ */
/* Scheduling                                                          */
/* ------------------------------------------------------------------ */

static bool AtReady(const MBIM_CORE *C) {
  return C->ModemState == MbimModemReady && C->InitDone && !C->TransportDown;
}

static uint32_t SubscriberStatus(const MBIM_CORE *C) {
  switch (C->ReadyState) {
  case MBIM_SUBSCRIBER_READY_INITIALIZED:
    return MBIM_STATUS_SUCCESS;
  case MBIM_SUBSCRIBER_READY_SIM_NOT_INSERTED:
    return MBIM_STATUS_SIM_NOT_INSERTED;
  case MBIM_SUBSCRIBER_READY_BAD_SIM:
    return MBIM_STATUS_BAD_SIM;
  case MBIM_SUBSCRIBER_READY_DEVICE_LOCKED:
    return MBIM_STATUS_PIN_REQUIRED;
  default:
    return MBIM_STATUS_NOT_INITIALIZED;
  }
}

/* Answers a command that needs the modem while the modem is not ready. */
static void AnswerNotReady(MBIM_CORE *C, const MBIM_CORE_COMMAND *Cmd) {
  MW W;
  InfoBegin(C, &W, false);
  switch (Cmd->Routine) {
  case RtSubscriber:
    ReportSubscriber(C, Cmd, ReadyStateNow(C));
    return;
  case RtRadioSet:
    if (C->TransportDown || C->ModemState == MbimModemOff || C->ModemState == MbimModemFailed) {
      SendDone(C, Cmd, MBIM_STATUS_NOT_INITIALIZED, NULL);
      return;
    }
    /* Before initialization Windows may set the preference that RunInit
       will apply. The parent waits for initialization before saving it. */
    C->AcceptedRadioOn = Cmd->P.Radio.State == MBIM_RADIO_ON;
    BuildRadio(C, &W, C->AcceptedRadioOn);
    break;
  case RtRadioQuery:
    BuildRadio(C, &W, C->TransportDown ? C->SwRadioOn : C->DesiredRadioOn);
    break;
  default:
    SendDone(C, Cmd, MBIM_STATUS_NOT_INITIALIZED, NULL);
    return;
  }
  SendDone(C, Cmd, MBIM_STATUS_SUCCESS, &W);
}

static void PendingRemove(MBIM_CORE *C, uint32_t I) {
  const uint32_t Count = C->PendingCount;
  if (I >= Count) return;
  const uint32_t Last = Count - 1U;
  if (I < Last)
    memmove(&C->Pending[I], &C->Pending[I + 1U], (Last - I) * sizeof(C->Pending[0]));
  memset(&C->Pending[Last], 0, sizeof(C->Pending[Last]));
  C->PendingCount = Last;
}

static void ReplyActivation(MBIM_CORE *C, const MBIM_CORE_COMMAND *Cmd, uint32_t Status) {
  MW W;
  InfoBegin(C, &W, false);
  BuildConnect(C, &W, Cmd->P.Connect.SessionId);
  SendDone(C, Cmd, Status, &W);
}

static void CancelPendingActivations(MBIM_CORE *C, uint32_t Session, uint32_t Status) {
  for (uint32_t I = 0; I < C->PendingCount;) {
    const MBIM_CORE_COMMAND *Cmd = &C->Pending[I];
    if (Cmd->Routine == RtConnect &&
        (Session == VALUE_UNKNOWN || Session == Cmd->P.Connect.SessionId)) {
      ReplyActivation(C, Cmd, Status);
      PendingRemove(C, I);
    } else {
      ++I;
    }
  }
}

static uint32_t DeferredActivationError(const MBIM_CORE *C, const MBIM_CORE_COMMAND *Cmd) {
  if (Cmd->SimGeneration != C->SimGeneration || C->SimAbsent)
    return MBIM_STATUS_SIM_NOT_INSERTED;
  const bool WaitForSubscriber = Cmd->P.Connect.WaitForSubscriber;
  if (!AtReady(C) &&
      !(WaitForSubscriber && C->ModemState == MbimModemReady &&
        C->InitPending && !C->TransportDown))
    return MBIM_STATUS_NOT_INITIALIZED;
  if (!DataOwner(C))
    return MBIM_STATUS_BUSY;
  if (WaitForSubscriber) {
    if (C->ReadyState != MBIM_SUBSCRIBER_READY_NOT_INITIALIZED &&
        C->ReadyState != MBIM_SUBSCRIBER_READY_INITIALIZED)
      return SubscriberStatus(C);
    if (C->Now >= Cmd->DueMs && C->ReadyState != MBIM_SUBSCRIBER_READY_INITIALIZED)
      return MBIM_STATUS_NOT_INITIALIZED;
  }
  if (C->Now < Cmd->DueMs)
    return MBIM_STATUS_SUCCESS;
  if (!C->DesiredRadioOn || !C->SwRadioOn)
    return MBIM_STATUS_RADIO_POWER_OFF;
  if (C->ReadyState != MBIM_SUBSCRIBER_READY_INITIALIZED)
    return MBIM_STATUS_NOT_INITIALIZED;
  if (RegKind(C->Reg[REG_PS].Stat) > 1U || C->Stats.RecoveryPhase != RecoveryIdle)
    return MBIM_STATUS_NOT_REGISTERED;
  return MBIM_STATUS_BUSY;
}

/* Complete pending deadlines even while the AT port owns another request. */
static void ServicePendingCommands(MBIM_CORE *C) {
  const bool Starting =
      C->ModemState == MbimModemBooting ||
      (C->ModemState == MbimModemReady && !C->InitDone);
  /* WWAN_DEVICE_CAPS.FirmwareInfo is optional. Once CGSN succeeded and
     CGMR has finished, unrelated network setup cannot improve this reply. */
  const bool IdentityReady =
      (C->Stats.InitFlags & (MbimInitDeviceIdRead | MbimInitFirmwareQueryDone)) ==
      (MbimInitDeviceIdRead | MbimInitFirmwareQueryDone);
  const bool Hold = Starting && !IdentityReady &&
                    (C->Imei[0] == '\0' || C->Firmware[0] == '\0');
  uint32_t I = 0;
  MW W;
  while (I < C->PendingCount) {
    const MBIM_CORE_COMMAND *Cmd = &C->Pending[I];
    if (IsDeferredActivation(Cmd)) {
      const uint32_t Status = DeferredActivationError(C, Cmd);
      if (Status == MBIM_STATUS_SUCCESS) {
        ++I;
      } else {
        ReplyActivation(C, Cmd, Status);
        PendingRemove(C, I);
      }
      continue;
    }
    if (Cmd->Routine != RtDeviceCaps || (Hold && C->Now < Cmd->DueMs)) {
      I++;
      continue;
    }
    if (Hold)
      C->Stats.InitFlags |= MbimInitCapsDeadline;
    InfoBegin(C, &W, false);
    BuildDeviceCaps(C, &W, C->Pending[I].Service == SVC_EXTENSIONS);
    SendDone(C, &C->Pending[I], MBIM_STATUS_SUCCESS, &W);
    PendingRemove(C, I);
  }
}

static bool BeginDataHandover(MBIM_ROUTES *R, uint32_t Slot, uint64_t Now);

static bool PeerChangingRadio(const MBIM_CORE *C) {
  if (!Dual(C)) return false;
  const uint32_t Routine = C->Routes->Lines[1U - C->Slot]->Op.Routine;
  return Routine == RtRadioSet || Routine == RtRadioResume;
}

static bool CanStartDeferredActivation(const MBIM_CORE *C) {
  return AtReady(C) && !C->At.Draining && C->DesiredRadioOn &&
         C->AcceptedRadioOn && C->SwRadioOn &&
         C->ReadyState == MBIM_SUBSCRIBER_READY_INITIALIZED && !C->SubscriberAt &&
         C->Stats.RecoveryPhase == RecoveryIdle && RegKind(C->Reg[REG_PS].Stat) <= 1U &&
         (C->Op.Routine != RtRadioSet && C->Op.Routine != RtRadioResume) &&
         !PeerChangingRadio(C);
}

static void ScheduleActivationRecovery(MBIM_CORE *C, bool NewRequest) {
  if (!C->DesiredRadioOn || !C->AcceptedRadioOn || C->RecoveryAt ||
      !RecoveryAllowedWhileIdle(C)) return;
  uint32_t Job;
  if (C->Stats.RecoveryPhase == RecoveryRadio &&
      C->Op.Routine != RtRadioResume && C->Op.Routine != RtRadioSet) {
    Job = JOB_RADIO_RESUME;
  } else if (C->Stats.RecoveryPhase == RecoveryPacket && C->Op.Routine != RtRegistration) {
    Job = JOB_INITIAL_REGISTRATION;
  } else return;
  if (C->Jobs & Job) return;
  if (C->RecoveryTries) {
    /* A new host request can rearm a paused or exhausted budget.
       An already queued request must not restart the backoff loop. */
    if (!NewRequest) return;
    C->RecoveryTries = 0;
  }
  C->Jobs |= Job;
}

/* Reject other conflicting activations before they can move the data slot
   or replace the APN table. */
static bool BlockActivation(MBIM_CORE *C, const MBIM_CORE_COMMAND *Cmd) {
  uint32_t Status;
  if ((!C->DesiredRadioOn && C->SwRadioOn) ||
      (C->Op.Routine == RtRadioSet && C->Op.Command.P.Radio.State == MBIM_RADIO_OFF) ||
      PeerChangingRadio(C)) {
    Status = MBIM_STATUS_BUSY;
  } else if (C->Stats.RecoveryPhase == RecoveryRadio) {
    ScheduleActivationRecovery(C, false);
    Status = MBIM_STATUS_BUSY;
  } else if (C->Stats.RecoveryPhase == RecoveryPacket) {
    ScheduleActivationRecovery(C, false);
    Status = MBIM_STATUS_NOT_REGISTERED;
  } else if (C->ReadyState != MBIM_SUBSCRIBER_READY_INITIALIZED || C->SubscriberAt) {
    if (C->ReadyState == MBIM_SUBSCRIBER_READY_FAILURE &&
        C->DesiredRadioOn && C->SwRadioOn && !C->SubscriberAt &&
        C->Op.Routine != RtSubscriber) RecoverSubscriber(C);
    Status = C->SubscriberAt ? MBIM_STATUS_NOT_INITIALIZED : SubscriberStatus(C);
  } else return false;
  ReplyActivation(C, Cmd, Status);
  C->Stats.ActivationBlocked++;
  return true;
}

static uint32_t RunnableJobs(const MBIM_CORE *C) {
  uint32_t Jobs = C->Jobs;
  if (PeerChangingRadio(C) || !RecoveryAllowedWhileIdle(C))
    Jobs &= ~JOB_RADIO_RESUME;
  if ((C->Standby & MbimStandbyDisplayOff) || C->IdleHint)
    Jobs &= ~JOB_DEFERRED_REGISTRATION;
  /* Registration and signal probes share the same port. Do not queue
     them in front of a scheduled SIM retry during timeout recovery. */
  if (C->Cpin == CpinNoReply && C->SubscriberAt)
    Jobs &= ~(JOB_REGISTRATION | JOB_INITIAL_REGISTRATION | JOB_DEFERRED_REGISTRATION | JOB_SIGNAL);
  return Jobs;
}

static bool IsHostImsAccess(const MBIM_CORE_ACCESS *Access) {
  static const uint8_t Ims[16] = MBIM_CONTEXT_TYPE_IMS_BYTES;
  const char *Apn = Access->Apn;
  /* The host may also submit a qualified IMS APN as an Internet context. */
  return UuidEqual(Access->ContextType, Ims) ||
         (Lower(Apn[0]) == 'i' && Lower(Apn[1]) == 'm' && Lower(Apn[2]) == 's' &&
          (Apn[3] == '\0' || Apn[3] == '.'));
}

static void ResolveConnectAccess(MBIM_CORE *C, MBIM_CORE_ACCESS *Access) {
  /* A blank APN requests the SIM's current provisioned context. Resolve
     it when the request runs, after the SIM has been identified. */
  if (Access->Apn[0] == '\0') {
    const MBIM_CORE_PROVISIONED *Prov =
        ProvisionedFindType(C, Access->ContextType);
    if (Prov != NULL && Prov->Access.Apn[0] != '\0') {
      StrSet(Access->Apn, sizeof(Access->Apn), Prov->Access.Apn,
             StrLen(Prov->Access.Apn, sizeof(Prov->Access.Apn) - 1U));
      if (Access->User[0] == '\0' && Access->Password[0] == '\0' &&
          Access->Auth == MBIM_AUTH_PROTOCOL_NONE) {
        StrSet(Access->User, sizeof(Access->User), Prov->Access.User,
               StrLen(Prov->Access.User, sizeof(Prov->Access.User) - 1U));
        StrSet(Access->Password, sizeof(Access->Password),
               Prov->Access.Password,
               StrLen(Prov->Access.Password, sizeof(Prov->Access.Password) - 1U));
        Access->Auth = Prov->Access.Auth;
      }
    }
  }
}

static bool PendingRunnable(const MBIM_CORE *C, const MBIM_CORE_COMMAND *Cmd) {
  if (Cmd->Routine == RtDeviceCaps) return false;
  const MBIM_ROUTES *R = C->Routes;
  if (R && R->SwitchStep) {
    /* A data handover must drain already accepted local SMS work. */
    return R->SwitchStep == SwitchWaitIdle &&
           (R->SwapExecutors || R->Executors < SIM_COUNT || Cmd->AppTicket);
  }
  if (Cmd->Routine == RtRadioSet && PeerChangingRadio(C)) return false;
  return !IsDeferredActivation(Cmd) || CanStartDeferredActivation(C);
}

static bool StartNextOp(MBIM_CORE *C) {
  static const struct {
    uint32_t Job;
    uint32_t Routine;
  } Jobs[] = {{JOB_SUBSCRIBER, RtSubscriber},
              {JOB_ATTACH, RtAttach},
              /* One priority refresh per SIM or radio recovery. Recurring
                 registration events remain behind SMS and IMS work. */
              {JOB_INITIAL_REGISTRATION, RtRegistration},
              {JOB_SMS_SETUP, RtSmsSetup},
              {JOB_IMS_QUERY, RtImsQuery},
              {JOB_REGISTRATION, RtRegistration},
              {JOB_DEFERRED_REGISTRATION, RtRegistration},
              {JOB_SIGNAL, RtSignal}};
  uint32_t I;
  if (C->ModemState == MbimModemReady && C->InitPending && !C->TransportDown &&
      C->Now >= C->InitAt) {
    OpStart(C, RtInit, NULL);
    return true;
  }
  const uint32_t Switch = C->Routes ? C->Routes->SwitchStep : 0U;
  if (Switch && Switch != SwitchWaitIdle) return false;
  if (AtReady(C) && C->TaskCount != 0) {
    OpStart(C, RtTask, NULL);
    return true;
  }
  if (!Switch && AtReady(C) && !C->At.Draining && C->PhoneQueueUntil) {
    C->PhoneQueueUntil = 0;
    OpStart(C, RtPhone, NULL);
    return true;
  }
  if (!Switch && AtReady(C) && !C->At.Draining && (C->Jobs & JOB_CALL_QUERY)) {
    C->Jobs &= ~JOB_CALL_QUERY;
    OpStart(C, RtCallQuery, NULL);
    return true;
  }
  for (I = 0; I < C->PendingCount; I++) {
    if (PendingRunnable(C, &C->Pending[I])) {
      if (Switch && IsDeferredActivation(&C->Pending[I])) {
        /* This Windows link is moving to another physical SIM. */
        ReplyActivation(C, &C->Pending[I], MBIM_STATUS_BUSY);
        PendingRemove(C, I);
        return true;
      }
      MBIM_CORE_COMMAND *Pending = &C->Pending[I];
      if (Pending->Routine == RtConnect && AtReady(C)) {
        if (!Switch && BlockActivation(C, Pending)) {
          PendingRemove(C, I);
          return true;
        }
        MBIM_CORE_ACCESS *Access = &Pending->P.Connect.Access;
        if (C->ReadyState == MBIM_SUBSCRIBER_READY_INITIALIZED)
          ResolveConnectAccess(C, Access);
        if (C->Config.BlockHostIms && IsHostImsAccess(Access)) {
          C->Stats.HostImsBlocks++;
          SendDone(C, Pending, MBIM_STATUS_CONTEXT_NOT_SUPPORTED, NULL);
          PendingRemove(C, I);
          return true;
        }
      }
      if (!Switch && Dual(C) && C->Routes->Executors == SIM_COUNT && AtReady(C) &&
          C->Pending[I].Routine == RtConnect &&
          (C->Routes->DataSlot != C->Slot || C->Routes->Uncertain)) {
        MBIM_ROUTES *R = C->Routes;
        if (R->DataHandover && R->NextSlot == C->Slot && R->SwitchError) {
          uint32_t Err = R->SwitchError;
          MW W;
          R->DataHandover = false;
          InfoBegin(C, &W, false);
          BuildConnect(C, &W, C->Pending[I].P.Connect.SessionId);
          SendDone(C, &C->Pending[I], Err, &W);
          PendingRemove(C, I);
          return true;
        }
        if (!C->SwRadioOn) {
          MW W;
          InfoBegin(C, &W, false);
          BuildConnect(C, &W, C->Pending[I].P.Connect.SessionId);
          SendDone(C, &C->Pending[I], MBIM_STATUS_RADIO_POWER_OFF, &W);
          PendingRemove(C, I);
          return true;
        }
        if (BeginDataHandover(R, C->Slot, C->Now)) {
          return false;
        }
        MW W;
        InfoBegin(C, &W, false);
        BuildConnect(C, &W, C->Pending[I].P.Connect.SessionId);
        SendDone(C, &C->Pending[I], MBIM_STATUS_BUSY, &W);
        PendingRemove(C, I);
        return true;
      }
      if (C->Pending[I].AppTicket &&
          (C->Pending[I].AppTicket != C->Inbox.Ticket || C->Inbox.State != SIM_SMS_WAITING ||
           C->Now >= C->Pending[I].DueMs || !C->SmsReady || !C->SwRadioOn)) {
        SendDone(C, &C->Pending[I], MBIM_STATUS_NOT_INITIALIZED, NULL);
      } else if (AtReady(C)) {
        if (IsDeferredActivation(&C->Pending[I])) C->Stats.DeferredActivationStarted++;
        OpStart(C, C->Pending[I].Routine, &C->Pending[I]);
      } else {
        AnswerNotReady(C, &C->Pending[I]);
      }
      PendingRemove(C, I);
      return true;
    }
  }
  if (Switch || !AtReady(C)) {
    return false;
  }
  const uint32_t Runnable = RunnableJobs(C);
  if ((Runnable & JOB_RADIO_RESUME) && !C->At.Draining) {
    C->Jobs &= ~JOB_RADIO_RESUME;
    OpStart(C, RtRadioResume, NULL);
    return true;
  }
  for (I = 0; I < sizeof(Jobs) / sizeof(Jobs[0]); I++) {
    if ((Runnable & Jobs[I].Job) != 0 &&
        (!C->At.Draining || Jobs[I].Job != JOB_IMS_QUERY)) {
      C->Jobs &= ~Jobs[I].Job;
      OpStart(C, Jobs[I].Routine, NULL);
      return true;
    }
  }
  return false;
}

/* Keep a single pending request outside the AT engine until the port is
   free. In particular a timed-out command may still be draining late bytes.
   No deferred dial may survive a SIM swap or a newer status observation. */
static void PhoneWork(MBIM_CORE *C) {
  if (C->Phone.SmsReady != C->SmsReady ||
      C->Phone.SmsStorageKnown != C->SmsStorageKnown) {
    C->Phone.SmsReady = C->SmsReady;
    C->Phone.SmsStorageKnown = C->SmsStorageKnown;
    PhoneChanged(C);
  }
  if (C->PhoneQueueUntil) {
    if (C->QueuedSequence != C->Phone.Sequence ||
        !PhoneAllowed(C, C->Phone.Pending)) {
      PhoneFinish(C, AtResultAborted);
    } else if (C->Now >= C->PhoneQueueUntil) {
      PhoneFinish(C, AtResultTimeout);
    }
  }
  if (C->CallCheckAt && C->Now >= C->CallCheckAt) {
    C->CallCheckAt = 0;
    C->Jobs |= JOB_CALL_QUERY;
  }
}

static bool OperationCanRun(const MBIM_CORE *C) {
  const MBIM_CORE_OP *Op = &C->Op;
  if (Op->WaitUntil <= C->Now || OpLostSim(C)) return true;
  if (Op->Routine != RtConnect || Op->Step != ConnectWait) return false;
  /* Only connect progress or cancellation can interrupt the interface wait.
     Unrelated URCs must never shorten radio retries or peer initialization. */
  return Op->Superseded || Op->InterfaceUp || C->TaskCount ||
         C->Sessions[Op->Command.P.Connect.SessionId].State != MBIM_ACTIVATION_STATE_ACTIVATING;
}

static void Pump(MBIM_CORE *C) {
  uint32_t Round;
  for (Round = 0; Round < 256U; Round++) {
    AtEngineTick(&C->At, C->Now);
    PhoneWork(C);
    ServicePendingCommands(C);
    if (C->Op.Routine == RtNone) {
      if (!StartNextOp(C)) {
        break;
      }
    } else if (C->Op.InFlight) {
      break;
    } else if (C->ModemState != MbimModemReady) {
      if (C->Op.HasCommand) {
        AnswerNotReady(C, &C->Op.Command);
      }
      OpDone(C);
    } else if (!OperationCanRun(C)) {
      break;
    } else {
      C->Op.WaitUntil = 0;
      RunOp(C);
    }
  }
}

/* ------------------------------------------------------------------ */
/* Host commands                                                       */
/* ------------------------------------------------------------------ */

static bool TidInUse(const MBIM_CORE *C, uint32_t Tid) {
  if (C->Routes && C->Routes->SwitchStep && C->Routes->HostRequest &&
      C->Routes->Mapping.TransactionId == Tid) return true;
  uint32_t I;
  if (C->Op.Routine != RtNone && C->Op.HasCommand &&
      C->Op.Command.TransactionId == Tid) {
    return true;
  }
  for (I = 0; I < C->PendingCount; I++) {
    if (C->Pending[I].TransactionId == Tid) {
      return true;
    }
  }
  return false;
}

static void Queue(MBIM_CORE *C, MBIM_CORE_COMMAND *Cmd, uint32_t Routine) {
  Cmd->Routine = Routine;
  Cmd->DueMs = Routine == RtConnect ? 0 : C->Now + MBIM_CORE_CAPS_WAIT_MS;
  const bool RadioOff = Routine == RtRadioSet && Cmd->P.Radio.State == MBIM_RADIO_OFF;
  const bool PacketDetach = Routine == RtPacketSet &&
      Cmd->P.Packet.Action == MBIM_PACKET_SERVICE_ACTION_DETACH;
  if (RadioOff || PacketDetach)
    CancelPendingActivations(C, VALUE_UNKNOWN,
                             RadioOff ? MBIM_STATUS_RADIO_POWER_OFF : MBIM_STATUS_CONTEXT_NOT_ACTIVATED);
  else if (Routine == RtDisconnect)
    CancelPendingActivations(C, Cmd->P.Connect.SessionId, MBIM_STATUS_CONTEXT_NOT_ACTIVATED);
  else if (Routine == RtConnect) {
    /* A newer CONNECT owns any queued request for its session. */
    CancelPendingActivations(C, Cmd->P.Connect.SessionId, MBIM_STATUS_BUSY);
    const bool WaitForSubscriber = C->ModemState == MbimModemReady &&
        !C->TransportDown && C->DesiredRadioOn && !C->SimAbsent &&
        C->ReadyState == MBIM_SUBSCRIBER_READY_NOT_INITIALIZED;
    const bool StandbyReconnect =
        C->StandbyDataInterrupted && (C->Standby & MbimStandbySessionEnded);
    const bool AwaitingRadio = C->DesiredRadioOn &&
        (!C->SwRadioOn || C->Stats.RecoveryPhase != RecoveryIdle);
    const bool WaitForRadio = AtReady(C) && (StandbyReconnect || AwaitingRadio) &&
        C->ReadyState == MBIM_SUBSCRIBER_READY_INITIALIZED &&
        !CanStartDeferredActivation(C);
    if (DataOwner(C) && (WaitForSubscriber || WaitForRadio)) {
      /* A CONNECT can arrive before the AT initialization or SIM read
         finishes. Keep the same host request and reserve one radio slot. */
      if (C->PendingCount >= MBIM_CORE_PENDING_COMMANDS - 1U) {
        ReplyActivation(C, Cmd, MBIM_STATUS_BUSY);
        C->Stats.ActivationBlocked++;
        return;
      }
      Cmd->P.Connect.WaitForSubscriber = WaitForSubscriber;
      Cmd->DueMs = C->Now + MBIM_CORE_CONNECT_WAIT_MS;
      C->Stats.ActivationDeferred++;
    } else if (AtReady(C) && BlockActivation(C, Cmd)) {
      return;
    }
  }
  /* These queries can be answered while RtInit is still using the AT port. */
  if ((Routine == RtSubscriber || Routine == RtRadioQuery) && !AtReady(C)) {
    AnswerNotReady(C, Cmd);
    return;
  }
  Cmd->SimGeneration = C->SimGeneration;
  if (C->PendingCount >= MBIM_CORE_PENDING_COMMANDS) {
    SendDone(C, Cmd, MBIM_STATUS_BUSY, NULL);
    return;
  }
  if (Routine == RtRadioSet) {
    if (C->TransportDown || C->ModemState == MbimModemOff || C->ModemState == MbimModemFailed) {
      AnswerNotReady(C, Cmd);
      return;
    }
    C->DesiredRadioOn = Cmd->P.Radio.State == MBIM_RADIO_ON;
    if (!C->DesiredRadioOn) {
      const uint32_t ActiveStandby = MbimStandbyDisplayOff | MbimStandbyDataAtEntry;
      C->StandbyDataInterrupted = (C->Standby & ActiveStandby) == ActiveStandby;
      if (C->Standby & MbimStandbyDisplayOff)
        C->Standby |= MbimStandbyHostRadioOff;
      C->Jobs &= ~JOB_DEFERRED_REGISTRATION;
      C->RecoveryAt = 0;
      if (C->Cpin == CpinNoReply) C->SubscriberAt = 0;
    }
    C->Jobs &= ~JOB_RADIO_RESUME;
    if (C->Op.Routine == RtRadioResume || C->Op.Routine == RtRadioSet) {
      C->Op.Superseded = true;
      C->Op.WaitUntil = 0;
    }
  }
  if (C->Op.Routine == RtConnect && (RadioOff || PacketDetach ||
      (Routine == RtDisconnect && C->Op.Command.P.Connect.SessionId == Cmd->P.Connect.SessionId))) {
    /* Drain an AT command already on the wire, then release anything it
       acquired. Waiting for a modem interface event is no longer needed. */
    C->Op.Superseded = true;
    C->Op.FinalStatus = RadioOff ? MBIM_STATUS_RADIO_POWER_OFF : MBIM_STATUS_CONTEXT_NOT_ACTIVATED;
  }
  C->Pending[C->PendingCount++] = *Cmd;
  if (IsDeferredActivation(Cmd)) ScheduleActivationRecovery(C, true);
}

static bool PinTextValid(const char *Pin, bool Required) {
  size_t N = StrLen(Pin, 17);
  if (N == 0) {
    return !Required;
  }
  return N <= 16U && AllDigits(Pin, N);
}

static void HandleSubscribeList(MBIM_CORE *C, const MBIM_CORE_COMMAND *Cmd,
                                const uint8_t *Info, size_t Len) {
  uint32_t Count;
  uint32_t I;
  bool ServiceAll[MBIM_CORE_SERVICES] = {false};
  uint32_t Mask[MBIM_CORE_SERVICES] = {0};
  MW W;
  if (!InU32(Info, Len, 0, &Count) || Count > 32U) {
    SendDone(C, Cmd, MBIM_STATUS_INVALID_PARAMETERS, NULL);
    return;
  }
  for (I = 0; I < Count; I++) {
    size_t Abs;
    size_t Size;
    uint32_t Cids;
    uint32_t J;
    uint32_t Service;
    if (!InOl(Info, Len, 0, 4U + I * 8U, &Abs, &Size) || Size < 20U ||
        !InU32(Info, Len, Abs + 16U, &Cids) || Cids > (Size - 20U) / 4U) {
      SendDone(C, Cmd, MBIM_STATUS_INVALID_PARAMETERS, NULL);
      return;
    }
    Service = ServiceByUuid(Info + Abs);
    if (Service == MBIM_CORE_SERVICES) {
      continue;
    }
    if (Cids == 0) {
      ServiceAll[Service] = true;
    }
    for (J = 0; J < Cids; J++) {
      uint32_t Cid = Rd32(Info + Abs + 20U + J * 4U);
      if (Cid < 32U) {
        Mask[Service] |= 1U << Cid;
      }
    }
  }
  C->SubscribeAll = false;
  memcpy(C->SubscribeServiceAll, ServiceAll, sizeof(ServiceAll));
  memcpy(C->SubscribeMask, Mask, sizeof(Mask));
  InfoBegin(C, &W, false);
  BuildSubscribeList(C, &W);
  SendDone(C, Cmd, MBIM_STATUS_SUCCESS, &W);
  RetrySubscriberNotice(C);
  RetryNetworkIndications(C);
}

/* AccessString, UserName, Password, Compression and AuthProtocol at Off in the
   structure at Base. Returns the status for the host. */
static uint32_t InAccess(const uint8_t *B, size_t Len, size_t Base, size_t Off,
                         uint32_t IpType, MBIM_CORE_ACCESS *Access) {
  int Rc;
  if (!InU32(B, Len, Base + Off + 28U, &Access->Auth) ||
      Access->Auth > MBIM_AUTH_PROTOCOL_MSCHAPV2 ||
      IpType > MBIM_CONTEXT_IP_TYPE_IPV4_AND_IPV6) {
    return MBIM_STATUS_INVALID_PARAMETERS;
  }
  if (Access->Auth == MBIM_AUTH_PROTOCOL_MSCHAPV2) { /* +EAPNSET has none */
    return MBIM_STATUS_NO_DEVICE_SUPPORT;
  }
  Access->IpType = IpType;
  Rc = InOlString(B, Len, Base, Off, Access->Apn, sizeof(Access->Apn));
  if (Rc != IN_OK) {
    return Rc == IN_MALFORMED ? MBIM_STATUS_INVALID_PARAMETERS
                              : MBIM_STATUS_INVALID_ACCESS_STRING;
  }
  Rc = InOlString(B, Len, Base, Off + 8U, Access->User, sizeof(Access->User));
  if (Rc == IN_OK) {
    Rc = InOlString(B, Len, Base, Off + 16U, Access->Password,
                    sizeof(Access->Password));
  }
  if (Rc != IN_OK) {
    return Rc == IN_MALFORMED ? MBIM_STATUS_INVALID_PARAMETERS
                              : MBIM_STATUS_INVALID_USER_NAME_PWD;
  }
  return MBIM_STATUS_SUCCESS;
}

static void HandleConnectSet(MBIM_CORE *C, MBIM_CORE_COMMAND *Cmd,
                             const uint8_t *Info, size_t Len) {
  MBIM_CORE_ACCESS *Access = &Cmd->P.Connect.Access;
  uint32_t Status;
  if (Len < MBIM_SET_CONNECT_FIXED_SIZE ||
      Rd32(Info) >= C->Config.MaxSessions ||
      Rd32(Info + 4) > MBIM_ACTIVATION_COMMAND_ACTIVATE) {
    SendDone(C, Cmd, MBIM_STATUS_INVALID_PARAMETERS, NULL);
    return;
  }
  Cmd->P.Connect.SessionId = Rd32(Info);
  if (Rd32(Info + 4) == MBIM_ACTIVATION_COMMAND_DEACTIVATE) {
    Queue(C, Cmd, RtDisconnect);
    return;
  }
  memcpy(Access->ContextType, Info + 44, 16);
  Status = InAccess(Info, Len, 0, 8, Rd32(Info + 40), Access);
  if (Status != MBIM_STATUS_SUCCESS) {
    SendDone(C, Cmd, Status, NULL);
    return;
  }
  if (C->Config.BlockHostIms && IsHostImsAccess(Access)) {
    C->Stats.HostImsBlocks++;
    SendDone(C, Cmd, MBIM_STATUS_CONTEXT_NOT_SUPPORTED, NULL);
    return;
  }
  Queue(C, Cmd, RtConnect);
}

static void HandleProvisionedContexts(MBIM_CORE *C, MBIM_CORE_COMMAND *Cmd,
                                      const uint8_t *Info, size_t Len) {
  const bool Set = Cmd->CommandType == MBIM_COMMAND_TYPE_SET;
  uint32_t Status = SubscriberStatus(C);
  MW W;
  if (Status != MBIM_STATUS_SUCCESS) {
    SendDone(C, Cmd, Status, NULL);
    return;
  }
  ProvisionedSync(C);
  if (!Set) {
    if (Len != 0) {
      SendDone(C, Cmd, MBIM_STATUS_INVALID_PARAMETERS, NULL);
      return;
    }
    InfoBegin(C, &W, false);
    BuildProvisionedContexts(C, &W);
    SendDone(C, Cmd, MBIM_STATUS_SUCCESS, &W);
    return;
  }
  if (Len < MBIM_SET_PROVISIONED_CONTEXT_FIXED_SIZE) {
    SendDone(C, Cmd, MBIM_STATUS_INVALID_PARAMETERS, NULL);
    return;
  }
  {
    const uint32_t ContextId = Rd32(Info);
    const uint8_t *const ContextType = Info + 4;
    if (UuidEqual(ContextType, mContextNone)) {
      MBIM_CORE_PROVISIONED *Existing;
      if (ContextId == MBIM_CONTEXT_ID_APPEND ||
          (Existing = ProvisionedFindId(C, ContextId)) == NULL) {
        SendDone(C, Cmd, MBIM_STATUS_INVALID_PARAMETERS, NULL);
        return;
      }
      memset(Existing, 0, sizeof(*Existing));
      C->ProvisionedModified = true;
      SendDone(C, Cmd, MBIM_STATUS_SUCCESS, NULL);
      return;
    }
    {
      const uint32_t Compression = Rd32(Info + 44);
      MBIM_CORE_ACCESS Access;
      char ProviderId[MBIM_PROVIDER_ID_MAX_CHARS + 1U];
      int Rc;
      MBIM_CORE_PROVISIONED *Slot = NULL;
      uint32_t TargetId = ContextId;
      uint32_t I;
      if (Compression > MBIM_COMPRESSION_ENABLE) {
        SendDone(C, Cmd, MBIM_STATUS_INVALID_PARAMETERS, NULL);
        return;
      }
      if (Compression != MBIM_COMPRESSION_NONE) {
        SendDone(C, Cmd, MBIM_STATUS_NO_DEVICE_SUPPORT, NULL);
        return;
      }
      memset(&Access, 0, sizeof(Access));
      memcpy(Access.ContextType, ContextType, 16);
      Status = InAccess(Info, Len, 0, 20, MBIM_CONTEXT_IP_TYPE_DEFAULT, &Access);
      if (Status != MBIM_STATUS_SUCCESS) {
        SendDone(C, Cmd, Status, NULL);
        return;
      }
      Rc = InOlString(Info, Len, 0, 52, ProviderId, sizeof(ProviderId));
      if (Rc != IN_OK) {
        SendDone(C, Cmd, MBIM_STATUS_INVALID_PARAMETERS, NULL);
        return;
      }
      if (ProviderId[0] != '\0' &&
          (StrLen(ProviderId, sizeof(ProviderId)) < 5U ||
           !AllDigits(ProviderId, StrLen(ProviderId, sizeof(ProviderId))))) {
        SendDone(C, Cmd, MBIM_STATUS_INVALID_PARAMETERS, NULL);
        return;
      }
      if (ContextId == MBIM_CONTEXT_ID_APPEND) {
        for (I = 0; I < MBIM_CORE_PROVISIONED_CONTEXTS; I++) {
          if (!C->Provisioned[I].InUse) {
            Slot = &C->Provisioned[I];
            break;
          }
        }
        if (Slot == NULL) {
          SendDone(C, Cmd, MBIM_STATUS_MEMORY_FULL, NULL);
          return;
        }
        TargetId = 1U;
        while (ProvisionedFindId(C, TargetId) != NULL) {
          TargetId++;
        }
      } else {
        Slot = ProvisionedFindId(C, ContextId);
        if (Slot == NULL) {
          for (I = 0; I < MBIM_CORE_PROVISIONED_CONTEXTS; I++) {
            if (!C->Provisioned[I].InUse) {
              Slot = &C->Provisioned[I];
              break;
            }
          }
          if (Slot == NULL) {
            SendDone(C, Cmd, MBIM_STATUS_MEMORY_FULL, NULL);
            return;
          }
        }
      }
      memset(Slot, 0, sizeof(*Slot));
      Slot->InUse = true;
      Slot->Auto = false;
      Slot->ContextId = TargetId;
      StrSet(Slot->ProviderId, sizeof(Slot->ProviderId), ProviderId,
             StrLen(ProviderId, sizeof(ProviderId)));
      Slot->Access = Access;
      C->ProvisionedModified = true;
      SendDone(C, Cmd, MBIM_STATUS_SUCCESS, NULL);
    }
  }
}

/* All three contexts, one for each roaming condition, or none. */
static bool InAttachContexts(const uint8_t *Info, size_t Len,
                             MBIM_CORE_ATTACH *Contexts) {
  uint32_t Seen = 0;
  uint32_t Count;
  uint32_t I;
  if (!InU32(Info, Len, 4, &Count) || Count != MBIM_CORE_ATTACH_CONTEXTS) {
    return false;
  }
  for (I = 0; I < MBIM_CORE_ATTACH_CONTEXTS; I++) {
    uint32_t Roaming;
    size_t Abs;
    size_t Size;
    if (!InOl(Info, Len, 0, 8U + I * 8U, &Abs, &Size) ||
        Size < MBIM_LTE_ATTACH_CONTEXT_FIXED_SIZE) {
      return false;
    }
    Roaming = Rd32(Info + Abs + 4);
    if (Roaming >= MBIM_CORE_ATTACH_CONTEXTS || (Seen & (1U << Roaming)) != 0 ||
        InAccess(Info, Abs + Size, Abs, 12, Rd32(Info + Abs),
                 &Contexts[Roaming].Access) != MBIM_STATUS_SUCCESS) {
      return false;
    }
    Contexts[Roaming].Source = Rd32(Info + Abs + 8);
    Seen |= 1U << Roaming;
  }
  return true;
}

static void HandleAttachConfig(MBIM_CORE *C, MBIM_CORE_COMMAND *Cmd,
                               const uint8_t *Info, size_t Len) {
  const bool Set = Cmd->CommandType == MBIM_COMMAND_TYPE_SET;
  uint32_t Operation;
  MW W;
  if (C->ReadyState != MBIM_SUBSCRIBER_READY_INITIALIZED) { /* the SIM's */
    SendDone(C, Cmd,
             Set ? MBIM_STATUS_WRITE_FAILURE : MBIM_STATUS_READ_FAILURE, NULL);
    return;
  }
  if (!Set) {
    InfoBegin(C, &W, false);
    BuildAttachConfig(C, &W);
    SendDone(C, Cmd, MBIM_STATUS_SUCCESS, &W);
    return;
  }
  AttachDefaults(Cmd->P.Attach.Contexts);
  if (!InU32(Info, Len, 0, &Operation) ||
      (Operation != MBIM_LTE_ATTACH_OPERATION_RESTORE_FACTORY &&
       (Operation != MBIM_LTE_ATTACH_OPERATION_DEFAULT ||
        !InAttachContexts(Info, Len, Cmd->P.Attach.Contexts)))) {
    SendDone(C, Cmd, MBIM_STATUS_INVALID_PARAMETERS, NULL);
    return;
  }
  Queue(C, Cmd, RtAttachSet);
}

static void HandleSmsSend(MBIM_CORE *C, MBIM_CORE_COMMAND *Cmd,
                          const uint8_t *Info, size_t Len) {
  static const char Hex[] = "0123456789ABCDEF";
  uint32_t Format;
  size_t Record;
  size_t RecordSize;
  size_t Pdu;
  size_t PduSize;
  size_t I;
  uint32_t Smsc;
  if (!InU32(Info, Len, 0, &Format) ||
      !InOl(Info, Len, 0, 4, &Record, &RecordSize)) {
    SendDone(C, Cmd, MBIM_STATUS_INVALID_PARAMETERS, NULL);
    return;
  }
  if (Format != MBIM_SMS_FORMAT_PDU) {
    SendDone(C, Cmd, MBIM_STATUS_SMS_FORMAT_NOT_SUPPORTED, NULL);
    return;
  }
  if (RecordSize < 8U ||
      !InOl(Info, Record + RecordSize, Record, 0, &Pdu, &PduSize) ||
      PduSize < 2U || PduSize > MBIM_SMS_MAX_PDU_BYTES) {
    SendDone(C, Cmd, MBIM_STATUS_INVALID_PARAMETERS, NULL);
    return;
  }
  Smsc = Info[Pdu];
  if (Smsc > 11U || Smsc + 1U >= PduSize) {
    SendDone(C, Cmd, MBIM_STATUS_INVALID_PARAMETERS, NULL);
    return;
  }
  Cmd->P.SmsSend.TpduLength = (uint32_t)(PduSize - 1U - Smsc);
  for (I = 0; I < PduSize; I++) {
    Cmd->P.SmsSend.Hex[I * 2U] = Hex[Info[Pdu + I] >> 4];
    Cmd->P.SmsSend.Hex[I * 2U + 1U] = Hex[Info[Pdu + I] & 0xFU];
  }
  Cmd->P.SmsSend.Hex[PduSize * 2U] = '\0';
  Queue(C, Cmd, RtSmsSend);
}

/* SimIo.h tickets are scoped to the requesting process and physical card.
 * The UI sends exactly one PDU per transaction. A poll cannot initiate TX. */
bool MbimLineSms(MBIM_CORE *C, uint32_t Owner, const SIM_SMS_REQUEST *R,
                 SIM_SMS_REPLY *Reply, uint64_t Now) {
  if (!C || !R || !Reply || !Owner || R->Target.Slot != C->Slot ||
      R->Target.Generation != C->LineGeneration || !PhoneOnline(C) ||
      (C->Routes && (C->Slot >= C->Routes->Available || C->Routes->SwitchStep))) return false;
  C->Now = Now;
  MBIM_APP_SMS *A = &C->Inbox;
  if (R->Action == SIM_SMS_FETCH) {
    if (!R->Ticket || A->Ticket != R->Ticket || A->Owner != Owner ||
        !A->State || (A->Expire && Now >= A->Expire) || R->Bytes || R->Index ||
        (R->Offset && R->Offset >= A->Count)) return false;
  } else {
    if (R->Ticket || R->Offset || R->Action < SIM_SMS_ALL || R->Action > SIM_SMS_SEND ||
        A->State == SIM_SMS_WAITING || !C->SmsReady ||
        (R->Action == SIM_SMS_INDEX) != (R->Index != 0) ||
        (R->Action != SIM_SMS_SEND && R->Bytes)) return false;
    if (R->Action == SIM_SMS_SEND && ((C->Jobs & JOB_SUBSCRIBER) || C->Op.Routine == RtSubscriber ||
        R->Bytes < 3 || R->Bytes > MBIM_SMS_MAX_PDU_BYTES ||
        R->Pdu[0] > 11 || R->Pdu[0] + 1U >= R->Bytes ||
        (R->Pdu[R->Pdu[0] + 1U] & 3U) != 1U)) return false;
    uint32_t ticket = A->Ticket + 1U;
    memset(A, 0, sizeof(*A));
    A->Owner = Owner;
    A->Ticket = ticket ? ticket : 1U;
    A->State = SIM_SMS_WAITING;
    MBIM_CORE_COMMAND Cmd;
    memset(&Cmd, 0, sizeof(Cmd));
    Cmd.Service = SVC_SMS;
    Cmd.AppTicket = A->Ticket;
    if (R->Action == SIM_SMS_SEND) {
      uint8_t data[20 + MBIM_SMS_MAX_PDU_BYTES];
      Wr32(data, MBIM_SMS_FORMAT_PDU);
      Wr32(data + 4, 12);
      Wr32(data + 8, R->Bytes + 8);
      Wr32(data + 12, 8);
      Wr32(data + 16, R->Bytes);
      memcpy(data + 20, R->Pdu, R->Bytes);
      Cmd.Cid = MBIM_CID_SMS_SEND;
      HandleSmsSend(C, &Cmd, data, 20U + R->Bytes);
    } else if (R->Index == UINT32_MAX) {
      if (Now < C->FlashUntil) {
        A->Records[0] = C->Flash;
        A->Count = 1;
      }
      A->State = SIM_SMS_DONE;
      A->Expire = Now + 60000U;
    } else {
      Cmd.Cid = MBIM_CID_SMS_READ;
      Cmd.P.Sms.Flag = R->Action == SIM_SMS_INDEX ? MBIM_SMS_FLAG_INDEX :
                       R->Action == SIM_SMS_UNREAD ? MBIM_SMS_FLAG_NEW : MBIM_SMS_FLAG_ALL;
      Cmd.P.Sms.Index = R->Index;
      Queue(C, &Cmd, RtSmsRead);
    }
    Pump(C);
  }
  memset(Reply, 0, sizeof(*Reply));
  Reply->Ticket = A->Ticket;
  Reply->State = A->State;
  Reply->Error = A->Error;
  Reply->Count = A->Count;
  if (A->Count && R->Offset < A->Count) {
    const MBIM_CORE_SMS_RECORD *record = A->Records + R->Offset;
    Reply->Index = record->AtIndex == AT_INDEX_NONE ? UINT32_MAX : record->AtIndex + 1U;
    Reply->Status = record->Status;
    Reply->Bytes = record->PduLength;
    memcpy(Reply->Pdu, record->Pdu, record->PduLength);
  }
  return true;
}

static void HandleBasicConnect(MBIM_CORE *C, MBIM_CORE_COMMAND *Cmd,
                               const uint8_t *Info, size_t Len) {
  bool Set = Cmd->CommandType == MBIM_COMMAND_TYPE_SET;
  uint32_t V;
  MW W;
  switch (Cmd->Cid) {
  case MBIM_CID_DEVICE_CAPS:
    if (Set) {
      break;
    }
    Queue(C, Cmd, RtDeviceCaps);
    return;
  case MBIM_CID_SUBSCRIBER_READY_STATUS:
    if (Set) {
      break;
    }
    /* During a startup probe, publish only a completed subscriber state.
       A partial response may contain an IMSI but no card information yet. */
    if (C->SubscriberAt || (C->Op.Routine == RtSubscriber &&
                            C->ReadyState == MBIM_SUBSCRIBER_READY_NOT_INITIALIZED)) {
      ReportSubscriber(C, Cmd, C->ReadyState);
      return;
    }
    Queue(C, Cmd, RtSubscriber);
    return;
  case MBIM_CID_RADIO_STATE:
    if (!Set) {
      Queue(C, Cmd, RtRadioQuery);
      return;
    }
    if (!InU32(Info, Len, 0, &V) || V > MBIM_RADIO_ON) {
      SendDone(C, Cmd, MBIM_STATUS_INVALID_PARAMETERS, NULL);
      return;
    }
    Cmd->P.Radio.State = V;
    Queue(C, Cmd, RtRadioSet);
    return;
  case MBIM_CID_PIN:
    if (!Set) {
      Queue(C, Cmd, RtPinQuery);
      return;
    }
    if (Len < 24U || !InU32(Info, Len, 0, &Cmd->P.Pin.Type) ||
        !InU32(Info, Len, 4, &Cmd->P.Pin.Operation) ||
        Cmd->P.Pin.Operation > MBIM_PIN_OPERATION_CHANGE ||
        InOlString(Info, Len, 0, 8, Cmd->P.Pin.Pin, sizeof(Cmd->P.Pin.Pin)) !=
            IN_OK ||
        InOlString(Info, Len, 0, 16, Cmd->P.Pin.NewPin,
                   sizeof(Cmd->P.Pin.NewPin)) != IN_OK ||
        !PinTextValid(Cmd->P.Pin.Pin, true) ||
        !PinTextValid(Cmd->P.Pin.NewPin,
                      Cmd->P.Pin.Operation == MBIM_PIN_OPERATION_CHANGE ||
                          Cmd->P.Pin.Type == MBIM_PIN_TYPE_PUK1)) {
      SendDone(C, Cmd, MBIM_STATUS_INVALID_PARAMETERS, NULL);
      return;
    }
    Queue(C, Cmd, RtPinSet);
    return;
  case MBIM_CID_PIN_LIST:
    if (Set) {
      break;
    }
    Queue(C, Cmd, RtPinList);
    return;
  case MBIM_CID_HOME_PROVIDER:
    if (Set) {
      break;
    }
    Queue(C, Cmd, RtHomeProvider);
    return;
  case MBIM_CID_PREFERRED_PROVIDERS:
    if (Set) {
      break;
    }
    InfoBegin(C, &W, false);
    BuildProviders(C, &W, false);
    SendDone(C, Cmd, MBIM_STATUS_SUCCESS, &W);
    return;
  case MBIM_CID_VISIBLE_PROVIDERS:
    if (Set) {
      break;
    }
    Queue(C, Cmd, RtVisibleProviders);
    return;
  case MBIM_CID_REGISTER_STATE:
    if (!Set) {
      Queue(C, Cmd, RtRegistration);
      return;
    }
    if (Len < 16U || !InU32(Info, Len, 8, &Cmd->P.Register.Action) ||
        Cmd->P.Register.Action > MBIM_REGISTER_ACTION_MANUAL ||
        InOlString(Info, Len, 0, 0, Cmd->P.Register.ProviderId,
                   sizeof(Cmd->P.Register.ProviderId)) != IN_OK ||
        (Cmd->P.Register.Action == MBIM_REGISTER_ACTION_MANUAL &&
         (StrLen(Cmd->P.Register.ProviderId, 8) < 5U ||
          !AllDigits(Cmd->P.Register.ProviderId,
                     StrLen(Cmd->P.Register.ProviderId, 8))))) {
      SendDone(C, Cmd, MBIM_STATUS_INVALID_PARAMETERS, NULL);
      return;
    }
    Queue(C, Cmd, RtRegisterSet);
    return;
  case MBIM_CID_PACKET_SERVICE:
    if (!Set) {
      Queue(C, Cmd, RtPacketQuery);
      return;
    }
    if (!InU32(Info, Len, 0, &V) || V > MBIM_PACKET_SERVICE_ACTION_DETACH) {
      SendDone(C, Cmd, MBIM_STATUS_INVALID_PARAMETERS, NULL);
      return;
    }
    Cmd->P.Packet.Action = V;
    Queue(C, Cmd, RtPacketSet);
    return;
  case MBIM_CID_SIGNAL_STATE:
    if (!Set) {
      Queue(C, Cmd, RtSignal);
      return;
    }
    if (Len < 12U) {
      SendDone(C, Cmd, MBIM_STATUS_INVALID_PARAMETERS, NULL);
      return;
    }
    /* WWAN_SET_SIGNAL_INDICATION: 0 is the default of the driver. */
    C->SignalInterval = Rd32(Info) != 0 ? Rd32(Info) : SIGNAL_INTERVAL_DEFAULT;
    C->RssiThreshold =
        Rd32(Info + 4) != 0 ? Rd32(Info + 4) : RSSI_THRESHOLD_DEFAULT;
    C->ErrorRateThreshold = Rd32(Info + 8) != 0
                                ? Rd32(Info + 8)
                                : MBIM_SIGNAL_THRESHOLD_DISABLED;
    InfoBegin(C, &W, false);
    BuildSignal(C, &W);
    SendDone(C, Cmd, MBIM_STATUS_SUCCESS, &W);
    return;
  case MBIM_CID_CONNECT:
    if (Set) {
      HandleConnectSet(C, Cmd, Info, Len);
      return;
    }
    if (!InU32(Info, Len, 0, &V) || V >= C->Config.MaxSessions) {
      SendDone(C, Cmd, MBIM_STATUS_INVALID_PARAMETERS, NULL);
      return;
    }
    InfoBegin(C, &W, false);
    BuildConnect(C, &W, V);
    SendDone(C, Cmd, MBIM_STATUS_SUCCESS, &W);
    return;
  case MBIM_CID_PROVISIONED_CONTEXTS:
    HandleProvisionedContexts(C, Cmd, Info, Len);
    return;
  case MBIM_CID_IP_CONFIGURATION:
    if (Set) {
      break;
    }
    if (!InU32(Info, Len, 0, &V) || V >= C->Config.MaxSessions) {
      SendDone(C, Cmd, MBIM_STATUS_INVALID_PARAMETERS, NULL);
      return;
    }
    if (C->Sessions[V].State != MBIM_ACTIVATION_STATE_ACTIVATED) {
      SendDone(C, Cmd, MBIM_STATUS_CONTEXT_NOT_ACTIVATED, NULL);
      return;
    }
    InfoBegin(C, &W, false);
    BuildIpConfiguration(C, &W, V);
    SendDone(C, Cmd, MBIM_STATUS_SUCCESS, &W);
    return;
  case MBIM_CID_DEVICE_SERVICES:
    if (Set) {
      break;
    }
    InfoBegin(C, &W, false);
    BuildDeviceServices(C, &W);
    SendDone(C, Cmd, MBIM_STATUS_SUCCESS, &W);
    return;
  case MBIM_CID_DEVICE_SERVICE_SUBSCRIBE_LIST:
    if (!Set) {
      break;
    }
    HandleSubscribeList(C, Cmd, Info, Len);
    return;
  case MBIM_CID_PACKET_STATISTICS: {
    MBIM_CORE_PACKET_STATS Stats;
    if (Set) {
      break;
    }
    memset(&Stats, 0, sizeof(Stats));
    if (C->Io.GetPacketStatistics != NULL) {
      C->Io.GetPacketStatistics(C->Io.Context, &Stats);
    }
    InfoBegin(C, &W, false);
    MwU32(&W, Stats.InDiscards);
    MwU32(&W, Stats.InErrors);
    MwU64(&W, Stats.InOctets);
    MwU64(&W, Stats.InPackets);
    MwU64(&W, Stats.OutOctets);
    MwU64(&W, Stats.OutPackets);
    MwU32(&W, Stats.OutErrors);
    MwU32(&W, Stats.OutDiscards);
    SendDone(C, Cmd, MBIM_STATUS_SUCCESS, &W);
    return;
  }
  case MBIM_CID_NETWORK_IDLE_HINT:
    if (Set) {
      if (!InU32(Info, Len, 0, &V) || V > MBIM_NETWORK_IDLE_HINT_ENABLED) {
        SendDone(C, Cmd, MBIM_STATUS_INVALID_PARAMETERS, NULL);
        return;
      }
      C->IdleHint = V;
    }
    InfoBegin(C, &W, false);
    MwU32(&W, C->IdleHint);
    SendDone(C, Cmd, MBIM_STATUS_SUCCESS, &W);
    return;
  case MBIM_CID_EMERGENCY_MODE:
    if (Set) {
      break;
    }
    InfoBegin(C, &W, false);
    MwU32(&W, MBIM_EMERGENCY_MODE_OFF);
    SendDone(C, Cmd, MBIM_STATUS_SUCCESS, &W);
    return;
  default:
    break;
  }
  SendDone(C, Cmd, MBIM_STATUS_NO_DEVICE_SUPPORT, NULL);
}

static void HandleSms(MBIM_CORE *C, MBIM_CORE_COMMAND *Cmd,
                      const uint8_t *Info, size_t Len) {
  bool Set = Cmd->CommandType == MBIM_COMMAND_TYPE_SET;
  uint32_t Format;
  switch (Cmd->Cid) {
  case MBIM_CID_SMS_CONFIGURATION:
    if (!Set) {
      Queue(C, Cmd, RtSmsConfigQuery);
      return;
    }
    if (!InU32(Info, Len, 0, &Format) ||
        InOlString(Info, Len, 0, 4, Cmd->P.Smsc.Address,
                   sizeof(Cmd->P.Smsc.Address)) != IN_OK) {
      SendDone(C, Cmd, MBIM_STATUS_INVALID_PARAMETERS, NULL);
      return;
    }
    if (Format != MBIM_SMS_FORMAT_PDU) {
      SendDone(C, Cmd, MBIM_STATUS_SMS_FORMAT_NOT_SUPPORTED, NULL);
      return;
    }
    {
      const char *A = Cmd->P.Smsc.Address;
      size_t N = StrLen(A, sizeof(Cmd->P.Smsc.Address));
      bool Plus = N != 0 && A[0] == '+';
      if (N < 2U || !AllDigits(A + (Plus ? 1 : 0), N - (Plus ? 1U : 0U))) {
        SendDone(C, Cmd, MBIM_STATUS_INVALID_PARAMETERS, NULL);
        return;
      }
      Cmd->P.Smsc.Type = Plus ? 145U : 129U;
    }
    Queue(C, Cmd, RtSmsConfigSet);
    return;
  case MBIM_CID_SMS_READ:
    if (Set) {
      break;
    }
    if (!InU32(Info, Len, 0, &Format) || Len < 12U ||
        !InU32(Info, Len, 4, &Cmd->P.Sms.Flag) ||
        !InU32(Info, Len, 8, &Cmd->P.Sms.Index) ||
        Cmd->P.Sms.Flag > MBIM_SMS_FLAG_DRAFT ||
        (Cmd->P.Sms.Flag == MBIM_SMS_FLAG_INDEX &&
         Cmd->P.Sms.Index == MBIM_MESSAGE_INDEX_NONE)) {
      SendDone(C, Cmd, MBIM_STATUS_INVALID_PARAMETERS, NULL);
      return;
    }
    if (Format != MBIM_SMS_FORMAT_PDU) {
      SendDone(C, Cmd, MBIM_STATUS_SMS_FORMAT_NOT_SUPPORTED, NULL);
      return;
    }
    Queue(C, Cmd, RtSmsRead);
    return;
  case MBIM_CID_SMS_SEND:
    if (!Set) {
      break;
    }
    HandleSmsSend(C, Cmd, Info, Len);
    return;
  case MBIM_CID_SMS_DELETE:
    if (!Set) {
      break;
    }
    if (Len < 8U || !InU32(Info, Len, 0, &Cmd->P.Sms.Flag) ||
        !InU32(Info, Len, 4, &Cmd->P.Sms.Index) ||
        Cmd->P.Sms.Flag > MBIM_SMS_FLAG_DRAFT ||
        (Cmd->P.Sms.Flag == MBIM_SMS_FLAG_INDEX &&
         Cmd->P.Sms.Index == MBIM_MESSAGE_INDEX_NONE)) {
      SendDone(C, Cmd, MBIM_STATUS_INVALID_PARAMETERS, NULL);
      return;
    }
    Queue(C, Cmd, RtSmsDelete);
    return;
  case MBIM_CID_SMS_MESSAGE_STORE_STATUS:
    if (Set) {
      break;
    }
    Queue(C, Cmd, RtSmsStoreStatus);
    return;
  default:
    break;
  }
  SendDone(C, Cmd, MBIM_STATUS_NO_DEVICE_SUPPORT, NULL);
}

/* One Windows packet data executor. Each physical subscriber retains its
 * own AT engine, registration, IMS, call and message store, including while
 * the host selects the other data SIM. See DSDS.md. */
static uint32_t LineState(const MBIM_CORE *C) {
  switch (C->ReadyState) {
  case MBIM_SUBSCRIBER_READY_SIM_NOT_INSERTED: return SIM_EMPTY;
  case MBIM_SUBSCRIBER_READY_DEVICE_LOCKED: return SIM_LOCKED;
  case MBIM_SUBSCRIBER_READY_INITIALIZED: return SIM_READY;
  case MBIM_SUBSCRIBER_READY_FAILURE:
  case MBIM_SUBSCRIBER_READY_BAD_SIM: return SIM_ERROR;
  default: return SIM_UNKNOWN;
  }
}

static uint32_t SlotState(const MBIM_ROUTES *R, uint32_t Slot) {
  if (Slot >= R->Available) return 0U;
  switch (LineState(R->Lines[Slot])) {
  case SIM_EMPTY: return 3U;
  case SIM_LOCKED: return 5U; /* WwanUiccSlotStateActive so host can select to unlock PIN */
  case SIM_READY: return 5U;
  case SIM_ERROR: return 6U;
  default: return 0U;
  }
}

static bool HasData(const MBIM_CORE *C) {
  for (uint32_t I = 0; I < C->Config.MaxSessions; ++I) {
    uint32_t State = C->Sessions[I].State;
    if (State != MBIM_ACTIVATION_STATE_DEACTIVATED && State != MBIM_ACTIVATION_STATE_UNKNOWN)
      return true;
  }
  return false;
}

void MbimLinesInitialize(MBIM_ROUTES *R, MBIM_CORE *First, MBIM_CORE *Second, uint64_t Id) {
  memset(R, 0, sizeof(*R));
  R->Lines[0] = First;
  R->Lines[1] = Second;
  R->Executors = 1U;
  R->ModemId = Id;
  for (uint32_t I = 0; I < SIM_COUNT; I++) {
    R->ExecSlot[I] = I;
    R->Lines[I]->Routes = R;
    R->Lines[I]->Slot = I;
    R->Lines[I]->ExecutorIndex = I;
  }
}

void MbimLinesSetExecutors(MBIM_ROUTES *R, uint32_t Executors) {
  if (!R) return;
  R->Executors = Executors == SIM_COUNT ? SIM_COUNT : 1U;
  for (uint32_t I = 0; I < SIM_COUNT; I++) {
    R->ExecSlot[I] = I;
    R->Lines[I]->ExecutorIndex = R->Executors == SIM_COUNT ? I : 0U;
  }
}

MBIM_CORE *MbimLinesExecutor(MBIM_ROUTES *R, uint32_t Exec) {
  if (!R) return NULL;
  if (R->Executors < SIM_COUNT) return R->Lines[R->DataSlot];
  uint32_t Slot = Exec < SIM_COUNT ? R->ExecSlot[Exec] : 0U;
  return R->Lines[Slot < SIM_COUNT ? Slot : 0U];
}

uint32_t MbimLinesSlotExecutor(const MBIM_ROUTES *R, uint32_t Slot) {
  if (!R || R->Executors < SIM_COUNT) return 0U;
  for (uint32_t E = 0; E < SIM_COUNT; ++E) {
    if (R->ExecSlot[E] == Slot) return E;
  }
  return 0U;
}

void MbimLinesStatus(const MBIM_ROUTES *R, SIM_STATUS *S) {
  memset(S, 0, sizeof(*S));
  S->Version = SIM_IO_VERSION;
  /* With only the raw channel available the app can address SIM1 only.
   * Keep a stored SIM2 data preference inside the host and fence data
   * activation until CMUX returns. Do not substitute a different plan. */
  S->DataSlot = R->Available == 1U ? 0U : R->DataSlot;
  S->SwitchError = R->SwitchError;
  if (R->Available == SIM_COUNT) S->Flags |= SIM_DUAL;
  if (R->SwitchStep) S->Flags |= SIM_SWITCHING;
  for (unsigned I = 0; I < R->Available; I++) {
    const MBIM_CORE *C = R->Lines[I];
    SIM_LINE *L = S->Lines + I;
    L->State = LineState(C);
    L->Generation = C->LineGeneration;
    L->Registered = C->SwRadioOn && L->State == SIM_READY && Registered(C);
    L->SmsIndex = C->LastSmsIndex;
    L->Phone = C->Phone;
    if (HasData(C)) S->Flags |= SIM_CONNECTED;
  }
}

bool MbimLineCall(MBIM_ROUTES *R, const SIM_CALL *Call, uint64_t Now) {
  unsigned Slot = Call->Target.Slot;
  if (Slot >= R->Available || R->SwitchStep) return false;
  MBIM_CORE *C = R->Lines[Slot];
  if (C->LineGeneration != Call->Target.Generation || LineState(C) != SIM_READY) return false;
  if (Call->Request.Action == MDM_PHONE_ACTION_DIAL || Call->Request.Action == MDM_PHONE_ACTION_ANSWER) {
    MBIM_CORE *Other = R->Lines[1U - Slot];
    if (Other->Phone.Pending || (Other->Phone.State != MDM_PHONE_STATE_IDLE &&
        !(Other->Phone.State == MDM_PHONE_STATE_RINGING &&
          Call->Request.Action == MDM_PHONE_ACTION_ANSWER))) return false;
  }
  return MbimCorePhoneRequest(C, &Call->Request, Now);
}

void MbimLineUrc(MBIM_CORE *C, const uint8_t *Data, size_t Length, uint64_t Now) {
  C->Now = Now;
  AtEngineFeed(&C->Notifications, Data, Length, Now);
  Pump(C);
}

static void BuildMapping(const MBIM_ROUTES *R, MW *W) {
  if (R->Executors == SIM_COUNT) {
    MwU32(W, SIM_COUNT);
    MwU32(W, 20U);
    MwU32(W, 4U);
    MwU32(W, 24U);
    MwU32(W, 4U);
    MwU32(W, R->ExecSlot[0]);
    MwU32(W, R->ExecSlot[1]);
  } else {
    MwU32(W, 1U);
    MwU32(W, 12U);
    MwU32(W, 4U);
    MwU32(W, R->DataSlot);
  }
}

static void MappingReply(MBIM_CORE *C, const MBIM_CORE_COMMAND *Cmd, uint32_t Status) {
  MW W;
  InfoBegin(C, &W, false);
  BuildMapping(C->Routes, &W);
  SendDone(C, Cmd, Status, &W);
}

static void ResetIndicated(MBIM_CORE *C) {
  C->IndicatedReadyState = MBIM_SUBSCRIBER_READY_NOT_INITIALIZED;
  C->IndicatedRegisterState = MBIM_REGISTER_STATE_UNKNOWN;
  C->IndicatedDataClass = 0;
  C->IndicatedProviderId[0] = '\0';
  C->IndicatedPacketState = MBIM_PACKET_SERVICE_STATE_UNKNOWN;
  C->IndicatedPacketClass = 0;
  C->RegisterNoticePending = C->PacketNoticePending = false;
  C->IndicatedLte = false;
  C->IndicatedRssi = MBIM_RSSI_UNKNOWN;
  C->IndicatedErrorRate = MBIM_ERROR_RATE_UNKNOWN;
  C->LastSignalIndication = 0;
  C->IndicatedSmsStorage = 0;
}

static void SwapBytes(uint8_t *A, uint8_t *B, size_t N) {
  uint8_t Tmp[256];
  while (N) {
    size_t K = N > sizeof(Tmp) ? sizeof(Tmp) : N;
    memcpy(Tmp, A, K);
    memcpy(A, B, K);
    memcpy(B, Tmp, K);
    A += K;
    B += K;
    N -= K;
  }
}

static bool SwitchCanStart(const MBIM_ROUTES *R, bool HostRequest) {
  if (R->Available != SIM_COUNT) return false;
  if (!HostRequest && !R->DualRadio) return false;
  for (unsigned I = 0; I < SIM_COUNT; ++I) {
    const MBIM_CORE *C = R->Lines[I];
    if (!AtReady(C) || C->Phone.Pending || C->Phone.State != MDM_PHONE_STATE_IDLE)
      return false;
    if (!HostRequest && (!C->SwRadioOn || !C->DesiredRadioOn ||
                         C->Inbox.State == SIM_SMS_WAITING))
      return false;
  }
  return true;
}

static bool SwitchLinesIdle(const MBIM_ROUTES *R) {
  const bool AllowQueuedConnect = R->Executors == SIM_COUNT && !R->SwapExecutors;
  for (unsigned I = 0; I < SIM_COUNT; ++I) {
    const MBIM_CORE *C = R->Lines[I];
    if (C->Op.Routine != RtNone || C->At.Draining || C->ReasmActive ||
        C->TaskCount || C->Inbox.State == SIM_SMS_WAITING)
      return false;
    if (!AllowQueuedConnect && C->PendingCount)
      return false;
  }
  return true;
}

static void StartSwitchStep(MBIM_ROUTES *R, unsigned Step) {
  R->SwitchStep = Step;
  R->ControlSlot = (Step == SwitchWaitIdle || Step == SwitchReleaseData ||
                    Step == SwitchDetach || Step == RestoreRoute || Step == RestoreEnable)
                       ? R->DataSlot
                       : R->NextSlot;
}

static bool BeginSelect(MBIM_ROUTES *R, SIM_TARGET Target, bool HostRequest, uint64_t Now) {
  if (Target.Slot >= R->Available || R->SwitchStep) return false;
  if (!HostRequest && Target.Generation != R->Lines[Target.Slot]->LineGeneration) return false;
  if (R->DataSlot == Target.Slot && !R->Uncertain) return true;
  if (!SwitchCanStart(R, HostRequest)) return false;
  if (!HostRequest && LineState(R->Lines[Target.Slot]) != SIM_READY) return false;
  R->NextSlot = Target.Slot;
  R->SwitchGeneration = R->Lines[Target.Slot]->LineGeneration;
  R->OriginalGeneration = R->Lines[R->DataSlot]->LineGeneration;
  R->HostRequest = HostRequest;
  R->SwapExecutors = R->Executors == 1U;
  R->DataHandover = false;
  R->RequestExec = 0U;
  R->SwitchDetachNeeded = false;
  R->SwitchError = 0;
  R->SwitchDue = Now + 30000U;
  StartSwitchStep(R, SwitchWaitIdle);
  return true;
}

static bool BeginDataHandover(MBIM_ROUTES *R, uint32_t Slot, uint64_t Now) {
  if (!R || Slot >= R->Available || R->SwitchStep) return false;
  if (!SwitchCanStart(R, true)) return false;
  if (LineState(R->Lines[Slot]) != SIM_READY) return false;
  R->NextSlot = Slot;
  R->SwitchGeneration = R->Lines[Slot]->LineGeneration;
  R->OriginalGeneration = R->Lines[R->DataSlot]->LineGeneration;
  R->HostRequest = false;
  R->SwapExecutors = false;
  R->DataHandover = true;
  R->SwitchDetachNeeded = false;
  R->SwitchError = 0;
  R->SwitchDue = Now + 30000U;
  StartSwitchStep(R, SwitchWaitIdle);
  return true;
}

static bool BeginExecutorSwap(MBIM_ROUTES *R, uint32_t ReqExec, const MBIM_CORE_COMMAND *Cmd, uint64_t Now) {
  if (R->Available != SIM_COUNT || R->SwitchStep) return false;
  if (!SwitchCanStart(R, true)) return false;
  R->NextSlot = 1U - R->DataSlot;
  R->SwitchGeneration = R->Lines[R->NextSlot]->LineGeneration;
  R->OriginalGeneration = R->Lines[R->DataSlot]->LineGeneration;
  R->HostRequest = true;
  R->SwapExecutors = true;
  R->DataHandover = false;
  R->RequestExec = ReqExec;
  R->Mapping = *Cmd;
  R->SwitchDetachNeeded = false;
  R->SwitchError = 0;
  R->SwitchDue = Now + 30000U;
  StartSwitchStep(R, SwitchWaitIdle);
  return true;
}

bool MbimLinesSelect(MBIM_ROUTES *R, SIM_TARGET Target, uint64_t Now) {
  return BeginSelect(R, Target, false, Now);
}

/* Move only the Windows protocol link (1-executor DSSA). No AT parser, phone,
 * PDU, APN, subscriber cache or network context moves between cards. */
static void MoveDataHost(MBIM_ROUTES *R) {
  MBIM_CORE *From = R->Lines[R->DataSlot], *To = R->Lines[R->NextSlot];
  if (From == To) return;
  const size_t Begin = offsetof(MBIM_CORE, Opened);
  const size_t Bytes = offsetof(MBIM_CORE, Pending) - Begin;
  memcpy((uint8_t *)To + Begin, (const uint8_t *)From + Begin, Bytes);
  memset((uint8_t *)From + Begin, 0, Bytes);
  From->Mct = From->Config.MaxControlTransfer;
  ResetIndicated(To);
  if (LineState(To) == SIM_READY) {
    To->Jobs |= JOB_ATTACH | JOB_REGISTRATION | JOB_SIGNAL;
  } else {
    To->Jobs |= JOB_SUBSCRIBER | JOB_REGISTRATION | JOB_SIGNAL;
  }
  R->DataSlot = R->NextSlot;
  if (++From->LineGeneration == 0) ++From->LineGeneration;
  if (++To->LineGeneration == 0) ++To->LineGeneration;
  PhoneChanged(From);
  PhoneChanged(To);
}

/* Swap the two Windows protocol links between physical slots (2-executor DSDS). */
static void SwapExecutorLinks(MBIM_ROUTES *R) {
  MBIM_CORE *A = R->Lines[0], *B = R->Lines[1];
  const size_t Begin = offsetof(MBIM_CORE, Opened);
  const size_t Bytes = offsetof(MBIM_CORE, Pending) - Begin;
  SwapBytes((uint8_t *)A + Begin, (uint8_t *)B + Begin, Bytes);
  uint32_t Tmp = R->ExecSlot[0];
  R->ExecSlot[0] = R->ExecSlot[1];
  R->ExecSlot[1] = Tmp;
  R->Lines[R->ExecSlot[0]]->ExecutorIndex = 0U;
  R->Lines[R->ExecSlot[1]]->ExecutorIndex = 1U;
  ResetIndicated(A);
  ResetIndicated(B);
  if (++A->LineGeneration == 0) ++A->LineGeneration;
  if (++B->LineGeneration == 0) ++B->LineGeneration;
  PhoneChanged(A);
  PhoneChanged(B);
}

void MbimLinesFallbackRaw(MBIM_ROUTES *R) {
  if (!R) return;
  R->SwitchError = MBIM_STATUS_NO_DEVICE_SUPPORT;
  R->Uncertain = true;
  if (R->Executors == 1U && R->DataSlot) {
    R->NextSlot = 0;
    MoveDataHost(R);
  }
}

static void IndicateFullHostState(MBIM_CORE *C) {
  MW W;
  if (!C->Opened) return;
  IndicateRadio(C);
  IndicateSubscriber(C);
  IndicateNetworkChanges(C);
  InfoBegin(C, &W, true);
  BuildSmsConfiguration(C, &W);
  SendIndication(C, SVC_SMS, MBIM_CID_SMS_CONFIGURATION, &W);
}

static void FinishSwitch(MBIM_ROUTES *R, uint32_t Error, bool Uncertain) {
  const bool WasHost = R->HostRequest;
  const bool WasSwap = R->SwapExecutors;
  const uint32_t ReqExec = R->RequestExec;
  const uint32_t Next = R->NextSlot;
  if (Error != MBIM_STATUS_SUCCESS) {
    for (unsigned I = 0; I < SIM_COUNT; ++I) {
      MBIM_CORE_OP *Op = &R->Lines[I]->Op;
      if (Op->Routine == RtSelectData) Op->Superseded = true;
    }
  } else {
    if (R->Executors == SIM_COUNT) {
      if (WasSwap) SwapExecutorLinks(R);
      else R->DataSlot = Next;
    } else {
      MoveDataHost(R);
    }
  }
  R->SwitchError = Error;
  R->Uncertain = Uncertain;
  R->SwitchStep = 0;
  R->SwitchDue = 0;
  R->SwitchDetachNeeded = false;
  R->HostRequest = false;
  R->SwapExecutors = false;
  if (!Error) R->DataHandover = false;

  if (R->Executors == SIM_COUNT) {
    MBIM_CORE *Rep = MbimLinesExecutor(R, ReqExec);
    if (WasHost) MappingReply(Rep, &R->Mapping, Error);
    if (!Error && WasSwap) {
      for (uint32_t E = 0; E < SIM_COUNT; ++E) {
        MBIM_CORE *Line = MbimLinesExecutor(R, E);
        if (Line->Opened && (!WasHost || E != ReqExec)) {
          MW W;
          InfoBegin(Line, &W, true);
          BuildMapping(R, &W);
          SendIndication(Line, SVC_EXTENSIONS, MBIM_CID_MS_DEVICE_SLOT_MAPPINGS, &W);
        }
        IndicateFullHostState(Line);
      }
    } else if (!WasSwap && Next < SIM_COUNT) {
      /* Resume any queued RtConnect waiting on data handover (success or error). */
      Pump(R->Lines[Next]);
    }
    return;
  }

  MBIM_CORE *C = R->Lines[R->DataSlot];
  if (WasHost) MappingReply(C, &R->Mapping, Error);
  if (!Error) {
    if (!WasHost) {
      MW W;
      InfoBegin(C, &W, true);
      BuildMapping(R, &W);
      SendIndication(C, SVC_EXTENSIONS, MBIM_CID_MS_DEVICE_SLOT_MAPPINGS, &W);
    }
    IndicateFullHostState(C);
  }
}

static bool SameCards(const MBIM_ROUTES *R) {
  return R->Lines[R->NextSlot]->LineGeneration == R->SwitchGeneration &&
         R->Lines[R->DataSlot]->LineGeneration == R->OriginalGeneration;
}

static void AdvanceAfterRelease(MBIM_ROUTES *R) {
  if (R->Executors == SIM_COUNT && R->SwapExecutors) {
    /* Swapping executor-to-slot mapping only moves the Windows MBIM endpoints;
     * modem data routing follows on demand when an executor activates data. */
    FinishSwitch(R, MBIM_STATUS_SUCCESS, false);
    return;
  }
  MBIM_CORE *From = R->Lines[R->DataSlot];
  R->SwitchDetachNeeded = R->DualRadio && From->SwRadioOn && LineState(From) != SIM_EMPTY;
  if (R->SwitchDetachNeeded) {
    StartSwitchStep(R, SwitchDetach);
  } else if (R->DualRadio) {
    StartSwitchStep(R, SwitchRoute);
  } else {
    FinishSwitch(R, MBIM_STATUS_SUCCESS, false);
  }
}

/* The radio and call paths stay up. A target data assignment is published
 * only after the modem accepted all steps. Roll back an interrupted move
 * without re-issuing a failed data activation. */
static void RunSelectData(MBIM_CORE *C) {
  MBIM_ROUTES *R = C->Routes;
  /* A reply to an expired switch may arrive during a newer one. */
  if (C->Op.Superseded || !R || !R->SwitchStep || R->ControlSlot != C->Slot) {
    OpDone(C);
    return;
  }
  uint32_t Step = R->SwitchStep;
  if (!SameCards(R) || C->Now >= R->SwitchDue) {
    OpDone(C);
    FinishSwitch(R, MBIM_STATUS_FAILURE, true);
    return;
  }
  if (Step == SwitchReleaseData) {
    if (R->Lines[0]->Phone.State || R->Lines[1]->Phone.State ||
        R->Lines[0]->Phone.Pending || R->Lines[1]->Phone.Pending) {
      OpDone(C);
      FinishSwitch(R, MBIM_STATUS_BUSY, R->Uncertain);
      return;
    }
    if (ReleaseSessions(C)) return;
    OpDone(C);
    AdvanceAfterRelease(R);
    return;
  }
  if (!C->Op.Step) {
    const AT_ARG Slot = {C->Slot + 1U, NULL};
    switch (Step) {
    case SwitchDetach:
    case RestoreDisable: OpIssue(C, 1, MbimAtDenyData, NULL, 0); break;
    case SwitchRoute:
    case RestoreRoute: OpIssue(C, 1, MbimAtSelectData, &Slot, 1); break;
    case SwitchEnable:
    case RestoreEnable: OpIssue(C, 1, MbimAtDataAllow, NULL, 0); break;
    default: OpIssue(C, 1, MbimAtDataSettings, NULL, 0); break;
    }
    return;
  }
  uint32_t Status = OpStatus(C);
  OpDone(C);
  if (Step >= RestoreDisable) {
    if (Status || Step == RestoreEnable ||
        (Step == RestoreRoute && !R->SwitchDetachNeeded)) {
      FinishSwitch(R, R->SwitchError, Status != MBIM_STATUS_SUCCESS);
    } else StartSwitchStep(R, Step + 1U);
    return;
  }
  if (Status || R->Lines[0]->Phone.State || R->Lines[1]->Phone.State) {
    R->SwitchError = Status ? Status : MBIM_STATUS_BUSY;
    if (Step == SwitchDetach && Status && C->Op.Result != AtResultTimeout) {
      FinishSwitch(R, Status, R->Uncertain);
    } else if (Step == SwitchRoute && !R->SwitchDetachNeeded && Status &&
               C->Op.Result != AtResultTimeout) {
      FinishSwitch(R, Status, R->Uncertain);
    } else StartSwitchStep(R, Step >= SwitchEnable ? RestoreDisable : RestoreRoute);
  } else if (Step == SwitchRoute &&
             (!C->SwRadioOn || LineState(C) != SIM_READY)) {
    FinishSwitch(R, MBIM_STATUS_SUCCESS, false);
  } else if (Step == SwitchSettings) {
    C->DataSetupPending = false;
    FinishSwitch(R, MBIM_STATUS_SUCCESS, false);
  } else StartSwitchStep(R, Step + 1);
}

void MbimLinesUpdate(MBIM_ROUTES *R, uint64_t Now) {
  if (!R->Available) return;
  for (unsigned pass = 0; R->SwitchStep && pass < 8; ++pass) {
    if (Now >= R->SwitchDue || !SameCards(R)) {
      const bool RouteMayHaveChanged = R->SwitchStep >= SwitchDetach;
      FinishSwitch(R, MBIM_STATUS_FAILURE, R->Uncertain || RouteMayHaveChanged);
      break;
    }
    if (R->SwitchStep == SwitchWaitIdle) {
      if (R->Lines[0]->Phone.State != MDM_PHONE_STATE_IDLE ||
          R->Lines[1]->Phone.State != MDM_PHONE_STATE_IDLE ||
          R->Lines[0]->Phone.Pending || R->Lines[1]->Phone.Pending) {
        FinishSwitch(R, MBIM_STATUS_BUSY, R->Uncertain);
        break;
      }
      if (!SwitchLinesIdle(R)) break;
      if (HasData(R->Lines[R->DataSlot])) {
        StartSwitchStep(R, SwitchReleaseData);
      } else {
        AdvanceAfterRelease(R);
        if (!R->SwitchStep) break;
      }
    }
    MBIM_CORE *Actor = R->Lines[R->ControlSlot];
    if (Actor->Op.Routine != RtNone || Actor->At.Draining) break;
    Actor->Now = Now;
    OpStart(Actor, RtSelectData, NULL);
    Pump(Actor);
    if (Actor->Op.InFlight) break;
  }
  for (uint32_t E = 0; E < R->Executors; ++E) {
    MBIM_CORE *C = MbimLinesExecutor(R, E);
    for (uint32_t I = 0; I < SIM_COUNT; ++I) {
      uint32_t State = SlotState(R, I);
      if (R->LastSlotState[E][I] != State && C->Opened && R->ModemId) {
        MW W;
        InfoBegin(C, &W, true);
        MwU32(&W, I);
        MwU32(&W, State);
        SendIndication(C, SVC_EXTENSIONS, MBIM_CID_MS_SLOT_INFO_STATUS, &W);
      }
      R->LastSlotState[E][I] = State;
    }
  }
}

static void HandleExtensions(MBIM_CORE *C, MBIM_CORE_COMMAND *Cmd,
                             const uint8_t *Info, size_t Len) {
  MW W;
  MBIM_ROUTES *R = C->Routes;
  bool Set = Cmd->CommandType == MBIM_COMMAND_TYPE_SET;
  uint32_t Slot;
  if (R && R->ModemId && Cmd->Cid == MBIM_CID_MS_SYS_CAPS && !Set && !Len) {
    InfoBegin(C, &W, false);
    MwU32(&W, R->Executors); /* 2 for DSDS, 1 for DSSA */
    MwU32(&W, SIM_COUNT);
    MwU32(&W, 1); /* DSDS concurrency = 1 active data bearer */
    MwU64(&W, R->ModemId);
    SendDone(C, Cmd, MBIM_STATUS_SUCCESS, &W);
  } else if (R && R->ModemId && Cmd->Cid == MBIM_CID_MS_DEVICE_CAPS_V2 && !Set && !Len) {
    Queue(C, Cmd, RtDeviceCaps);
  } else if (R && R->ModemId && Cmd->Cid == MBIM_CID_MS_DEVICE_SLOT_MAPPINGS) {
    uint32_t Count = 0;
    size_t Off = 0, Size = 0;
    if (!Set) {
      MappingReply(C, Cmd, Len ? MBIM_STATUS_INVALID_PARAMETERS : MBIM_STATUS_SUCCESS);
    } else if (R->Executors == SIM_COUNT) {
      uint32_t Map[SIM_COUNT] = {0};
      bool Valid = InU32(Info, Len, 0, &Count) && Count == SIM_COUNT;
      for (uint32_t I = 0; Valid && I < SIM_COUNT; ++I) {
        Valid = InOl(Info, Len, 0, 4U + I * 8U, &Off, &Size) &&
                Off >= 4U + SIM_COUNT * 8U && Size == 4U &&
                InU32(Info, Len, Off, &Map[I]) && Map[I] < SIM_COUNT;
      }
      if (!Valid || Map[0] == Map[1]) {
        MappingReply(C, Cmd, MBIM_STATUS_INVALID_PARAMETERS);
      } else if (Map[0] == R->ExecSlot[0] && Map[1] == R->ExecSlot[1]) {
        MappingReply(C, Cmd, MBIM_STATUS_SUCCESS);
      } else if (!BeginExecutorSwap(R, C->ExecutorIndex, Cmd, C->Now)) {
        MappingReply(C, Cmd, MBIM_STATUS_BUSY);
      }
    } else if (!InU32(Info, Len, 0, &Count) || Count != 1U ||
               !InOl(Info, Len, 0, 4U, &Off, &Size) || Off < 12U || Size != 4U ||
               !InU32(Info, Len, Off, &Slot) || Slot >= SIM_COUNT) {
      MappingReply(C, Cmd, MBIM_STATUS_INVALID_PARAMETERS);
    } else {
      SIM_TARGET Target = {Slot, R->Lines[Slot]->LineGeneration};
      if (!BeginSelect(R, Target, true, C->Now)) MappingReply(C, Cmd, MBIM_STATUS_BUSY);
      else if (!R->SwitchStep) MappingReply(C, Cmd, MBIM_STATUS_SUCCESS);
      else { R->Mapping = *Cmd; }
    }
  } else if (R && R->ModemId && Cmd->Cid == MBIM_CID_MS_SLOT_INFO_STATUS && !Set) {
    if (Len != 4 || (Slot = Rd32(Info)) >= SIM_COUNT) {
      SendDone(C, Cmd, MBIM_STATUS_INVALID_PARAMETERS, NULL);
      return;
    }
    InfoBegin(C, &W, false);
    MwU32(&W, Slot);
    MwU32(&W, SlotState(R, Slot));
    SendDone(C, Cmd, MBIM_STATUS_SUCCESS, &W);
  } else if (Cmd->Cid == MBIM_CID_LTE_ATTACH_CONFIG) {
    HandleAttachConfig(C, Cmd, Info, Len);
  } else if (Cmd->Cid == MBIM_CID_LTE_ATTACH_STATUS &&
             Cmd->CommandType == MBIM_COMMAND_TYPE_QUERY) {
    InfoBegin(C, &W, false);
    BuildAttachStatus(C, &W);
    SendDone(C, Cmd, MBIM_STATUS_SUCCESS, &W);
  } else {
    SendDone(C, Cmd, MBIM_STATUS_NO_DEVICE_SUPPORT, NULL);
  }
}

static void HandleCommand(MBIM_CORE *C, uint32_t Tid, const uint8_t *Payload,
                          size_t Len) {
  MBIM_CORE_COMMAND Cmd;
  const uint8_t *Uuid = Payload;
  uint32_t Cid = Rd32(Payload + 16);
  uint32_t Type = Rd32(Payload + 20);
  uint32_t InfoLen = Rd32(Payload + 24);
  const uint8_t *Info = Payload + MBIM_COMMAND_PAYLOAD_HEADER_SIZE;
  if ((size_t)InfoLen != Len - MBIM_COMMAND_PAYLOAD_HEADER_SIZE) {
    FunctionError(C, Tid, MBIM_ERROR_LENGTH_MISMATCH);
    return;
  }
  if (TidInUse(C, Tid)) {
    FunctionError(C, Tid, MBIM_ERROR_DUPLICATED_TID);
    return;
  }
  memset(&Cmd, 0, sizeof(Cmd));
  Cmd.TransactionId = Tid;
  Cmd.Cid = Cid;
  Cmd.CommandType = Type;
  Cmd.Service = ServiceByUuid(Uuid);
  if (Cmd.Service == MBIM_CORE_SERVICES) {
    SendDoneRaw(C, Tid, Uuid, Cid, MBIM_STATUS_NO_DEVICE_SUPPORT, NULL);
    return;
  }
  if (Type > MBIM_COMMAND_TYPE_SET) {
    SendDone(C, &Cmd, MBIM_STATUS_INVALID_PARAMETERS, NULL);
    return;
  }
  if (C->Routes && C->Routes->SwitchStep &&
      !(Cmd.Service == SVC_EXTENSIONS && Type == MBIM_COMMAND_TYPE_QUERY &&
        Cid >= MBIM_CID_MS_SYS_CAPS && Cid <= MBIM_CID_MS_SLOT_INFO_STATUS &&
        Cid != MBIM_CID_MS_DEVICE_CAPS_V2)) {
    SendDone(C, &Cmd, MBIM_STATUS_BUSY, NULL);
    return;
  }
  if (C->Routes && C->Routes->Uncertain &&
      (C->Routes->Executors == 1U || C->Routes->Available != SIM_COUNT) &&
      Cmd.Service == SVC_BASIC &&
      (Cid == MBIM_CID_CONNECT || Cid == MBIM_CID_PACKET_SERVICE) &&
      Type == MBIM_COMMAND_TYPE_SET) {
    SendDone(C, &Cmd, MBIM_STATUS_NOT_INITIALIZED, NULL);
    return;
  }
  if (Cmd.Service == SVC_BASIC) {
    HandleBasicConnect(C, &Cmd, Info, InfoLen);
  } else if (Cmd.Service == SVC_SMS) {
    HandleSms(C, &Cmd, Info, InfoLen);
  } else {
    HandleExtensions(C, &Cmd, Info, InfoLen);
  }
}

static void CloseFunction(MBIM_CORE *C) {
  uint32_t I;
  C->Opened = false;
  C->StandbyDataInterrupted = false;
  C->DesiredRadioOn = C->AcceptedRadioOn;
  if (C->Op.Routine == RtRadioSet) C->Op.Superseded = true;
  C->IdleHint = MBIM_NETWORK_IDLE_HINT_DISABLED;
  C->Jobs &= ~JOB_DEFERRED_REGISTRATION;
  if (C->Routes && DataOwner(C)) C->Routes->HostRequest = false;
  C->ReasmActive = false;
  /* Closing the host MBIM session must not orphan a local SMS request. */
  for (I = 0; I < C->PendingCount;) {
    if (C->Pending[I].AppTicket) ++I;
    else PendingRemove(C, I);
  }
  if (!C->Op.Command.AppTicket) C->Op.HasCommand = false;
  C->Op.WaitUntil = 0;
  C->OutUsed = 0;
  C->OutFragment = 0;
  for (I = 0; I < C->Config.MaxSessions; I++) {
    ReleaseContexts(C, &C->Sessions[I]);
    SessionDown(C, I, false);
  }
}

static void HandleCommandFragment(MBIM_CORE *C, const uint8_t *M,
                                  size_t Len) {
  uint32_t Tid = Rd32(M + 8);
  uint32_t Total;
  uint32_t Current;
  size_t Chunk;
  if (Len < MBIM_FRAGMENTED_HEADER_SIZE) {
    FunctionError(C, Tid, MBIM_ERROR_LENGTH_MISMATCH);
    return;
  }
  Total = Rd32(M + 12);
  Current = Rd32(M + 16);
  Chunk = Len - MBIM_FRAGMENTED_HEADER_SIZE;
  if (Total == 0 || Current >= Total) {
    FunctionError(C, Tid, MBIM_ERROR_FRAGMENT_OUT_OF_SEQUENCE);
    return;
  }
  if (Current == 0) {
    if (C->ReasmActive) {
      FunctionError(C, C->ReasmTid, MBIM_ERROR_FRAGMENT_OUT_OF_SEQUENCE);
      C->ReasmActive = false;
    }
    if (Chunk < MBIM_COMMAND_PAYLOAD_HEADER_SIZE) {
      FunctionError(C, Tid, MBIM_ERROR_LENGTH_MISMATCH);
      return;
    }
    if (Chunk > sizeof(C->Reasm)) {
      FunctionError(C, Tid, MBIM_ERROR_MAX_TRANSFER);
      return;
    }
    memcpy(C->Reasm, M + MBIM_FRAGMENTED_HEADER_SIZE, Chunk);
    C->ReasmLength = Chunk;
    C->ReasmTid = Tid;
    C->ReasmTotal = Total;
    C->ReasmNext = 1;
    C->ReasmActive = Total > 1U;
    C->ReasmDeadline = C->Now + MBIM_CORE_FRAGMENT_TIMEOUT_MS;
  } else {
    if (!C->ReasmActive || Tid != C->ReasmTid || Total != C->ReasmTotal ||
        Current != C->ReasmNext) {
      FunctionError(C, Tid, MBIM_ERROR_FRAGMENT_OUT_OF_SEQUENCE);
      if (C->ReasmActive && Tid == C->ReasmTid) {
        C->ReasmActive = false;
      }
      return;
    }
    if (Chunk > sizeof(C->Reasm) - C->ReasmLength) {
      C->ReasmActive = false;
      FunctionError(C, Tid, MBIM_ERROR_MAX_TRANSFER);
      return;
    }
    memcpy(C->Reasm + C->ReasmLength, M + MBIM_FRAGMENTED_HEADER_SIZE, Chunk);
    C->ReasmLength += Chunk;
    C->ReasmNext++;
    C->ReasmDeadline = C->Now + MBIM_CORE_FRAGMENT_TIMEOUT_MS;
    if (C->ReasmNext < C->ReasmTotal) {
      return;
    }
    C->ReasmActive = false;
  }
  HandleCommand(C, Tid, C->Reasm, C->ReasmLength);
}

/* ------------------------------------------------------------------ */
/* Public interface                                                    */
/* ------------------------------------------------------------------ */

/* What the modem says about the network and has not said yet. */
static void ForgetNetwork(MBIM_CORE *C) {
  memset(C->Reg, 0, sizeof(C->Reg));
  C->Reg[REG_CS].Stat = REG_UNKNOWN;
  C->Reg[REG_PS].Stat = REG_UNKNOWN;
  C->AttachState = ATTACH_UNKNOWN;
  C->CopsMode = VALUE_UNKNOWN;
  C->ProviderId[0] = '\0';
  C->ProviderName[0] = '\0';
  C->Rssi = VALUE_UNKNOWN;
  C->ErrorRate = VALUE_UNKNOWN;
  C->SwRadioOn = false;
}

void MbimCoreInitialize(MBIM_CORE *Core, const MBIM_CORE_CONFIG *Config,
                        const MBIM_CORE_IO *Io) {
  AT_ENGINE_IO AtIo;
  size_t I;
  memset(Core, 0, sizeof(*Core));
  if (Config != NULL) {
    Core->Config = *Config;
  }
  if (Io != NULL) {
    Core->Io = *Io;
  }
  if (Core->Config.MaxControlTransfer == 0 ||
      Core->Config.MaxControlTransfer > MBIM_CORE_MAX_CONTROL_TRANSFER) {
    Core->Config.MaxControlTransfer = MBIM_CORE_MAX_CONTROL_TRANSFER;
  }
  if (Core->Config.MaxControlTransfer < MBIM_CORE_MIN_CONTROL_TRANSFER) {
    Core->Config.MaxControlTransfer = MBIM_CORE_MIN_CONTROL_TRANSFER;
  }
  if (Core->Config.MaxSessions == 0) {
    Core->Config.MaxSessions = 1;
  }
  if (Core->Config.MaxSessions > MBIM_CORE_MAX_SESSIONS) {
    Core->Config.MaxSessions = MBIM_CORE_MAX_SESSIONS;
  }
  Core->Mct = Core->Config.MaxControlTransfer;
  Core->SubscribeAll = true;
  Core->DesiredRadioOn = Core->AcceptedRadioOn = !Core->Config.RadioOff;
  Core->SignalInterval = SIGNAL_INTERVAL_DEFAULT;
  Core->RssiThreshold = RSSI_THRESHOLD_DEFAULT;
  Core->ErrorRateThreshold = MBIM_SIGNAL_THRESHOLD_DISABLED;
  Core->IndicatedRssi = MBIM_RSSI_UNKNOWN;
  Core->IndicatedErrorRate = MBIM_ERROR_RATE_UNKNOWN;
  Core->IndicatedRegisterState = MBIM_REGISTER_STATE_UNKNOWN;
  Core->IndicatedPacketState = MBIM_PACKET_SERVICE_STATE_UNKNOWN;
  ForgetNetwork(Core);
  ClearSimCache(Core);
  for (I = 0; I < MBIM_CORE_MAX_SESSIONS; I++) {
    Core->Sessions[I].State = MBIM_ACTIVATION_STATE_DEACTIVATED;
    Core->Sessions[I].InterfaceId = INTERFACE_NONE;
    memcpy(Core->Sessions[I].Access.ContextType, mContextNone, 16);
  }
  memset(&AtIo, 0, sizeof(AtIo));
  AtIo.Context = Core;
  AtIo.Write = CoreAtWrite;
  AtIo.Line = CoreAtLine;
  AtIo.Complete = CoreAtComplete;
  AtIo.Urc = CoreAtUrc;
  /* AtWrite takes the driver context, not the core. */
  AtEngineInitialize(&Core->At, &AtIo);
  memset(&AtIo, 0, sizeof(AtIo));
  AtIo.Context = Core;
  AtIo.Urc = CoreAtUrc;
  AtEngineInitialize(&Core->Notifications, &AtIo);
}

MBIM_CORE_RESULT MbimCoreSubmitFragment(MBIM_CORE *Core, const void *Data,
                                        size_t Length, uint64_t NowMs) {
  const uint8_t *M = Data;
  uint32_t Type;
  uint32_t MessageLength;
  uint32_t Tid;
  Core->Now = NowMs;
  if (M == NULL || Length < MBIM_MESSAGE_HEADER_SIZE) {
    FunctionError(Core, 0, MBIM_ERROR_LENGTH_MISMATCH);
    Pump(Core);
    return MbimCoreInvalid;
  }
  Type = Rd32(M);
  MessageLength = Rd32(M + 4);
  Tid = Rd32(M + 8);
  if ((size_t)MessageLength != Length) {
    FunctionError(Core, Tid, MBIM_ERROR_LENGTH_MISMATCH);
  } else if (Length > Core->Config.MaxControlTransfer) {
    FunctionError(Core, Tid, MBIM_ERROR_MAX_TRANSFER);
  } else if (Type == MBIM_OPEN_MSG) {
    uint32_t Mct;
    if (Length < MBIM_OPEN_MSG_SIZE) {
      FunctionError(Core, Tid, MBIM_ERROR_LENGTH_MISMATCH);
    } else {
      Mct = Rd32(M + 12);
      if (Core->Opened) {
        CloseFunction(Core);
      }
      Core->OutUsed = 0;
      Core->OutFragment = 0;
      if (Mct < MBIM_CORE_MIN_CONTROL_TRANSFER) {
        SendStatusMessage(Core, MBIM_OPEN_DONE, Tid,
                          MBIM_STATUS_INVALID_PARAMETERS);
      } else {
        Core->Mct = Mct < Core->Config.MaxControlTransfer
                        ? Mct
                        : Core->Config.MaxControlTransfer;
        /* The previous client's indications cannot satisfy a new OPEN. */
        ResetIndicated(Core);
        Core->Opened = true;
        Core->SubscribeAll = true;
        memset(Core->SubscribeServiceAll, 0, sizeof(Core->SubscribeServiceAll));
        memset(Core->SubscribeMask, 0, sizeof(Core->SubscribeMask));
        SendStatusMessage(Core, MBIM_OPEN_DONE, Tid, MBIM_STATUS_SUCCESS);
        if (AtReady(Core) && Core->DesiredRadioOn && Core->SwRadioOn &&
            Core->ReadyState == MBIM_SUBSCRIBER_READY_FAILURE && Core->Op.Routine != RtSubscriber)
          RecoverSubscriber(Core);
      }
    }
  } else if (!Core->Opened) {
    FunctionError(Core, Tid, MBIM_ERROR_NOT_OPENED);
  } else if (Type == MBIM_CLOSE_MSG) {
    CloseFunction(Core);
    SendStatusMessage(Core, MBIM_CLOSE_DONE, Tid, MBIM_STATUS_SUCCESS);
  } else if (Type == MBIM_COMMAND_MSG) {
    HandleCommandFragment(Core, M, Length);
  } else if (Type == MBIM_HOST_ERROR_MSG) {
    if (Core->ReasmActive && Core->ReasmTid == Tid) {
      Core->ReasmActive = false;
    }
  } else {
    FunctionError(Core, Tid, MBIM_ERROR_UNKNOWN);
  }
  Pump(Core);
  return MbimCoreOk;
}

MBIM_CORE_RESULT MbimCoreFetchResponse(MBIM_CORE *Core, void *Buffer,
                                       size_t Capacity, size_t *Length,
                                       bool *More) {
  uint8_t *Out = Buffer;
  const uint8_t *Msg;
  size_t MsgLen;
  size_t Fragment;
  uint32_t Type;
  bool Finished;
  if (Core == NULL || Length == NULL || More == NULL) {
    return MbimCoreInvalid;
  }
  *Length = 0;
  *More = Core->OutUsed != 0;
  if (Core->OutUsed == 0) {
    return MbimCoreEmpty;
  }
  if (Out == NULL) {
    return MbimCoreInvalid;
  }
  MsgLen = Rd32(Core->Out);
  Msg = Core->Out + 4;
  Type = Rd32(Msg);
  Fragment = Capacity < Core->Mct ? Capacity : Core->Mct;
  if (Type == MBIM_COMMAND_DONE || Type == MBIM_INDICATE_STATUS_MSG) {
    size_t PayloadLen = MsgLen - MBIM_FRAGMENTED_HEADER_SIZE;
    size_t ChunkCap;
    size_t Total;
    size_t Offset;
    size_t Chunk;
    if (Fragment <= MBIM_FRAGMENTED_HEADER_SIZE) {
      return MbimCoreBufferTooSmall;
    }
    if (Core->OutFragment == 0) {
      Core->OutChunkBytes = (uint32_t)(Fragment - MBIM_FRAGMENTED_HEADER_SIZE);
    }
    ChunkCap = Core->OutChunkBytes;
    Total = (PayloadLen + ChunkCap - 1U) / ChunkCap;
    if (Total == 0) {
      Total = 1;
    }
    Offset = (size_t)Core->OutFragment * ChunkCap;
    Chunk = PayloadLen - Offset < ChunkCap ? PayloadLen - Offset : ChunkCap;
    if (Chunk > Fragment - MBIM_FRAGMENTED_HEADER_SIZE) {
      return MbimCoreBufferTooSmall;
    }
    Wr32(Out, Type);
    Wr32(Out + 4, (uint32_t)(MBIM_FRAGMENTED_HEADER_SIZE + Chunk));
    memcpy(Out + 8, Msg + 8, 4);
    Wr32(Out + 12, (uint32_t)Total);
    Wr32(Out + 16, Core->OutFragment);
    memcpy(Out + MBIM_FRAGMENTED_HEADER_SIZE,
           Msg + MBIM_FRAGMENTED_HEADER_SIZE + Offset, Chunk);
    *Length = MBIM_FRAGMENTED_HEADER_SIZE + Chunk;
    Core->OutFragment++;
    Finished = Core->OutFragment >= Total;
  } else {
    if (Fragment < MsgLen) {
      return MbimCoreBufferTooSmall;
    }
    memcpy(Out, Msg, MsgLen);
    *Length = MsgLen;
    Finished = true;
  }
  if (Finished) {
    size_t Used = MsgLen + 4U;
    memmove(Core->Out, Core->Out + Used, Core->OutUsed - Used);
    Core->OutUsed -= Used;
    Core->OutFragment = 0;
    RetrySubscriberNotice(Core);
    RetryNetworkIndications(Core);
  }
  *More = Core->OutUsed != 0;
  return MbimCoreOk;
}

void MbimCorePhoneStatus(const MBIM_CORE *Core, MDM_PHONE_STATUS *Status) {
  *Status = Core->Phone;
}

bool MbimCorePhoneRequest(MBIM_CORE *Core, const MDM_PHONE_REQUEST *Request,
                          uint64_t NowMs) {
  size_t N;
  if (!Core || !Request || Request->Version != MDM_PHONE_VERSION ||
      Request->Sequence != Core->Phone.Sequence || Core->Phone.Pending ||
      !PhoneAllowed(Core, Request->Action)) {
    return false;
  }
  N = StrLen(Request->Number, sizeof(Request->Number));
  if (Request->Action == MDM_PHONE_ACTION_DIAL) {
    if (!PhoneNumberValid(Request->Number, N)) {
      return false;
    }
    StrSet(Core->QueuedDial, sizeof(Core->QueuedDial), Request->Number, N);
  } else if (N != 0) {
    return false;
  }
  Core->Now = NowMs;
  Core->Phone.Pending = Request->Action;
  Core->Phone.Result = AtResultOk;
  PhoneChanged(Core);
  Core->QueuedSequence = Core->Phone.Sequence;
  Core->PhoneQueueUntil = NowMs + PHONE_QUEUE_MS;
  Pump(Core);
  return true;
}

void MbimCoreAtReceive(MBIM_CORE *Core, const void *Data, size_t Length,
                       uint64_t NowMs) {
  Core->Now = NowMs;
  AtEngineFeed(&Core->At, Data, Length, NowMs);
  Pump(Core);
}

void MbimLineDisplayPower(MBIM_CORE *C, bool On) {
  if (On) {
    if (C->Standby & MbimStandbyDisplayOff) {
      C->Standby &= ~MbimStandbyDisplayOff;
      SignalEvaluate(C);
    }
    if (C->DesiredRadioOn && C->ReadyState == MBIM_SUBSCRIBER_READY_INITIALIZED) {
      if (C->Standby & MbimStandbySessionEnded)
        SetRecovery(C, RecoveryRadio);
      C->Jobs |= JOB_RADIO_RESUME;
    }
    /* A screen wake can supply one new opportunity after retry exhaustion.
       Do not change the radio mask or touch an absent or locked SIM. */
    if (C->DesiredRadioOn && C->SwRadioOn && !C->SimAbsent &&
        C->ReadyState == MBIM_SUBSCRIBER_READY_FAILURE && AtReady(C) &&
        C->Op.Routine != RtSubscriber)
      RecoverSubscriber(C);
  } else {
    if (!(C->Standby & MbimStandbyDisplayOff)) {
      C->StandbyDataInterrupted = false;
      C->Standby = MbimStandbyDisplayOff;
      if (C->SwRadioOn && Registered(C))
        C->Standby |= MbimStandbyRegisteredAtEntry;
      for (uint32_t I = 0; I < C->Config.MaxSessions; ++I)
        if (C->Sessions[I].State == MBIM_ACTIVATION_STATE_ACTIVATED)
          C->Standby |= MbimStandbyDataAtEntry;
      SignalEvaluate(C);
    }
    if (!RecoveryAllowedWhileIdle(C)) {
      C->RecoveryAt = 0;
      C->Jobs &= ~JOB_RADIO_RESUME;
      if (C->Op.Routine == RtRadioResume) C->Op.Superseded = true;
    }
  }
}

void MbimLineSetTransport(MBIM_CORE *C, bool Online, uint64_t Now) {
  C->Now = Now;
  if (C->TransportDown == !Online) return;
  C->TransportDown = !Online;
  if (Online) {
    if (C->InitDone) C->Jobs |= JOB_SUBSCRIBER;
    else C->InitAt = Now;
    return;
  }

  /* The old transactions cannot complete across a command pipe reset. */
  C->DesiredRadioOn = C->AcceptedRadioOn;
  ++C->SimGeneration;
  ClearSimCache(C);
  C->SimAbsent = false;
  C->Cpin = CpinUnknown;
  C->Jobs = 0;
  ClearSubscriberNetwork(C);
  IndicateSubscriber(C);
  IndicateNetworkChanges(C);

  bool UnlockApn = C->Op.AccessLocked ||
      (C->Op.Routine == RtTask && C->Op.AtId == MbimAtAccessLock);
  for (uint32_t I = 0; I < C->TaskCount; ++I)
    if (C->Tasks[I].AtId == MbimAtAccessLock) UnlockApn = true;
  C->TaskCount = 0;
  if (UnlockApn) TaskPush(C, MbimAtAccessLock, 0, 0);
  if (C->Op.HasCommand) AnswerNotReady(C, &C->Op.Command);
  OpDone(C);
  AtEngineReset(&C->At);
  AtEngineReset(&C->Notifications);
  Pump(C);
}

void MbimCoreSetModemState(MBIM_CORE *Core, MBIM_CORE_MODEM_STATE State,
                           uint64_t NowMs) {
  Core->Now = NowMs;
  if (State == MbimModemReady && Core->ModemState != MbimModemReady) {
    Core->ModemState = MbimModemReady;
    Core->InitPending = true;
    Core->InitStartedAt = NowMs;
    Core->InitAt = (Core->ModemReadyUrc || (Core->Routes && Core->Routes->Available))
                       ? 0 : NowMs + MBIM_CORE_MODEM_READY_WAIT_MS;
  } else if ((uint32_t)State != Core->ModemState) {
    Core->ModemState = (uint32_t)State;
    if (State == MbimModemBooting) {
      Core->Stats.LastInitAtId = MbimAtNone;
      Core->Stats.InitFlags = 0;
      Core->Stats.InitElapsedMs = 0;
      Core->Stats.SubscriberElapsedMs = 0;
      Core->Stats.RegistrationElapsedMs = 0;
    }
    Core->InitPending = false;
    Core->InitDone = false;
    Core->DataSetupPending = false;
    Core->DesiredRadioOn = Core->AcceptedRadioOn;
    Core->UseClcc = false;
    Core->ModemReadyUrc = false;
    Core->TransportDown = false;
    AtEngineReset(&Core->At);
    AtEngineReset(&Core->Notifications);
    Core->Jobs = 0;
    Core->TaskCount = 0;
    Core->Cpin = CpinUnknown;
    Core->SimAbsent = false;
    ClearSimCache(Core);
    ForgetNetwork(Core);
    AllSessionsDown(Core);
    Core->ReadyState = ReadyStateNow(Core);
    if (Core->ReadyState != Core->IndicatedReadyState)
      ReportSubscriber(Core, NULL, Core->ReadyState);
    IndicateNetworkChanges(Core);
  }
  Pump(Core);
}

void MbimCoreTick(MBIM_CORE *Core, uint64_t NowMs) {
  Core->Now = NowMs;
  if (Core->FlashUntil && Core->FlashUntil <= NowMs) {
    Core->FlashUntil = 0;
    memset(&Core->Flash, 0, sizeof(Core->Flash));
  }
  if (Core->Inbox.Expire && Core->Inbox.Expire <= NowMs) {
    uint32_t ticket = Core->Inbox.Ticket;
    memset(&Core->Inbox, 0, sizeof(Core->Inbox));
    Core->Inbox.Ticket = ticket;
  }
  if (Core->ReasmActive && NowMs >= Core->ReasmDeadline) {
    Core->ReasmActive = false;
    FunctionError(Core, Core->ReasmTid, MBIM_ERROR_TIMEOUT_FRAGMENT);
  }
  if (Core->RecoveryAt && NowMs >= Core->RecoveryAt) {
    Core->RecoveryAt = 0;
    if (Core->DesiredRadioOn && Core->AcceptedRadioOn && AtReady(Core) &&
        Core->ReadyState == MBIM_SUBSCRIBER_READY_INITIALIZED &&
        RecoveryAllowedWhileIdle(Core)) {
      if (Core->Stats.RecoveryPhase == RecoveryRadio) Core->Jobs |= JOB_RADIO_RESUME;
      if (Core->Stats.RecoveryPhase == RecoveryPacket) Core->Jobs |= JOB_INITIAL_REGISTRATION;
    }
  }
  if (Core->SubscriberAt != 0 && NowMs >= Core->SubscriberAt) {
    Core->SubscriberAt = 0;
    Core->Jobs |= JOB_SUBSCRIBER;
  }
  if (Core->SignalAt != 0 && NowMs >= Core->SignalAt) {
    SignalEvaluate(Core);
  }
  Pump(Core);
}

/* Mirror the conditions that can make progress in Tick and Pump
 * without waiting for another incoming CCIF message. InitPending
 * stays set throughout initialization. An active operation owns its own
 * deadline, so an old InitAt cannot make the caller spin. */
uint64_t MbimCoreNextDeadline(const MBIM_CORE *Core) {
  uint64_t Next = AtEngineNextDeadline(&Core->At);
  if (Core->FlashUntil && Core->FlashUntil < Next) Next = Core->FlashUntil;
  if (Core->Inbox.Expire && Core->Inbox.Expire < Next) Next = Core->Inbox.Expire;
  if (Core->PhoneQueueUntil && Core->PhoneQueueUntil < Next)
    Next = Core->PhoneQueueUntil;
  if (Core->CallCheckAt && Core->CallCheckAt < Next)
    Next = Core->CallCheckAt;
  if (Core->ReasmActive && Core->ReasmDeadline < Next)
    Next = Core->ReasmDeadline;
  if (Core->RecoveryAt && Core->RecoveryAt < Next) Next = Core->RecoveryAt;
  if (Core->SubscriberAt && Core->SubscriberAt < Next)
    Next = Core->SubscriberAt;
  if (Core->SignalAt && Core->SignalAt < Next)
    Next = Core->SignalAt;
  const uint32_t Switch = Core->Routes ? Core->Routes->SwitchStep : 0U;
  if (Switch && Core->Routes->SwitchDue < Next) Next = Core->Routes->SwitchDue;
  for (uint32_t I = 0; I < Core->PendingCount; ++I) {
    const MBIM_CORE_COMMAND *Cmd = &Core->Pending[I];
    const bool Deferred = IsDeferredActivation(Cmd);
    if ((Cmd->Routine == RtDeviceCaps || Deferred) && Cmd->DueMs < Next)
      Next = Cmd->DueMs;
    if (Core->Op.Routine == RtNone && PendingRunnable(Core, Cmd))
      return 0;
  }
  if (Core->Op.Routine == RtNone) {
    if (Switch) {
      if (Switch == SwitchWaitIdle && Core->TaskCount && AtReady(Core))
        return 0;
      return Next <= Core->Now ? 0 : Next;
    }
    if (Core->ModemState == MbimModemReady && Core->InitPending && !Core->TransportDown &&
        Core->InitAt < Next)
      Next = Core->InitAt;
    const uint32_t Jobs = RunnableJobs(Core);
    if (AtReady(Core) &&
        (Core->TaskCount || (Jobs & ~(JOB_CALL_QUERY | JOB_IMS_QUERY | JOB_RADIO_RESUME)) ||
         (!Core->At.Draining && (Core->PhoneQueueUntil || Jobs))))
      return 0;
  } else if (!Core->Op.InFlight) {
    if (OperationCanRun(Core)) return 0;
    if (Core->Op.WaitUntil < Next) Next = Core->Op.WaitUntil;
  }
  return Next <= Core->Now ? 0 : Next;
}

void MbimCoreGetSnapshot(const MBIM_CORE *Core, MBIM_CORE_SNAPSHOT *Snapshot) {
  uint32_t State;
  uint32_t Class;
  uint32_t I;
  *Snapshot = Core->Stats;
  Snapshot->EarlyOk = Core->At.Stats.EarlyOk;
  Snapshot->Realigned = Core->At.Stats.Realigned;
  Snapshot->HostImsBlockEnabled = Core->Config.BlockHostIms;
  if (!Core->Routes) {
    Snapshot->Standby[0] = Core->Standby;
  } else {
    MBIM_ROUTES *R = Core->Routes;
    Snapshot->SlotCount = R->Available;
    Snapshot->DataSlot = R->DataSlot;
    Snapshot->SwitchError = R->SwitchError;
    Snapshot->HostImsBlocks = 0;
    for (unsigned N = 0; N < SIM_COUNT; ++N)
      Snapshot->Standby[N] = R->Lines[N]->Standby;
    for (unsigned N = 0; N < R->Available; ++N) {
      Snapshot->SimState[N] = LineState(R->Lines[N]);
      Snapshot->Registered[N] = R->Lines[N]->SwRadioOn && Registered(R->Lines[N]);
      Snapshot->HostImsBlocks += R->Lines[N]->Stats.HostImsBlocks;
    }
  }
  RegistrationNow(Core, &State, &Class);
  Snapshot->ModemState = Core->ModemState;
  Snapshot->InitDone = Core->InitDone ? 1U : 0U;
  Snapshot->ReadyState = Core->ReadyState;
  Snapshot->RegisterState = State;
  Snapshot->PacketState = PacketStateNow(Core);
  Snapshot->RadioOn = Core->SwRadioOn ? 1U : 0U;
  Snapshot->RadioWanted =
      (Core->AcceptedRadioOn ||
       (Core->Routes && Core->Routes->Executors == SIM_COUNT &&
        Core->Routes->Lines[1U - Core->Slot]->AcceptedRadioOn)) ? 1U : 0U;
  Snapshot->RejectCause = RejectCauseNow(Core);
  Snapshot->SessionsUp = 0;
  for (I = 0; I < Core->Config.MaxSessions; I++) {
    if (Core->Sessions[I].State == MBIM_ACTIVATION_STATE_ACTIVATED) {
      Snapshot->SessionsUp |= 1U << I;
    }
  }
}
