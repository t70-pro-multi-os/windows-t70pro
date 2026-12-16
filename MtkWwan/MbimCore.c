/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * MBIM 1.0 function emulation over the modem AT port. See MbimCore.h.
 *
 * One operation runs at a time. An operation is a step machine that issues
 * at most one AT command per step. AtEngine callbacks only record lines and
 * results; Pump() advances the machine afterwards, so nothing recurses and
 * no callback re-enters the engine.
 *
 * Dialects. The 3GPP table uses TS 27.007/27.005 commands. The MediaTek
 * table follows the commands the stock MediaTek RIL sends to this modem
 * generation: radio through +EFUN, registration through +EREG/+EGREG,
 * signal through +ECSQ, PDN control through +EAPNSET/+EAPNACT/+EPDN, inline
 * PDU for +CMGS, and initialization after the "+EIND: 128" ready URC. The
 * argument order of +EAPNSET, +EAPNACT and +EPDN, the meaning of
 * +EBOOT=1, the +EGREG access-technology bitmask and the +ECSQ field layout
 * are not confirmed; they are kept in the tables (and RegActIsMtkBitmask)
 * so they can be corrected without touching the step machines.
 *
 * SMS stays on the store-and-index model MBIM expects (+CNMI=2,1 with
 * +CMTI and +CMGR) instead of direct delivery with +CNMA acknowledgements.
 */
#include "MbimCore.h"

#include <string.h>

#include "MbimProtocol.h"

#define SVC_BASIC 0U
#define SVC_SMS 1U
#define SVC_UNKNOWN 0xFFFFFFFFU

#define JOB_SUBSCRIBER 0x01U
#define JOB_SMS_CONFIG 0x02U
#define JOB_REGISTRATION 0x04U
#define JOB_SIGNAL 0x08U
#define JOB_SMS_NEW 0x10U
#define JOB_DEACTIVATE_ALL 0x20U

#define REG_CS 0U
#define REG_PS 1U
#define REG_EPS 2U
#define REG_UNKNOWN 0xFFU
#define ATTACH_UNKNOWN 0xFFU
#define AT_INDEX_NONE 0xFFFFFFFFU
#define VALUE_UNKNOWN 0xFFFFFFFFU

enum {
  RtNone = 0,
  RtInit,
  RtExternal,
  RtDeviceCaps,
  RtSubscriber,
  RtRadioQuery,
  RtRadioSet,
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
  RtSmsConfigQuery,
  RtSmsConfigSet,
  RtSmsRead,
  RtSmsSend,
  RtSmsDelete,
  RtSmsStoreStatus,
  RtSmsNew,
  RtDeactivateAll
};

/* Shared step numbers. */
#define STEP_PIN_TAIL 100U
#define STEP_REG_TAIL 200U
#define STEP_PACKET_TAIL 300U
#define STEP_SMS_CONFIG_TAIL 400U

enum {
  CpinUnknown = 0,
  CpinReady,
  CpinNotInserted,
  CpinFailure,
  CpinBusy,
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

static const uint8_t mUuidBasic[16] = MBIM_UUID_BASIC_CONNECT_BYTES;
static const uint8_t mUuidSms[16] = MBIM_UUID_SMS_BYTES;
static const uint8_t mUuidInternet[16] = MBIM_CONTEXT_TYPE_INTERNET_BYTES;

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

static const MBIM_AT_ENTRY mDialect3gpp[MbimAtCount] = {
    [MbimAtSync] = {"AT", NULL, 3000},
    [MbimAtResetProfile] = {NULL, NULL, 0},
    [MbimAtEchoOff] = {"ATE0", NULL, 3000},
    [MbimAtErrorNumeric] = {"AT+CMEE=1", NULL, 3000},
    [MbimAtEventIndicators] = {NULL, NULL, 0},
    [MbimAtTimeZoneReport] = {NULL, NULL, 0},
    [MbimAtCregEnable] = {"AT+CREG=2", NULL, 3000},
    [MbimAtCgregEnable] = {"AT+CGREG=2", NULL, 3000},
    [MbimAtCeregEnable] = {"AT+CEREG=2", NULL, 3000},
    [MbimAtEventReport] = {"AT+CGEREP=2,1", NULL, 3000},
    [MbimAtSimEvents] = {NULL, NULL, 0},
    [MbimAtSignalReport] = {NULL, NULL, 0},
    [MbimAtDataAllow] = {NULL, NULL, 0},
    [MbimAtSmsPduMode] = {"AT+CMGF=0", NULL, 3000},
    [MbimAtSmsStorageSelect] = {NULL, NULL, 0},
    [MbimAtSmsIndications] = {"AT+CNMI=2,1,0,0,0", NULL, 3000},
    [MbimAtBootDone] = {NULL, NULL, 0},
    [MbimAtImei] = {"AT+CGSN", "+CGSN", 5000},
    [MbimAtFirmware] = {"AT+CGMR", "+CGMR", 5000},
    [MbimAtModemVersion] = {NULL, NULL, 0},
    [MbimAtModel] = {"AT+CGMM", "+CGMM", 5000},
    [MbimAtRadioQuery] = {"AT+CFUN?", "+CFUN", 5000},
    [MbimAtRadioOn] = {"AT+CFUN=1", NULL, 30000},
    [MbimAtRadioOff] = {"AT+CFUN=4", NULL, 30000},
    [MbimAtPinQuery] = {"AT+CPIN?", "+CPIN", 5000},
    [MbimAtPinEnter] = {"AT+CPIN=%1q", NULL, 20000},
    [MbimAtPinEnterPuk] = {"AT+CPIN=%1q,%2q", NULL, 20000},
    [MbimAtPinRetriesMtk] = {"AT+EPINC?", "+EPINC", 5000},
    [MbimAtPinRetries] = {"AT+CPINR", "+CPINR", 5000},
    [MbimAtFacilityLock] = {"AT+CLCK=%1q,%2u,%3q", "+CLCK", 20000},
    [MbimAtFacilityQuery] = {"AT+CLCK=%1q,2", "+CLCK", 5000},
    [MbimAtPinChange] = {"AT+CPWD=%1q,%2q,%3q", NULL, 20000},
    [MbimAtImsi] = {"AT+CIMI", "+CIMI", 5000},
    [MbimAtIccidMtk] = {"AT+ICCID?", "+ICCID", 5000},
    [MbimAtIccid] = {"AT+CCID", "+CCID", 5000},
    [MbimAtIccidSim] = {"AT+CRSM=176,12258,0,0,10", "+CRSM", 5000},
    [MbimAtOwnNumbers] = {"AT+CNUM", "+CNUM", 5000},
    [MbimAtSimAd] = {"AT+CRSM=176,28589,0,0,4", "+CRSM", 5000},
    [MbimAtSimSpn] = {"AT+CRSM=176,28486,0,0,17", "+CRSM", 5000},
    [MbimAtCregQuery] = {"AT+CREG?", "+CREG", 5000},
    [MbimAtCgregQuery] = {"AT+CGREG?", "+CGREG", 5000},
    [MbimAtCeregQuery] = {"AT+CEREG?", "+CEREG", 5000},
    [MbimAtCopsNumeric] = {"AT+COPS=3,2", NULL, 5000},
    [MbimAtCopsLong] = {"AT+COPS=3,0", NULL, 5000},
    [MbimAtCopsQuery] = {"AT+COPS?", "+COPS", 10000},
    [MbimAtCopsAuto] = {"AT+COPS=0", NULL, 180000},
    [MbimAtCopsManual] = {"AT+COPS=1,2,%1q", NULL, 180000},
    [MbimAtCopsScan] = {"AT+COPS=?", "+COPS", 180000},
    [MbimAtAttachQuery] = {"AT+CGATT?", "+CGATT", 5000},
    [MbimAtAttachSet] = {"AT+CGATT=%1u", NULL, 60000},
    [MbimAtSignal] = {"AT+CSQ", "+CSQ", 5000},
    [MbimAtSignalExtended] = {"AT+CESQ", "+CESQ", 5000},
    [MbimAtContextDefine] = {"AT+CGDCONT=%1u,%2q,%3q", NULL, 5000},
    [MbimAtContextAuth] = {"AT+CGAUTH=%1u,%4u,%5q,%6q", NULL, 5000},
    [MbimAtContextAuthNone] = {"AT+CGAUTH=%1u,0", NULL, 5000},
    [MbimAtContextActivate] = {"AT+CGACT=1,%1u", NULL, 150000},
    [MbimAtContextDeactivate] = {"AT+CGACT=0,%1u", NULL, 60000},
    [MbimAtDataBind] = {NULL, NULL, 0},
    [MbimAtContextReadDynamic] = {"AT+CGCONTRDP=%1u", "+CGCONTRDP", 10000},
    [MbimAtContextMtu] = {NULL, NULL, 0},
    [MbimAtContextAddress] = {"AT+CGPADDR=%1u", "+CGPADDR", 5000},
    [MbimAtSmscQuery] = {"AT+CSCA?", "+CSCA", 5000},
    [MbimAtSmscSet] = {"AT+CSCA=%1q,%2u", NULL, 5000},
    [MbimAtSmsStorage] = {"AT+CPMS?", "+CPMS", 5000},
    [MbimAtSmsList] = {"AT+CMGL=%1u", "+CMGL", 30000},
    [MbimAtSmsReadIndex] = {"AT+CMGR=%1u", "+CMGR", 10000},
    [MbimAtSmsSend] = {"AT+CMGS=%1u", "+CMGS", 60000},
    [MbimAtSmsDeleteIndex] = {"AT+CMGD=%1u", NULL, 10000},
    [MbimAtSmsDeleteFlag] = {"AT+CMGD=1,%1u", NULL, 30000},
};

typedef struct {
  uint32_t Id;
  MBIM_AT_ENTRY Entry;
} AT_OVERRIDE;

/* MediaTek RIL dialect; 3GPP entries not listed here stay as fallbacks. */
static const AT_OVERRIDE mDialectMtk[] = {
    {MbimAtResetProfile, {"ATZ", NULL, 3000}},
    {MbimAtEventIndicators, {"AT+CMER=1,0,0,2,0", NULL, 3000}},
    {MbimAtTimeZoneReport, {"AT+CTZR=3", NULL, 3000}},
    {MbimAtCregEnable, {"AT+EREG=3", NULL, 3000}},
    {MbimAtCgregEnable, {"AT+EGREG=3", NULL, 3000}},
    {MbimAtCeregEnable, {NULL, NULL, 0}},
    {MbimAtSimEvents, {"AT+ESIMS=1", NULL, 3000}},
    {MbimAtSignalReport, {"AT+ECSQ=1", NULL, 3000}},
    {MbimAtDataAllow, {"AT+EDALLOW=1", NULL, 5000}},
    {MbimAtSmsStorageSelect, {"AT+CPMS=\"SM\",\"SM\",\"SM\"", "+CPMS", 5000}},
    {MbimAtBootDone, {"AT+EBOOT=1", NULL, 5000}},
    {MbimAtModemVersion, {"AT+EMDVER?", "+EMDVER", 5000}},
    {MbimAtRadioOn, {"AT+EFUN=1", NULL, 30000}},
    {MbimAtRadioOff, {"AT+EFUN=0", NULL, 30000}},
    {MbimAtCregQuery, {"AT+EREG?", "+EREG", 5000}},
    {MbimAtCgregQuery, {"AT+EGREG?", "+EGREG", 5000}},
    {MbimAtCeregQuery, {NULL, NULL, 0}},
    {MbimAtSignalExtended, {NULL, NULL, 0}},
    {MbimAtContextDefine, {"AT+EAPNSET=%3q,%8u,%2q", NULL, 5000}},
    {MbimAtContextAuthNone, {NULL, NULL, 0}},
    {MbimAtContextActivate, {"AT+EAPNACT=1,%3q,%7q,%1u", "+EAPNACT", 150000}},
    {MbimAtContextDeactivate, {"AT+EAPNACT=0,%1u,0", "+EAPNACT", 60000}},
    {MbimAtContextReadDynamic, {"AT+EPDN=%1u,\"addr\"", "+EPDN", 10000}},
    {MbimAtContextMtu, {"AT+EPDN=%1u,\"mtu\"", "+EPDN", 10000}},
    {MbimAtContextAddress, {"AT+CGCONTRDP=%1u", "+CGCONTRDP", 10000}},
    {MbimAtSmsSend, {"AT+CMGS=%1u,%2q", "+CMGS", 60000}},
};

static const uint32_t mInitSequence[] = {
    MbimAtResetProfile,   MbimAtEchoOff,        MbimAtErrorNumeric,
    MbimAtEventIndicators, MbimAtTimeZoneReport, MbimAtCregEnable,
    MbimAtCgregEnable,    MbimAtCeregEnable,    MbimAtEventReport,
    MbimAtSimEvents,      MbimAtSignalReport,   MbimAtDataAllow,
    MbimAtSmsPduMode,     MbimAtSmsStorageSelect, MbimAtSmsIndications,
    MbimAtBootDone};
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

static const uint8_t *ServiceUuid(uint32_t Service) {
  return Service == SVC_SMS ? mUuidSms : mUuidBasic;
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
  if (W->Overflow || N > W->Cap - W->Len) {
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
  while ((W->Len & 3U) != 0) {
    if (!MwRoom(W, 1)) {
      return;
    }
    W->Buf[W->Len++] = 0;
  }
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
  for (I = 0; I < N; I++) {
    if (!MwRoom(W, 2)) {
      return;
    }
    W->Buf[W->Len++] = (uint8_t)S[I];
    W->Buf[W->Len++] = 0;
  }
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

static bool AtFormat(char *Out, size_t Cap, const char *Format,
                     const AT_ARG *Args, size_t ArgCount) {
  size_t Len = StrLen(Format, AT_ENGINE_MAX_COMMAND);
  size_t O = 0;
  size_t Next = 0;
  size_t I;
  for (I = 0; I < Len; I++) {
    size_t Index;
    char Kind;
    if (Format[I] != '%') {
      if (!PutChar(Out, Cap, &O, Format[I])) {
        return false;
      }
      continue;
    }
    if (++I >= Len) {
      return false;
    }
    if (Format[I] == '%') {
      if (!PutChar(Out, Cap, &O, '%')) {
        return false;
      }
      continue;
    }
    if (Format[I] >= '1' && Format[I] <= '9') {
      Index = (size_t)(Format[I] - '1');
      if (++I >= Len) {
        return false;
      }
    } else {
      Index = Next++;
    }
    Kind = Format[I];
    if (Index >= ArgCount) {
      return false;
    }
    if (Kind == 'u') {
      char Digits[10];
      size_t N = 0;
      uint32_t V = Args[Index].U;
      do {
        Digits[N++] = (char)('0' + (V % 10U));
        V /= 10U;
      } while (V != 0 && N < sizeof(Digits));
      while (N != 0) {
        if (!PutChar(Out, Cap, &O, Digits[--N])) {
          return false;
        }
      }
    } else if (Kind == 'q') {
      const char *S = Args[Index].S;
      size_t SL = StrLen(S, AT_ENGINE_MAX_COMMAND);
      size_t K;
      if (!PutChar(Out, Cap, &O, '"')) {
        return false;
      }
      for (K = 0; K < SL; K++) {
        char C = S[K];
        if (C < 0x20 || C > 0x7E || C == '"' || C == '\\') {
          return false;
        }
        if (!PutChar(Out, Cap, &O, C)) {
          return false;
        }
      }
      if (!PutChar(Out, Cap, &O, '"')) {
        return false;
      }
    } else {
      return false;
    }
  }
  Out[O] = '\0';
  return true;
}

static bool FormatUsesArg(const char *Format, char Digit) {
  size_t Len = StrLen(Format, AT_ENGINE_MAX_COMMAND);
  size_t I;
  for (I = 0; I + 1U < Len; I++) {
    if (Format[I] == '%' && Format[I + 1U] == Digit) {
      return true;
    }
  }
  return false;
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

static bool ParseIpv6Text(const char *S, size_t N, uint8_t Out[16]) {
  uint16_t Groups[8];
  size_t Count = 0;
  size_t Gap = SIZE_MAX;
  size_t I = 0;
  size_t G;
  size_t Zeros;
  if (N >= 2U && S[0] == ':' && S[1] == ':') {
    Gap = 0;
    I = 2;
  }
  while (I < N) {
    uint32_t V = 0;
    size_t D = 0;
    int H;
    while (I < N && (H = HexValue(S[I])) >= 0) {
      V = (V << 4) | (uint32_t)H;
      if (++D > 4U) {
        return false;
      }
      I++;
    }
    if (D == 0 || Count >= 8U) {
      return false;
    }
    Groups[Count++] = (uint16_t)V;
    if (I == N) {
      break;
    }
    if (S[I] != ':' || ++I == N) {
      return false;
    }
    if (S[I] == ':') {
      if (Gap != SIZE_MAX) {
        return false;
      }
      Gap = Count;
      if (++I == N) {
        break;
      }
    }
  }
  if ((Gap == SIZE_MAX && Count != 8U) || (Gap != SIZE_MAX && Count > 7U)) {
    return false;
  }
  memset(Out, 0, 16);
  Zeros = 8U - Count;
  for (G = 0; G < Count; G++) {
    size_t Slot = (Gap != SIZE_MAX && G >= Gap) ? G + Zeros : G;
    Out[Slot * 2U] = (uint8_t)(Groups[G] >> 8);
    Out[Slot * 2U + 1U] = (uint8_t)Groups[G];
  }
  return true;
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

/*
 * One address field: "a.b.c.d", "a.b.c.d.m.m.m.m", 16 or 32 dotted bytes
 * for IPv6, or "addr mask" with colon IPv6 text (+CGPIAF style).
 * Returns 4, 6 or 0.
 */
static uint32_t ParseAddress(const char *S, size_t N, uint8_t Addr[16],
                             uint32_t *Prefix) {
  const char *Second = NULL;
  size_t FirstLen = N;
  size_t SecondLen = 0;
  uint8_t D[32];
  size_t Count;
  size_t I;
  for (I = 0; I < N; I++) {
    if (S[I] == ' ') {
      FirstLen = I;
      Second = S + I + 1;
      SecondLen = N - I - 1U;
      while (SecondLen != 0 && Second[0] == ' ') {
        Second++;
        SecondLen--;
      }
      break;
    }
  }
  if (FirstLen == 0) {
    return 0;
  }
  if (memchr(S, ':', FirstLen) != NULL) {
    uint8_t Mask[16];
    if (!ParseIpv6Text(S, FirstLen, Addr)) {
      return 0;
    }
    *Prefix = 64;
    if (SecondLen != 0 && ParseIpv6Text(Second, SecondLen, Mask) &&
        PrefixFromMask(Mask, 16) != 0) {
      *Prefix = PrefixFromMask(Mask, 16);
    }
    return 6;
  }
  if (!ParseDotted(S, FirstLen, D, &Count)) {
    return 0;
  }
  if (Count == 4U || Count == 8U) {
    memcpy(Addr, D, 4);
    *Prefix = 32;
    if (Count == 8U && PrefixFromMask(D + 4, 4) != 0) {
      *Prefix = PrefixFromMask(D + 4, 4);
    } else if (SecondLen != 0) {
      uint8_t M[32];
      size_t MC;
      if (ParseDotted(Second, SecondLen, M, &MC) && MC == 4U &&
          PrefixFromMask(M, 4) != 0) {
        *Prefix = PrefixFromMask(M, 4);
      }
    }
    return 4;
  }
  if (Count == 16U || Count == 32U) {
    memcpy(Addr, D, 16);
    *Prefix = 64;
    if (Count == 32U && PrefixFromMask(D + 16, 16) != 0) {
      *Prefix = PrefixFromMask(D + 16, 16);
    }
    return 6;
  }
  return 0;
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

static void IpSetGateway(MBIM_CORE_IP_INFO *Ip, uint32_t Family,
                         const uint8_t *Addr) {
  if (Family == 4 && !Ip->V4.HasGateway && !AllZero(Addr, 4)) {
    Ip->V4.HasGateway = true;
    memcpy(Ip->V4.Gateway, Addr, 4);
  } else if (Family == 6 && !Ip->V6.HasGateway && !AllZero(Addr, 16)) {
    Ip->V6.HasGateway = true;
    memcpy(Ip->V6.Gateway, Addr, 16);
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

static uint32_t CpinFromText(const char *S, size_t N) {
  size_t I;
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
  return CpinUnknown;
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

/* 3GPP TS 24.008 session-management cause for a +CME GPRS error. */
static uint32_t NwErrorFromAt(AT_RESULT Result, uint32_t Error) {
  static const uint32_t Map[][2] = {{103, 3},   {106, 6},   {107, 7},
                                    {111, 11},  {112, 12},  {113, 13},
                                    {132, 32},  {133, 33},  {134, 34},
                                    {149, 29}};
  size_t I;
  if (Result != AtResultCmeError) {
    return 0;
  }
  for (I = 0; I < sizeof(Map) / sizeof(Map[0]); I++) {
    if (Map[I][0] == Error) {
      return Map[I][1];
    }
  }
  return 0;
}

/* 0 home, 1 roaming, 2 searching, 3 denied, 4 deregistered, 5 unknown. */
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
    return 4;
  default:
    return 5;
  }
}

static uint32_t DataClassFromAct(const MBIM_CORE *C, uint32_t Domain,
                                 uint32_t Act) {
  if (Act == VALUE_UNKNOWN) {
    return Domain == REG_EPS ? MBIM_DATA_CLASS_LTE : MBIM_DATA_CLASS_NONE;
  }
  if (C->RegActIsMtkBitmask && Act > 15U) {
    /* MediaTek extended access technology bits (unconfirmed layout). */
    if ((Act & 0xF000U) != 0) {
      return MBIM_DATA_CLASS_LTE;
    }
    if ((Act & 0x00C0U) != 0 || (Act & 0x0030U) == 0x0030U) {
      return MBIM_DATA_CLASS_HSDPA | MBIM_DATA_CLASS_HSUPA;
    }
    if ((Act & 0x0010U) != 0) {
      return MBIM_DATA_CLASS_HSDPA;
    }
    if ((Act & 0x0020U) != 0) {
      return MBIM_DATA_CLASS_HSUPA;
    }
    return MBIM_DATA_CLASS_NONE;
  }
  if (C->RegActIsMtkBitmask) {
    if ((Act & 0x8U) != 0) {
      return MBIM_DATA_CLASS_UMTS;
    }
    if ((Act & 0x4U) != 0) {
      return MBIM_DATA_CLASS_EDGE;
    }
    if ((Act & 0x3U) != 0) {
      return MBIM_DATA_CLASS_GPRS;
    }
    return MBIM_DATA_CLASS_NONE;
  }
  switch (Act) {
  case 0:
  case 1:
  case 8:
    return MBIM_DATA_CLASS_GPRS;
  case 2:
    return MBIM_DATA_CLASS_UMTS;
  case 3:
    return MBIM_DATA_CLASS_EDGE;
  case 4:
    return MBIM_DATA_CLASS_HSDPA;
  case 5:
    return MBIM_DATA_CLASS_HSUPA;
  case 6:
    return MBIM_DATA_CLASS_HSDPA | MBIM_DATA_CLASS_HSUPA;
  case 7:
  case 9:
  case 10:
  case 11:
  case 12:
  case 13:
    return MBIM_DATA_CLASS_LTE;
  default:
    return MBIM_DATA_CLASS_NONE;
  }
}

static void RegistrationNow(const MBIM_CORE *C, uint32_t *State,
                            uint32_t *DataClass) {
  static const uint32_t Order[3] = {REG_EPS, REG_PS, REG_CS};
  static const uint32_t KindToState[6] = {
      MBIM_REGISTER_STATE_HOME,     MBIM_REGISTER_STATE_ROAMING,
      MBIM_REGISTER_STATE_SEARCHING, MBIM_REGISTER_STATE_DENIED,
      MBIM_REGISTER_STATE_DEREGISTERED, MBIM_REGISTER_STATE_UNKNOWN};
  uint32_t Best = 5;
  uint32_t I;
  *DataClass = MBIM_DATA_CLASS_NONE;
  for (I = 0; I < 3; I++) {
    uint32_t K = RegKind(C->RegStat[Order[I]]);
    if (K <= 1U) {
      *State = KindToState[K];
      *DataClass = DataClassFromAct(C, Order[I], C->RegAct[Order[I]]);
      if (*DataClass == MBIM_DATA_CLASS_NONE && Order[I] != REG_CS) {
        *DataClass = Order[I] == REG_EPS ? MBIM_DATA_CLASS_LTE
                                         : MBIM_DATA_CLASS_UMTS;
      }
      return;
    }
  }
  for (I = 0; I < 3; I++) {
    uint32_t K = RegKind(C->RegStat[Order[I]]);
    if (K < Best) {
      Best = K;
    }
  }
  *State = KindToState[Best];
}

static bool PacketRegistered(const MBIM_CORE *C) {
  return RegKind(C->RegStat[REG_EPS]) <= 1U ||
         RegKind(C->RegStat[REG_PS]) <= 1U;
}

static uint32_t PacketStateNow(const MBIM_CORE *C) {
  if (!C->SwRadioOn) {
    return MBIM_PACKET_SERVICE_STATE_DETACHED;
  }
  if (PacketRegistered(C) || C->AttachState == 1U) {
    return MBIM_PACKET_SERVICE_STATE_ATTACHED;
  }
  return MBIM_PACKET_SERVICE_STATE_DETACHED;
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

static void SignalNow(const MBIM_CORE *C, uint32_t *Rssi, uint32_t *Ber) {
  if (C->CsqRssi <= 31U) {
    *Rssi = C->CsqRssi;
  } else if (C->Rsrp <= 97U) {
    /* RSRP index 0..97 is -141..-44 dBm; spread -140..-44 over 0..31. */
    int32_t Dbm = (int32_t)C->Rsrp - 141;
    int32_t V = ((Dbm + 140) * 31) / 96;
    if (V < 0) {
      V = 0;
    }
    if (V > 31) {
      V = 31;
    }
    *Rssi = (uint32_t)V;
  } else {
    *Rssi = MBIM_RSSI_UNKNOWN;
  }
  *Ber = C->CsqBer <= 7U ? C->CsqBer : MBIM_ERROR_RATE_UNKNOWN;
}

static uint32_t ReadyStateNow(const MBIM_CORE *C) {
  if (C->ModemState != MbimModemReady || !C->InitDone) {
    return MBIM_SUBSCRIBER_READY_NOT_INITIALIZED;
  }
  if (C->SimAbsent) {
    return MBIM_SUBSCRIBER_READY_SIM_NOT_INSERTED;
  }
  if (CpinSimUsable(C->Cpin)) {
    return C->Imsi[0] != '\0' ? MBIM_SUBSCRIBER_READY_INITIALIZED
                              : MBIM_SUBSCRIBER_READY_NOT_INITIALIZED;
  }
  if (CpinLocked(C->Cpin)) {
    return MBIM_SUBSCRIBER_READY_DEVICE_LOCKED;
  }
  if (C->Cpin == CpinNotInserted) {
    return MBIM_SUBSCRIBER_READY_SIM_NOT_INSERTED;
  }
  if (C->Cpin == CpinFailure) {
    return MBIM_SUBSCRIBER_READY_BAD_SIM;
  }
  return MBIM_SUBSCRIBER_READY_NOT_INITIALIZED;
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
  C->Stats.FunctionErrors++;
  SendStatusMessage(C, MBIM_FUNCTION_ERROR_MSG, Tid, Error);
}

static void InfoBegin(MBIM_CORE *C, MW *W, bool Indication) {
  size_t Header = Indication ? MBIM_INDICATE_STATUS_HEADER_SIZE
                             : MBIM_COMMAND_DONE_HEADER_SIZE;
  MwInit(W, C->Build + Header, sizeof(C->Build) - Header);
}

static void SendDoneRaw(MBIM_CORE *C, uint32_t Tid, const uint8_t *Uuid,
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
    C->Stats.ResponsesDegraded++;
    (void)OutPush(C, M, MBIM_COMMAND_DONE_HEADER_SIZE);
  }
  C->Stats.ResponsesQueued++;
  C->Stats.LastCid = Cid;
  C->Stats.LastStatus = Status;
}

static void SendDone(MBIM_CORE *C, const MBIM_CORE_COMMAND *Cmd,
                     uint32_t Status, const MW *W) {
  SendDoneRaw(C, Cmd->TransactionId, ServiceUuid(Cmd->Service), Cmd->Cid,
              Status, W);
}

static bool Subscribed(const MBIM_CORE *C, uint32_t Service, uint32_t Cid) {
  if (C->SubscribeAll) {
    return true;
  }
  if (Service > SVC_SMS) {
    return false;
  }
  if (C->SubscribeServiceAll[Service]) {
    return true;
  }
  return Cid < 32U && (C->SubscribeMask[Service] & (1U << Cid)) != 0;
}

static void SendIndication(MBIM_CORE *C, uint32_t Service, uint32_t Cid,
                           const MW *W) {
  uint8_t *M = C->Build;
  size_t Total;
  if (!C->Opened || !Subscribed(C, Service, Cid)) {
    return;
  }
  if (W->Overflow) {
    C->Stats.IndicationsDropped++;
    return;
  }
  Total = MBIM_INDICATE_STATUS_HEADER_SIZE + W->Len;
  if (Total + 4U + MBIM_CORE_INDICATION_HEADROOM >
      sizeof(C->Out) - C->OutUsed) {
    C->Stats.IndicationsDropped++;
    return;
  }
  Wr32(M, MBIM_INDICATE_STATUS_MSG);
  Wr32(M + 4, (uint32_t)Total);
  Wr32(M + 8, 0);
  Wr32(M + 12, 1);
  Wr32(M + 16, 0);
  memcpy(M + 20, ServiceUuid(Service), 16);
  Wr32(M + 36, Cid);
  Wr32(M + 40, (uint32_t)W->Len);
  if (OutPush(C, M, Total)) {
    C->Stats.IndicationsQueued++;
  } else {
    C->Stats.IndicationsDropped++;
  }
}

/* ------------------------------------------------------------------ */
/* Information buffers                                                 */
/* ------------------------------------------------------------------ */

static void BuildDeviceCaps(MBIM_CORE *C, MW *W) {
  size_t Custom;
  size_t DeviceId;
  size_t Firmware;
  size_t Hardware;
  const char *Fw = C->Firmware;
  const char *Hw = C->Model[0] != '\0' ? C->Model : C->Config.HardwareInfo;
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
  Custom = MwOl(W);
  DeviceId = MwOl(W);
  Firmware = MwOl(W);
  Hardware = MwOl(W);
  (void)Custom;
  MwOlString(W, DeviceId, 0, C->Imei, MBIM_DEVICE_ID_MAX_CHARS);
  MwOlString(W, Firmware, 0, Fw, MBIM_FIRMWARE_INFO_MAX_CHARS);
  MwOlString(W, Hardware, 0, Hw, MBIM_HARDWARE_INFO_MAX_CHARS);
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

static void BuildPinInfo(MBIM_CORE *C, MW *W) {
  uint32_t Type = CpinPinType(C->Cpin);
  uint32_t Attempts = MBIM_PIN_ATTEMPTS_UNKNOWN;
  if (C->Cpin >= CpinLockBase && C->Cpin - CpinLockBase < CPIN_CODE_COUNT) {
    uint32_t R = mCpinCodes[C->Cpin - CpinLockBase].RetryIndex;
    if (R < 4U) {
      Attempts = C->Retries[R];
    }
  }
  MwU32(W, Type);
  MwU32(W, Type == MBIM_PIN_TYPE_NONE ? MBIM_PIN_STATE_UNLOCKED
                                      : MBIM_PIN_STATE_LOCKED);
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
      RegKind(C->RegStat[REG_EPS]) == 0U) {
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
  size_t Roaming;
  bool Registered;
  RegistrationNow(C, &State, &Class);
  Registered = State == MBIM_REGISTER_STATE_HOME ||
               State == MBIM_REGISTER_STATE_ROAMING;
  if (NwError == 0 && State == MBIM_REGISTER_STATE_DENIED) {
    NwError = C->RejectCause;
  }
  MwU32(W, NwError);
  MwU32(W, State);
  MwU32(W, C->CopsMode == 1U || C->CopsMode == 4U
               ? MBIM_REGISTER_MODE_MANUAL
               : (C->CopsMode == 0U ? MBIM_REGISTER_MODE_AUTOMATIC
                                    : MBIM_REGISTER_MODE_UNKNOWN));
  MwU32(W, Class);
  MwU32(W, MBIM_CELLULAR_CLASS_GSM);
  Id = MwOl(W);
  Name = MwOl(W);
  Roaming = MwOl(W);
  (void)Roaming;
  MwU32(W, MBIM_REGISTRATION_FLAG_PACKET_SERVICE_AUTOMATIC_ATTACH);
  if (Registered) {
    MwOlString(W, Id, 0, C->ProviderId, MBIM_PROVIDER_ID_MAX_CHARS);
    MwOlString(W, Name, 0, C->ProviderName, MBIM_PROVIDER_NAME_MAX_CHARS);
  }
}

static void BuildPacketService(MBIM_CORE *C, MW *W, uint32_t NwError) {
  uint32_t State;
  uint32_t Class;
  uint32_t Packet = PacketStateNow(C);
  uint64_t Up;
  uint64_t Down;
  RegistrationNow(C, &State, &Class);
  if (Packet != MBIM_PACKET_SERVICE_STATE_ATTACHED) {
    Class = MBIM_DATA_CLASS_NONE;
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
  MwU32(W, S->IpType);
  MwBytes(W, S->ContextType, 16);
  MwU32(W, S->NwError);
}

static void BuildIpConfiguration(MBIM_CORE *C, MW *W, uint32_t SessionId) {
  const MBIM_CORE_IP_INFO *Ip = &C->Sessions[SessionId].Ip;
  uint32_t V4Flags = 0;
  uint32_t V6Flags = 0;
  uint32_t I;
  MwU32(W, SessionId);
  if (Ip->V4.Present) {
    V4Flags |= MBIM_IP_CONFIGURATION_AVAILABLE_ADDRESS;
  }
  if (Ip->V4.HasGateway) {
    V4Flags |= MBIM_IP_CONFIGURATION_AVAILABLE_GATEWAY;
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
  if (Ip->V6.HasGateway) {
    V6Flags |= MBIM_IP_CONFIGURATION_AVAILABLE_GATEWAY;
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
  }
  if (Ip->V6.Present) {
    MwSet32(W, 20, 1);
    MwSet32(W, 24, (uint32_t)W->Len);
    MwU32(W, Ip->V6.PrefixLength);
    MwBytes(W, Ip->V6.Address, 16);
  }
  if (Ip->V4.HasGateway) {
    MwSet32(W, 28, (uint32_t)W->Len);
    MwBytes(W, Ip->V4.Gateway, 4);
  }
  if (Ip->V6.HasGateway) {
    MwSet32(W, 32, (uint32_t)W->Len);
    MwBytes(W, Ip->V6.Gateway, 16);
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

static void BuildDeviceServices(MW *W) {
  size_t Refs;
  MwU32(W, 2);
  MwU32(W, 0);
  Refs = W->Len;
  (void)MwOl(W);
  (void)MwOl(W);
  BuildServiceElement(W, Refs, mUuidBasic, mBasicCids,
                      (uint32_t)(sizeof(mBasicCids) / sizeof(mBasicCids[0])),
                      false);
  BuildServiceElement(W, Refs + 8U, mUuidSms, mSmsCids,
                      (uint32_t)(sizeof(mSmsCids) / sizeof(mSmsCids[0])),
                      false);
}

static void BuildSubscribeList(MBIM_CORE *C, MW *W) {
  uint32_t Cids[32];
  uint32_t Count[2];
  uint32_t Service;
  uint32_t Elements = 0;
  size_t Refs;
  for (Service = 0; Service < 2U; Service++) {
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
  for (Service = 0; Service < 2U; Service++) {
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
    BuildServiceElement(W, Refs + Elements * 8U,
                        Service == SVC_SMS ? mUuidSms : mUuidBasic, Cids,
                        Count[Service], true);
    Elements++;
  }
}

static void BuildSmsConfiguration(MBIM_CORE *C, MW *W) {
  size_t Sc;
  MwU32(W, C->SmsStorageKnown ? MBIM_SMS_STORAGE_INITIALIZED
                              : MBIM_SMS_STORAGE_NOT_INITIALIZED);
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

static void BuildProvisioned(MBIM_CORE *C, MW *W) {
  const char *Apn = C->Config.DefaultApn;
  size_t Start;
  size_t Ref;
  size_t ApnOl;
  if (Apn == NULL || Apn[0] == '\0') {
    MwU32(W, 0);
    return;
  }
  MwU32(W, 1);
  Ref = MwOl(W);
  Start = W->Len;
  MwU32(W, 1);
  MwBytes(W, mUuidInternet, 16);
  ApnOl = MwOl(W);
  (void)MwOl(W);
  (void)MwOl(W);
  MwU32(W, 0);
  MwU32(W, MBIM_AUTH_PROTOCOL_NONE);
  MwOlString(W, ApnOl, Start, Apn, MBIM_ACCESS_STRING_MAX_CHARS);
  MwSet32(W, Ref, (uint32_t)Start);
  MwSet32(W, Ref + 4U, (uint32_t)(W->Len - Start));
}

/* ------------------------------------------------------------------ */
/* Indications                                                         */
/* ------------------------------------------------------------------ */

static void IndicateSubscriber(MBIM_CORE *C) {
  MW W;
  uint32_t State = ReadyStateNow(C);
  C->ReadyState = State;
  InfoBegin(C, &W, true);
  BuildSubscriber(C, &W, State);
  SendIndication(C, SVC_BASIC, MBIM_CID_SUBSCRIBER_READY_STATUS, &W);
  C->IndicatedReadyState = State;
}

static void IndicateConnect(MBIM_CORE *C, uint32_t SessionId) {
  MW W;
  InfoBegin(C, &W, true);
  BuildConnect(C, &W, SessionId);
  SendIndication(C, SVC_BASIC, MBIM_CID_CONNECT, &W);
}

static void IndicateRadio(MBIM_CORE *C) {
  MW W;
  InfoBegin(C, &W, true);
  BuildRadio(C, &W, C->SwRadioOn);
  SendIndication(C, SVC_BASIC, MBIM_CID_RADIO_STATE, &W);
}

/* Sends REGISTER_STATE and PACKET_SERVICE indications that changed. */
static void IndicateNetworkChanges(MBIM_CORE *C, bool Force) {
  uint32_t State;
  uint32_t Class;
  uint32_t Packet = PacketStateNow(C);
  MW W;
  RegistrationNow(C, &State, &Class);
  if (Force || State != C->IndicatedRegisterState ||
      Class != C->IndicatedDataClass ||
      !StrSame(C->ProviderId, C->IndicatedProviderId,
               sizeof(C->ProviderId))) {
    InfoBegin(C, &W, true);
    BuildRegistration(C, &W, 0);
    SendIndication(C, SVC_BASIC, MBIM_CID_REGISTER_STATE, &W);
    C->IndicatedRegisterState = State;
    C->IndicatedDataClass = Class;
    StrSet(C->IndicatedProviderId, sizeof(C->IndicatedProviderId),
           C->ProviderId, StrLen(C->ProviderId, sizeof(C->ProviderId)));
  }
  if (Force || Packet != C->IndicatedPacketState) {
    InfoBegin(C, &W, true);
    BuildPacketService(C, &W, 0);
    SendIndication(C, SVC_BASIC, MBIM_CID_PACKET_SERVICE, &W);
    C->IndicatedPacketState = Packet;
  }
}

static void SignalEvaluate(MBIM_CORE *C) {
  uint32_t Rssi;
  uint32_t Ber;
  uint32_t Threshold = C->RssiThreshold == 0 ? 2U : C->RssiThreshold;
  bool Changed = false;
  MW W;
  SignalNow(C, &Rssi, &Ber);
  if ((Rssi == MBIM_RSSI_UNKNOWN) != (C->IndicatedRssi == MBIM_RSSI_UNKNOWN)) {
    Changed = true;
  } else if (Rssi != MBIM_RSSI_UNKNOWN &&
             C->RssiThreshold != MBIM_SIGNAL_THRESHOLD_DISABLED) {
    uint32_t Delta = Rssi > C->IndicatedRssi ? Rssi - C->IndicatedRssi
                                             : C->IndicatedRssi - Rssi;
    Changed = Delta >= Threshold;
  }
  if (!Changed && C->ErrorRateThreshold != 0 &&
      C->ErrorRateThreshold != MBIM_SIGNAL_THRESHOLD_DISABLED &&
      Ber != C->IndicatedErrorRate) {
    uint32_t Delta = Ber > C->IndicatedErrorRate ? Ber - C->IndicatedErrorRate
                                                 : C->IndicatedErrorRate - Ber;
    Changed = Delta >= C->ErrorRateThreshold;
  }
  if (!Changed) {
    return;
  }
  if (C->LastSignalIndication != 0 &&
      C->Now - C->LastSignalIndication <
          (uint64_t)C->SignalInterval * 1000ULL) {
    return;
  }
  InfoBegin(C, &W, true);
  BuildSignal(C, &W);
  SendIndication(C, SVC_BASIC, MBIM_CID_SIGNAL_STATE, &W);
  C->IndicatedRssi = Rssi;
  C->IndicatedErrorRate = Ber;
  C->LastSignalIndication = C->Now == 0 ? 1U : C->Now;
}

static void SessionDown(MBIM_CORE *C, uint32_t SessionId, bool Indicate) {
  MBIM_CORE_SESSION *S = &C->Sessions[SessionId];
  bool WasUp = S->State == MBIM_ACTIVATION_STATE_ACTIVATED ||
               S->State == MBIM_ACTIVATION_STATE_DEACTIVATING;
  S->State = MBIM_ACTIVATION_STATE_DEACTIVATED;
  memset(&S->Ip, 0, sizeof(S->Ip));
  if (WasUp) {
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

static void ClearSimCache(MBIM_CORE *C) {
  uint32_t I;
  C->Imsi[0] = '\0';
  C->Iccid[0] = '\0';
  C->NumberCount = 0;
  C->Pin1Known = false;
  C->MncLength = 0;
  C->Spn[0] = '\0';
  for (I = 0; I < 4U; I++) {
    C->Retries[I] = MBIM_PIN_ATTEMPTS_UNKNOWN;
  }
  C->Smsc[0] = '\0';
  C->SmsStorageKnown = false;
  C->IndicatedSmsStorage = 0;
  C->SmsRecordCount = 0;
  C->NewSmsCount = 0;
  C->SmsRetryAt = 0;
  C->SmsRetries = 0;
  C->SubscriberRetryAt = 0;
  C->SubscriberRetries = 0;
}

static void ConfirmSimRemoval(MBIM_CORE *C) {
  uint32_t I;
  /* Outstanding AT commands can finish on the wire without publishing old SIM state. */
  C->SimGeneration++;
  C->SimAbsent = true;
  C->Cpin = CpinNotInserted;
  ClearSimCache(C);
  C->Jobs &= ~(JOB_REGISTRATION | JOB_SMS_CONFIG | JOB_SMS_NEW);
  for (I = 0; I < 3U; I++) {
    C->RegStat[I] = 0;
    C->RegAct[I] = VALUE_UNKNOWN;
  }
  C->RejectCause = 0;
  C->ProviderId[0] = '\0';
  C->ProviderName[0] = '\0';
  C->AttachState = 0;
  AllSessionsDown(C);
  C->ReadyState = ReadyStateNow(C);
  if (C->ReadyState != C->IndicatedReadyState) {
    IndicateSubscriber(C);
  }
  IndicateNetworkChanges(C, false);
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
  case RtSmsConfigQuery:
  case RtSmsConfigSet:
  case RtSmsRead:
  case RtSmsSend:
  case RtSmsDelete:
  case RtSmsStoreStatus:
  case RtSmsNew:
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
  C->Op.Skipped = false;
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

static void OpSubmit(MBIM_CORE *C, const char *Text, const char *Prefix,
                     const char *Payload, uint32_t TimeoutMs) {
  MBIM_CORE_OP *Op = &C->Op;
  uint32_t Tag;
  C->AtSeq++;
  Tag = (C->AtSeq << 8) | (Op->AtId & 0xFFU);
  if (AtEngineSubmit(&C->At, Text, Prefix, Payload,
                     TimeoutMs != 0 ? TimeoutMs : 5000U, Tag,
                     C->Now) != AtSubmitOk) {
    Op->Result = AtResultIoError;
    C->Stats.AtFailures++;
    return;
  }
  Op->Tag = Tag;
  Op->InFlight = true;
  C->Stats.AtCommands++;
  C->Stats.LastAtId = Op->AtId;
}

static void OpIssuePayload(MBIM_CORE *C, uint32_t Next, uint32_t Id,
                           const AT_ARG *Args, size_t Count,
                           const char *Payload) {
  const MBIM_AT_ENTRY *E = &C->Dialect[Id];
  char Text[AT_ENGINE_MAX_COMMAND];
  OpGoto(C, Next);
  C->Op.AtId = Id;
  C->Op.GotLine = false;
  if (E->Format == NULL || E->Format[0] == '\0') {
    C->Op.Skipped = true;
    return;
  }
  if (!AtFormat(Text, sizeof(Text), E->Format, Args, Count)) {
    C->Op.Result = AtResultError;
    C->Stats.AtFailures++;
    return;
  }
  OpSubmit(C, Text, E->Prefix, Payload, E->TimeoutMs);
}

static void OpIssue(MBIM_CORE *C, uint32_t Next, uint32_t Id,
                    const AT_ARG *Args, size_t Count) {
  OpIssuePayload(C, Next, Id, Args, Count, NULL);
}

static bool OpOk(const MBIM_CORE *C) {
  return C->Op.Result == AtResultOk || C->Op.Result == AtResultConnect;
}

static uint32_t OpStatus(const MBIM_CORE *C) {
  return StatusFromAt(C->Op.Result, C->Op.Error);
}

static void OpRespond(MBIM_CORE *C, uint32_t Status, const MW *W) {
  if (C->Op.HasCommand) {
    SendDone(C, &C->Op.Command, Status, W);
  }
}

static void OpRespondStatus(MBIM_CORE *C, uint32_t Status) {
  OpRespond(C, Status, NULL);
}

/* ------------------------------------------------------------------ */
/* AT line parsers                                                     */
/* ------------------------------------------------------------------ */

static void ParseRegistration(MBIM_CORE *C, uint32_t Domain, const char *Body,
                              size_t Len, bool Query) {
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
  C->RegStat[Domain] = Stat;
  if (K > S + 3U && FieldU32(&F[S + 3U], &V)) {
    C->RegAct[Domain] = V;
  } else if (RegKind(Stat) > 1U) {
    C->RegAct[Domain] = VALUE_UNKNOWN;
  }
  if (Stat == 3U) {
    if (K > S + 5U && FieldU32(&F[S + 5U], &V)) {
      C->RejectCause = V;
    }
  } else if (RegKind(Stat) <= 1U) {
    C->RejectCause = 0;
  }
  if (Domain != REG_CS && RegKind(Stat) > 1U && C->AttachState == 1U &&
      !PacketRegistered(C)) {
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

static void ParseDynamicContext(MBIM_CORE *C, const char *Body, size_t Len) {
  FIELD F[MAX_FIELDS];
  size_t K = AtFields(Body, Len, F, MAX_FIELDS);
  uint32_t Cid;
  uint8_t Addr[16];
  uint32_t Prefix;
  uint32_t Family;
  uint32_t Mtu;
  size_t I;
  if (K < 4U || !FieldU32(&F[0], &Cid) || Cid != C->Op.Ip.Cid) {
    return;
  }
  Family = ParseAddress(F[3].P, F[3].N, Addr, &Prefix);
  if (Family != 0) {
    IpSetAddress(&C->Op.Ip, Family, Addr, Prefix);
  }
  if (K > 4U && (Family = ParseAddress(F[4].P, F[4].N, Addr, &Prefix)) != 0) {
    IpSetGateway(&C->Op.Ip, Family, Addr);
  }
  for (I = 5; I < 7U && I < K; I++) {
    Family = ParseAddress(F[I].P, F[I].N, Addr, &Prefix);
    if (Family != 0) {
      IpAddDns(&C->Op.Ip, Family, Addr);
    }
  }
  if (K > 11U && FieldU32(&F[11], &Mtu) && Mtu >= 576U && Mtu <= 9000U) {
    C->Op.Ip.V4.Mtu = Mtu;
  }
}

static void ParseContextAddress(MBIM_CORE *C, const char *Body, size_t Len) {
  FIELD F[4];
  size_t K = AtFields(Body, Len, F, 4);
  uint32_t Cid;
  size_t I;
  if (K < 2U || !FieldU32(&F[0], &Cid) || Cid != C->Op.Ip.Cid) {
    return;
  }
  for (I = 1; I < K; I++) {
    uint8_t Addr[16];
    uint32_t Prefix;
    uint32_t Family = ParseAddress(F[I].P, F[I].N, Addr, &Prefix);
    if (Family != 0) {
      IpSetAddress(&C->Op.Ip, Family, Addr, Prefix);
    }
  }
}

/*
 * +EPDN answer (field layout unconfirmed): the first field is the interface
 * id; every later field that parses as an address fills the address of its
 * family; for the "mtu" query a number in 576..9000 is the MTU.
 */
static void ParseMtkPdn(MBIM_CORE *C, const char *Body, size_t Len) {
  FIELD F[MAX_FIELDS];
  size_t K = AtFields(Body, Len, F, MAX_FIELDS);
  uint32_t Id;
  size_t I;
  if (K < 2U || !FieldU32(&F[0], &Id) || Id != C->Op.Ip.Cid) {
    return;
  }
  for (I = 1; I < K; I++) {
    uint8_t Addr[16];
    uint32_t Prefix;
    uint32_t Value;
    uint32_t Family = ParseAddress(F[I].P, F[I].N, Addr, &Prefix);
    if (Family != 0) {
      IpSetAddress(&C->Op.Ip, Family, Addr, Prefix);
    } else if (C->Op.AtId == MbimAtContextMtu && FieldU32(&F[I], &Value) &&
               Value >= 576U && Value <= 9000U) {
      C->Op.Ip.V4.Mtu = Value;
      C->Op.Ip.V6.Mtu = Value;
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
      C->SmsRecordOverflow = true;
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

static void ParseSignalLine(MBIM_CORE *C, const char *Line, size_t Len) {
  const char *Body;
  size_t BodyLen;
  FIELD F[MAX_FIELDS];
  size_t K;
  uint32_t A;
  uint32_t B;
  AtBody(Line, Len, &Body, &BodyLen);
  K = AtFields(Body, BodyLen, F, MAX_FIELDS);
  if (LineIs(Line, Len, "+CSQ")) {
    if (K >= 2U && FieldU32(&F[0], &A) && FieldU32(&F[1], &B)) {
      C->CsqRssi = A <= 31U ? A : VALUE_UNKNOWN;
      C->CsqBer = B <= 7U ? B : VALUE_UNKNOWN;
    }
  } else if (LineIs(Line, Len, "+CESQ")) {
    if (K >= 6U && FieldU32(&F[5], &A)) {
      C->Rsrp = A <= 97U ? A : VALUE_UNKNOWN;
    }
  } else if (LineIs(Line, Len, "+ECSQ")) {
    /* Unconfirmed layout: <rssi 0-31|99>,<ber>,... with RSRP in quarter
       dBm in field 7 when present. */
    int32_t Q;
    if (K >= 2U && FieldU32(&F[0], &A) && FieldU32(&F[1], &B) &&
        (A <= 31U || A == 99U)) {
      C->CsqRssi = A <= 31U ? A : VALUE_UNKNOWN;
      C->CsqBer = B <= 7U ? B : VALUE_UNKNOWN;
    }
    if (K >= 7U && FieldI32(&F[6], &Q) && Q < 0 && Q > -1000) {
      int32_t Index = Q / 4 + 141;
      if (Index >= 0 && Index <= 97) {
        C->Rsrp = (uint32_t)Index;
      }
    }
  }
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
  case MbimAtModemVersion:
    if (!Op->GotLine && C->Firmware[0] == '\0') {
      CopyIdentity(C->Firmware, sizeof(C->Firmware), Line, Len);
    }
    break;
  case MbimAtModel:
    if (!Op->GotLine) {
      CopyIdentity(C->Model, sizeof(C->Model), Line, Len);
    }
    break;
  case MbimAtRadioQuery:
    K = AtFields(Body, BodyLen, F, 2);
    if (K >= 1U && FieldU32(&F[0], &V)) {
      C->SwRadioOn = C->RadioQueryIsBitmap ? V != 0 : V == 1U;
    }
    break;
  case MbimAtPinQuery:
    if (LineIs(Line, Len, "+CPIN")) {
      C->Cpin = CpinFromText(Body, BodyLen);
      if (C->Cpin == CpinNotInserted) {
        ConfirmSimRemoval(C);
      }
    }
    break;
  case MbimAtPinRetriesMtk:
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
  case MbimAtPinRetries:
    K = AtFields(Body, BodyLen, F, 3);
    if (K >= 2U && FieldU32(&F[1], &V)) {
      static const char *const Codes[4] = {"SIM PIN", "SIM PIN2", "SIM PUK",
                                           "SIM PUK2"};
      uint32_t I;
      for (I = 0; I < 4U; I++) {
        if (StrLen(Codes[I], 16) == F[0].N &&
            memcmp(Codes[I], F[0].P, F[0].N) == 0) {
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
  case MbimAtIccidMtk:
  case MbimAtIccid:
    K = AtFields(Body, BodyLen, F, 2);
    if (K >= 1U) {
      SetIccid(C, F[0].P, F[0].N);
    }
    break;
  case MbimAtIccidSim:
    if (CrsmBytes(Body, BodyLen, Bytes, sizeof(Bytes), &N)) {
      char Digits[24];
      size_t O = 0;
      size_t I;
      for (I = 0; I < N && O + 2U < sizeof(Digits); I++) {
        static const char Hex[] = "0123456789ABCDEF";
        Digits[O++] = Hex[Bytes[I] & 0xFU];
        Digits[O++] = Hex[Bytes[I] >> 4];
      }
      SetIccid(C, Digits, O);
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
  case MbimAtCregQuery:
    ParseRegistration(C, REG_CS, Body, BodyLen, true);
    break;
  case MbimAtCgregQuery:
    ParseRegistration(C, REG_PS, Body, BodyLen, true);
    break;
  case MbimAtCeregQuery:
    ParseRegistration(C, REG_EPS, Body, BodyLen, true);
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
  case MbimAtSignalExtended:
    ParseSignalLine(C, Line, Len);
    break;
  case MbimAtContextReadDynamic:
  case MbimAtContextMtu:
  case MbimAtContextAddress:
    if (LineIs(Line, Len, "+CGCONTRDP")) {
      ParseDynamicContext(C, Body, BodyLen);
    } else if (LineIs(Line, Len, "+CGPADDR")) {
      ParseContextAddress(C, Body, BodyLen);
    } else if (LineIs(Line, Len, "+EPDN")) {
      ParseMtkPdn(C, Body, BodyLen);
    }
    break;
  case MbimAtSmscQuery:
    K = AtFields(Body, BodyLen, F, 2);
    if (K >= 1U) {
      FieldCopyPrintable(&F[0], C->Smsc, sizeof(C->Smsc));
    }
    break;
  case MbimAtSmsStorage:
  case MbimAtSmsStorageSelect:
    K = AtFields(Body, BodyLen, F, 3);
    if (K >= 3U && FieldU32(&F[1], &V)) {
      uint32_t Total;
      if (FieldU32(&F[2], &Total)) {
        C->SmsUsed = V;
        C->SmsTotal = Total;
        C->SmsStorageKnown = Total != 0;
      }
    } else if (K >= 2U && FieldU32(&F[0], &V)) {
      uint32_t Total;
      if (FieldU32(&F[1], &Total)) { /* +CPMS= answer: used,total,... */
        C->SmsUsed = V;
        C->SmsTotal = Total;
        C->SmsStorageKnown = Total != 0;
      }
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
  if (Op->Routine == RtExternal) {
    if (C->ExternalCurrent.Client.Line != NULL) {
      C->ExternalCurrent.Client.Line(C->ExternalCurrent.Client.Context,
                                     C->ExternalCurrent.Tag, Line, Length);
    }
    return;
  }
  if (!OpLostSim(C)) {
    ParseAtLine(C, Line, Length);
    Op->GotLine = true;
  }
}

static void CoreAtComplete(void *Context, uint32_t Tag, AT_RESULT Result,
                           uint32_t ErrorCode, uint32_t Flags) {
  MBIM_CORE *C = Context;
  MBIM_CORE_OP *Op = &C->Op;
  (void)Flags;
  if (!Op->InFlight || Tag != Op->Tag) {
    return;
  }
  Op->InFlight = false;
  Op->Result = Result;
  Op->Error = ErrorCode;
  C->Stats.LastAtResult = (uint32_t)Result;
  C->Stats.LastAtError = ErrorCode;
  if (Result == AtResultTimeout) {
    C->Stats.AtTimeouts++;
  }
  if (Result != AtResultOk && Result != AtResultConnect) {
    C->Stats.AtFailures++;
    if (OpUsesSim(Op->Routine) && !OpLostSim(C) &&
        StatusFromAt(Result, ErrorCode) == MBIM_STATUS_SIM_NOT_INSERTED) {
      ConfirmSimRemoval(C);
    }
  }
}

static void UrcNewMessage(MBIM_CORE *C, const char *Pdu, size_t PduLen) {
  MBIM_CORE_SMS_RECORD Record;
  size_t N;
  MW W;
  memset(&Record, 0, sizeof(Record));
  N = HexDecode(Pdu, PduLen, Record.Pdu, sizeof(Record.Pdu));
  if (N == SIZE_MAX || N == 0) {
    return;
  }
  Record.AtIndex = AT_INDEX_NONE;
  Record.Status = MBIM_SMS_STATUS_NEW;
  Record.PduLength = (uint32_t)N;
  InfoBegin(C, &W, true);
  BuildSmsRead(&W, &Record, 1);
  SendIndication(C, SVC_SMS, MBIM_CID_SMS_READ, &W);
}

static void UrcPacketEvent(MBIM_CORE *C, const char *Body, size_t Len) {
  static const char PdnDeact[] = "PDN DEACT";
  size_t I;
  if (Len >= 9U && (memcmp(Body, "NW DETACH", 9) == 0 ||
                    memcmp(Body, "ME DETACH", 9) == 0)) {
    C->AttachState = 0;
    C->Jobs |= JOB_REGISTRATION;
    AllSessionsDown(C);
    return;
  }
  for (I = 0; I + sizeof(PdnDeact) - 1U <= Len; I++) {
    if (memcmp(Body + I, PdnDeact, sizeof(PdnDeact) - 1U) == 0) {
      FIELD F[2];
      size_t Rest = I + sizeof(PdnDeact) - 1U;
      uint32_t Cid;
      if (AtFields(Body + Rest, Len - Rest, F, 2) >= 1U &&
          FieldU32(&F[0], &Cid)) {
        uint32_t S;
        for (S = 0; S < C->Config.MaxSessions; S++) {
          if (C->Config.CidBase + S == Cid &&
              C->Sessions[S].State == MBIM_ACTIVATION_STATE_ACTIVATED) {
            SessionDown(C, S, true);
          }
        }
      }
      return;
    }
  }
  if (Len > 9U && (memcmp(Body, "NW DEACT ", 9) == 0 ||
                   memcmp(Body, "ME DEACT ", 9) == 0) &&
      Body[9] == '"') {
    /* Old form: <PDP_type>,<PDP_addr>[,<cid>]. */
    FIELD F[4];
    size_t K = AtFields(Body + 9, Len - 9U, F, 4);
    uint32_t Cid;
    if (K >= 3U && FieldU32(&F[K - 1U], &Cid)) {
      uint32_t S;
      for (S = 0; S < C->Config.MaxSessions; S++) {
        if (C->Config.CidBase + S == Cid &&
            C->Sessions[S].State == MBIM_ACTIVATION_STATE_ACTIVATED) {
          SessionDown(C, S, true);
        }
      }
    }
  }
}

static void CoreAtUrc(void *Context, const char *Line, size_t Length,
                      const char *Pdu, size_t PduLength) {
  MBIM_CORE *C = Context;
  const char *Body;
  size_t BodyLen;
  FIELD F[4];
  uint32_t V;
  C->Stats.Urcs++;
  if (C->UrcHook != NULL) {
    C->UrcHook(C->UrcHookContext, Line, Length, Pdu, PduLength);
  }
  AtBody(Line, Length, &Body, &BodyLen);
  if (LineIs(Line, Length, "+CREG") || LineIs(Line, Length, "+EREG")) {
    if (!C->SimAbsent) {
      ParseRegistration(C, REG_CS, Body, BodyLen, false);
      C->Jobs |= JOB_REGISTRATION;
    }
  } else if (LineIs(Line, Length, "+CGREG") ||
             LineIs(Line, Length, "+EGREG")) {
    if (!C->SimAbsent) {
      ParseRegistration(C, REG_PS, Body, BodyLen, false);
      C->Jobs |= JOB_REGISTRATION;
    }
  } else if (LineIs(Line, Length, "+CEREG")) {
    if (!C->SimAbsent) {
      ParseRegistration(C, REG_EPS, Body, BodyLen, false);
      C->Jobs |= JOB_REGISTRATION;
    }
  } else if (LineIs(Line, Length, "+ERAT") || LineIs(Line, Length, "+EPSB")) {
    C->Jobs |= JOB_REGISTRATION;
  } else if (LineIs(Line, Length, "+CPIN")) {
    if (CpinFromText(Body, BodyLen) == CpinNotInserted) {
      ConfirmSimRemoval(C);
    }
    C->SubscriberRetries = 0;
    C->Jobs |= JOB_SUBSCRIBER;
  } else if (LineIs(Line, Length, "+ESIMS") ||
             LineIs(Line, Length, "+EUSIM") ||
             LineIs(Line, Length, "+ESIMINFO")) {
    C->SubscriberRetries = 0;
    C->Jobs |= JOB_SUBSCRIBER;
  } else if (LineIs(Line, Length, "+CSQ") || LineIs(Line, Length, "+CESQ") ||
             LineIs(Line, Length, "+ECSQ")) {
    ParseSignalLine(C, Line, Length);
    if (C->InitDone) {
      SignalEvaluate(C);
    }
  } else if (LineIs(Line, Length, "+CMTI")) {
    if (!C->SimAbsent && AtFields(Body, BodyLen, F, 2) >= 2U &&
        FieldU32(&F[1], &V) && C->NewSmsCount < MBIM_CORE_NEW_SMS_QUEUE) {
      C->NewSms[C->NewSmsCount++] = V;
      C->Jobs |= JOB_SMS_NEW;
    }
  } else if (LineIs(Line, Length, "+CMT")) {
    if (!C->SimAbsent && Pdu != NULL) {
      UrcNewMessage(C, Pdu, PduLength);
    }
  } else if (LineIs(Line, Length, "+CGEV")) {
    UrcPacketEvent(C, Body, BodyLen);
  } else if (LineIs(Line, Length, "+EIND")) {
    if (AtFields(Body, BodyLen, F, 1) >= 1U && FieldU32(&F[0], &V)) {
      if (V == 128U) {
        C->ModemReadyUrc = true;
        if (C->InitPending) {
          C->InitRetryAt = 0;
        }
      } else if (V == 1U) {
        C->Jobs |= JOB_SMS_CONFIG;
      }
    }
  }
}

/* ------------------------------------------------------------------ */
/* Routines                                                            */
/* ------------------------------------------------------------------ */

static void RunInit(MBIM_CORE *C) {
  MBIM_CORE_OP *Op = &C->Op;
  switch (Op->Step) {
  case 0:
    OpIssue(C, 1, MbimAtSync, NULL, 0);
    return;
  case 1:
    if (!OpOk(C) && !Op->Skipped) {
      if (++Op->Aux < MBIM_CORE_SYNC_ATTEMPTS) {
        OpIssue(C, 1, MbimAtSync, NULL, 0);
        return;
      }
      C->InitFailures++;
      C->InitRetryAt = C->Now + MBIM_CORE_INIT_RETRY_MS;
      OpDone(C);
      return;
    }
    Op->Index = 0;
    OpGoto(C, 2);
    return;
  case 2:
    if (Op->Index < INIT_SEQUENCE_COUNT) {
      OpIssue(C, 2, mInitSequence[Op->Index++], NULL, 0);
      return;
    }
    OpIssue(C, 3, C->DesiredRadioOn ? MbimAtRadioOn : MbimAtRadioOff, NULL,
            0);
    return;
  case 3:
    if (OpOk(C)) {
      C->SwRadioOn = C->DesiredRadioOn;
    }
    OpIssue(C, 4, MbimAtRadioQuery, NULL, 0);
    return;
  case 4:
    C->Firmware[0] = '\0';
    OpIssue(C, 5, MbimAtImei, NULL, 0);
    return;
  case 5:
    OpIssue(C, 6, MbimAtFirmware, NULL, 0);
    return;
  case 6:
    OpIssue(C, 7, MbimAtModemVersion, NULL, 0);
    return;
  case 7:
    OpIssue(C, 8, MbimAtModel, NULL, 0);
    return;
  default:
    C->InitDone = true;
    C->InitPending = false;
    C->Jobs |= JOB_SUBSCRIBER | JOB_REGISTRATION | JOB_SIGNAL |
               JOB_SMS_CONFIG;
    C->SignalPollAt = C->Now + C->Config.SignalPollMs;
    IndicateRadio(C);
    OpDone(C);
    return;
  }
}

static void RunExternal(MBIM_CORE *C) {
  MBIM_CORE_EXTERNAL *X = &C->ExternalCurrent;
  if (C->Op.Step == 0) {
    OpGoto(C, 1);
    C->Op.AtId = 0xFFU;
    OpSubmit(C, X->Text, X->Prefix[0] != '\0' ? X->Prefix : NULL,
             X->Payload[0] != '\0' ? X->Payload : NULL, X->TimeoutMs);
    return;
  }
  if (X->Client.Complete != NULL) {
    X->Client.Complete(X->Client.Context, X->Tag, C->Op.Result,
                       C->Op.Error);
  }
  OpDone(C);
}

static void RunDeviceCaps(MBIM_CORE *C) {
  MW W;
  switch (C->Op.Step) {
  case 0:
    if (C->Imei[0] == '\0') {
      OpIssue(C, 1, MbimAtImei, NULL, 0);
    } else {
      OpGoto(C, 1);
    }
    return;
  case 1:
    if (C->Firmware[0] == '\0') {
      OpIssue(C, 2, MbimAtFirmware, NULL, 0);
    } else {
      OpGoto(C, 2);
    }
    return;
  case 2:
    if (C->Model[0] == '\0') {
      OpIssue(C, 3, MbimAtModel, NULL, 0);
    } else {
      OpGoto(C, 3);
    }
    return;
  default:
    InfoBegin(C, &W, false);
    BuildDeviceCaps(C, &W);
    OpRespond(C, MBIM_STATUS_SUCCESS, &W);
    OpDone(C);
    return;
  }
}

static void FinishSubscriber(MBIM_CORE *C) {
  uint32_t Previous = C->IndicatedReadyState;
  uint32_t State;
  MW W;
  if (!OpLostSim(C) && (CpinSimUsable(C->Cpin) || CpinLocked(C->Cpin))) {
    C->SimAbsent = false;
  }
  State = ReadyStateNow(C);
  C->ReadyState = State;
  if (C->Op.HasCommand) {
    InfoBegin(C, &W, false);
    BuildSubscriber(C, &W, State);
    OpRespond(C, MBIM_STATUS_SUCCESS, &W);
    C->IndicatedReadyState = State;
  } else if (State != Previous) {
    IndicateSubscriber(C);
  }
  if (State == MBIM_SUBSCRIBER_READY_INITIALIZED) {
    C->SubscriberRetries = 0;
    C->SubscriberRetryAt = 0;
    if (Previous != MBIM_SUBSCRIBER_READY_INITIALIZED) {
      C->Jobs |= JOB_SMS_CONFIG | JOB_REGISTRATION;
    }
  } else if ((State == MBIM_SUBSCRIBER_READY_NOT_INITIALIZED ||
              (C->SimAbsent && C->Cpin != CpinNotInserted)) &&
             C->SubscriberRetries < MBIM_CORE_SUBSCRIBER_RETRIES) {
    C->SubscriberRetries++;
    C->SubscriberRetryAt = C->Now + MBIM_CORE_SUBSCRIBER_RETRY_MS;
  }
  OpDone(C);
}

static void RunSubscriber(MBIM_CORE *C) {
  MBIM_CORE_OP *Op = &C->Op;
  switch (Op->Step) {
  case 0:
    C->Cpin = CpinUnknown;
    OpIssue(C, 1, MbimAtPinQuery, NULL, 0);
    return;
  case 1:
    if (!OpOk(C)) {
      C->Cpin = CpinFromError(Op->Result, Op->Error);
    }
    C->NumberCount = 0;
    if (CpinSimUsable(C->Cpin)) {
      C->Imsi[0] = '\0';
      OpIssue(C, 2, MbimAtImsi, NULL, 0);
    } else {
      C->Imsi[0] = '\0';
      if (CpinLocked(C->Cpin)) {
        OpGoto(C, 3);
      } else {
        C->Iccid[0] = '\0';
        OpGoto(C, 9);
      }
    }
    return;
  case 2:
    if (!OpOk(C) && Op->Result == AtResultCmeError && Op->Error == 14U) {
      C->Cpin = CpinBusy;
    }
    OpGoto(C, 3);
    return;
  case 3:
    C->Iccid[0] = '\0';
    OpIssue(C, 4, MbimAtIccidMtk, NULL, 0);
    return;
  case 4:
    if (C->Iccid[0] != '\0') {
      OpGoto(C, 7);
    } else {
      OpIssue(C, 5, MbimAtIccid, NULL, 0);
    }
    return;
  case 5:
    if (C->Iccid[0] != '\0') {
      OpGoto(C, 7);
    } else {
      OpIssue(C, 6, MbimAtIccidSim, NULL, 0);
    }
    return;
  case 6:
    OpGoto(C, 7);
    return;
  case 7:
    if (CpinSimUsable(C->Cpin) && C->Imsi[0] != '\0') {
      OpIssue(C, 8, MbimAtOwnNumbers, NULL, 0);
    } else {
      OpGoto(C, 9);
    }
    return;
  case 8:
    OpGoto(C, 9);
    return;
  default:
    FinishSubscriber(C);
    return;
  }
}

static void RunRadio(MBIM_CORE *C, bool Set) {
  MBIM_CORE_OP *Op = &C->Op;
  MW W;
  if (Op->Step == 0) {
    if (Set) {
      OpIssue(C, 1,
              Op->Command.P.Radio.State == MBIM_RADIO_ON ? MbimAtRadioOn
                                                         : MbimAtRadioOff,
              NULL, 0);
    } else {
      OpIssue(C, 1, MbimAtRadioQuery, NULL, 0);
    }
    return;
  }
  if (Set && OpOk(C)) {
    bool On = Op->Command.P.Radio.State == MBIM_RADIO_ON;
    C->SwRadioOn = On;
    C->DesiredRadioOn = On;
    if (!On) {
      AllSessionsDown(C);
      C->CsqRssi = VALUE_UNKNOWN;
      C->Rsrp = VALUE_UNKNOWN;
    }
    C->Jobs |= JOB_REGISTRATION;
  }
  InfoBegin(C, &W, false);
  BuildRadio(C, &W, C->SwRadioOn);
  OpRespond(C, OpStatus(C), &W);
  OpDone(C);
}

static const char *FacilityFor(uint32_t PinType) {
  switch (PinType) {
  case MBIM_PIN_TYPE_PIN1:
    return "SC";
  case MBIM_PIN_TYPE_DEVICE_SIM_PIN:
    return "PS";
  case MBIM_PIN_TYPE_DEVICE_FIRST_SIM_PIN:
    return "PF";
  case MBIM_PIN_TYPE_NETWORK_PIN:
    return "PN";
  case MBIM_PIN_TYPE_NETWORK_SUBSET_PIN:
    return "PU";
  case MBIM_PIN_TYPE_SERVICE_PROVIDER_PIN:
    return "PP";
  case MBIM_PIN_TYPE_CORPORATE_PIN:
    return "PC";
  default:
    return NULL;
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
        OpRespondStatus(C, OpStatus(C));
        OpDone(C);
        return;
      }
    }
    OpIssue(C, STEP_PIN_TAIL + 2U, MbimAtPinRetriesMtk, NULL, 0);
    return;
  case STEP_PIN_TAIL + 2U:
    if (!OpOk(C) || Op->Skipped || !Op->GotLine) {
      OpIssue(C, STEP_PIN_TAIL + 3U, MbimAtPinRetries, NULL, 0);
    } else {
      OpGoto(C, STEP_PIN_TAIL + 3U);
    }
    return;
  default:
    InfoBegin(C, &W, false);
    BuildPinInfo(C, &W);
    OpRespond(C, Op->FinalStatus, &W);
    OpDone(C);
    return;
  }
}

static void RunPin(MBIM_CORE *C, bool Set) {
  MBIM_CORE_OP *Op = &C->Op;
  const MBIM_CORE_COMMAND *Cmd = &Op->Command;
  AT_ARG Args[3];
  if (Op->Step >= STEP_PIN_TAIL) {
    RunPinTail(C, !Set);
    return;
  }
  if (!Set) {
    Op->FinalStatus = MBIM_STATUS_SUCCESS;
    OpGoto(C, STEP_PIN_TAIL);
    return;
  }
  if (Op->Step == 0) {
    memset(Args, 0, sizeof(Args));
    switch (Cmd->P.Pin.Operation) {
    case MBIM_PIN_OPERATION_ENTER:
      Args[0].S = Cmd->P.Pin.Pin;
      Args[1].S = Cmd->P.Pin.NewPin;
      OpIssue(C, 1,
              Cmd->P.Pin.NewPin[0] != '\0' ? MbimAtPinEnterPuk
                                           : MbimAtPinEnter,
              Args, 2);
      return;
    case MBIM_PIN_OPERATION_ENABLE:
    case MBIM_PIN_OPERATION_DISABLE:
      Args[0].S = FacilityFor(Cmd->P.Pin.Type);
      if (Args[0].S == NULL) {
        OpRespondStatus(C, MBIM_STATUS_NO_DEVICE_SUPPORT);
        OpDone(C);
        return;
      }
      Args[1].U = Cmd->P.Pin.Operation == MBIM_PIN_OPERATION_ENABLE ? 1U : 0U;
      Args[2].S = Cmd->P.Pin.Pin;
      OpIssue(C, 1, MbimAtFacilityLock, Args, 3);
      return;
    default:
      Args[0].S = Cmd->P.Pin.Type == MBIM_PIN_TYPE_PIN1   ? "SC"
                  : Cmd->P.Pin.Type == MBIM_PIN_TYPE_PIN2 ? "P2"
                                                          : NULL;
      if (Args[0].S == NULL) {
        OpRespondStatus(C, MBIM_STATUS_NO_DEVICE_SUPPORT);
        OpDone(C);
        return;
      }
      Args[1].S = Cmd->P.Pin.Pin;
      Args[2].S = Cmd->P.Pin.NewPin;
      OpIssue(C, 1, MbimAtPinChange, Args, 3);
      return;
    }
  }
  if (OpOk(C)) {
    Op->FinalStatus = MBIM_STATUS_SUCCESS;
    if (Cmd->P.Pin.Operation == MBIM_PIN_OPERATION_ENTER) {
      C->SubscriberRetries = 0;
      C->Jobs |= JOB_SUBSCRIBER;
    } else if (Cmd->P.Pin.Type == MBIM_PIN_TYPE_PIN1 &&
               Cmd->P.Pin.Operation != MBIM_PIN_OPERATION_CHANGE) {
      C->Pin1Enabled = Cmd->P.Pin.Operation == MBIM_PIN_OPERATION_ENABLE;
      C->Pin1Known = true;
    }
  } else {
    uint32_t Status = OpStatus(C);
    /* A rejected PIN or PUK is a plain failure with updated attempts. */
    Op->FinalStatus = Status == MBIM_STATUS_PIN_REQUIRED
                          ? MBIM_STATUS_FAILURE
                          : Status;
  }
  OpGoto(C, STEP_PIN_TAIL);
}

static void RunPinList(MBIM_CORE *C) {
  AT_ARG Args[1];
  MW W;
  if (C->Op.Step == 0) {
    memset(Args, 0, sizeof(Args));
    Args[0].S = "SC";
    OpIssue(C, 1, MbimAtFacilityQuery, Args, 1);
    return;
  }
  if (!OpOk(C)) {
    OpRespondStatus(C, OpStatus(C));
  } else {
    InfoBegin(C, &W, false);
    BuildPinList(C, &W);
    OpRespond(C, MBIM_STATUS_SUCCESS, &W);
  }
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
      OpRespondStatus(C, OpOk(C) ? MBIM_STATUS_NOT_INITIALIZED : OpStatus(C));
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
  MW W;
  if (C->Op.Step == 0) {
    if (!C->SwRadioOn) {
      OpRespondStatus(C, MBIM_STATUS_RADIO_POWER_OFF);
      OpDone(C);
      return;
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
    OpIssue(C, STEP_REG_TAIL + 1U, MbimAtCeregQuery, NULL, 0);
    return;
  case STEP_REG_TAIL + 1U:
    OpIssue(C, STEP_REG_TAIL + 2U, MbimAtCgregQuery, NULL, 0);
    return;
  case STEP_REG_TAIL + 2U:
    OpIssue(C, STEP_REG_TAIL + 3U, MbimAtCregQuery, NULL, 0);
    return;
  case STEP_REG_TAIL + 3U: {
    uint32_t State;
    uint32_t Class;
    RegistrationNow(C, &State, &Class);
    if (State != MBIM_REGISTER_STATE_HOME &&
        State != MBIM_REGISTER_STATE_ROAMING) {
      C->ProviderId[0] = '\0';
      C->ProviderName[0] = '\0';
      OpIssue(C, STEP_REG_TAIL + 7U, MbimAtCopsQuery, NULL, 0);
      return;
    }
    OpIssue(C, STEP_REG_TAIL + 4U, MbimAtCopsNumeric, NULL, 0);
    return;
  }
  case STEP_REG_TAIL + 4U:
    OpIssue(C, STEP_REG_TAIL + 5U, MbimAtCopsQuery, NULL, 0);
    return;
  case STEP_REG_TAIL + 5U:
    OpIssue(C, STEP_REG_TAIL + 6U, MbimAtCopsLong, NULL, 0);
    return;
  case STEP_REG_TAIL + 6U:
    OpIssue(C, STEP_REG_TAIL + 7U, MbimAtCopsQuery, NULL, 0);
    return;
  default:
    if (Op->HasCommand) {
      InfoBegin(C, &W, false);
      BuildRegistration(C, &W, Op->FinalStatus == MBIM_STATUS_SUCCESS
                                   ? 0U
                                   : Op->Aux);
      OpRespond(C, Op->FinalStatus, &W);
    }
    IndicateNetworkChanges(C, false);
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
      OpIssue(C, 1, MbimAtCopsManual, Args, 1);
    } else {
      OpIssue(C, 1, MbimAtCopsAuto, NULL, 0);
    }
    return;
  }
  Op->FinalStatus = OpStatus(C);
  Op->Aux = NwErrorFromAt(Op->Result, Op->Error);
  OpGoto(C, STEP_REG_TAIL);
}

static void RunPacket(MBIM_CORE *C, bool Set) {
  MBIM_CORE_OP *Op = &C->Op;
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
    memset(Args, 0, sizeof(Args));
    Args[0].U = Op->Command.P.Packet.Action ==
                        MBIM_PACKET_SERVICE_ACTION_ATTACH
                    ? 1U
                    : 0U;
    OpIssue(C, 1, MbimAtAttachSet, Args, 1);
    return;
  case 1:
    Op->FinalStatus = OpStatus(C);
    Op->Aux = NwErrorFromAt(Op->Result, Op->Error);
    if (OpOk(C)) {
      C->AttachState = Op->Command.P.Packet.Action ==
                               MBIM_PACKET_SERVICE_ACTION_ATTACH
                           ? 1U
                           : 0U;
      if (C->AttachState == 0U) {
        AllSessionsDown(C);
      }
    }
    OpGoto(C, STEP_PACKET_TAIL);
    return;
  case STEP_PACKET_TAIL:
    OpIssue(C, STEP_PACKET_TAIL + 1U, MbimAtAttachQuery, NULL, 0);
    return;
  case STEP_PACKET_TAIL + 1U:
    OpIssue(C, STEP_PACKET_TAIL + 2U, MbimAtCeregQuery, NULL, 0);
    return;
  case STEP_PACKET_TAIL + 2U:
    OpIssue(C, STEP_PACKET_TAIL + 3U, MbimAtCgregQuery, NULL, 0);
    return;
  default:
    InfoBegin(C, &W, false);
    BuildPacketService(C, &W, Op->Aux);
    OpRespond(C, Op->FinalStatus, &W);
    C->IndicatedPacketState = PacketStateNow(C);
    OpDone(C);
    return;
  }
}

static void RunSignal(MBIM_CORE *C) {
  MW W;
  switch (C->Op.Step) {
  case 0:
    OpIssue(C, 1, MbimAtSignal, NULL, 0);
    return;
  case 1:
    OpIssue(C, 2, MbimAtSignalExtended, NULL, 0);
    return;
  default:
    if (C->Op.HasCommand) {
      uint32_t Rssi;
      uint32_t Ber;
      InfoBegin(C, &W, false);
      BuildSignal(C, &W);
      OpRespond(C, MBIM_STATUS_SUCCESS, &W);
      SignalNow(C, &Rssi, &Ber);
      C->IndicatedRssi = Rssi;
      C->IndicatedErrorRate = Ber;
    } else {
      SignalEvaluate(C);
    }
    OpDone(C);
    return;
  }
}

static void ConnectArgs(const MBIM_CORE *C, AT_ARG Args[8]) {
  const MBIM_CORE_COMMAND *Cmd = &C->Op.Command;
  memset(Args, 0, sizeof(AT_ARG) * 8U);
  Args[0].U = C->Op.Ip.Cid;
  switch (Cmd->P.Connect.IpType) {
  case MBIM_CONTEXT_IP_TYPE_IPV4:
    Args[1].S = "IP";
    break;
  case MBIM_CONTEXT_IP_TYPE_IPV6:
    Args[1].S = "IPV6";
    break;
  default:
    Args[1].S = "IPV4V6";
    break;
  }
  Args[2].S = Cmd->P.Connect.Apn;
  Args[3].U = Cmd->P.Connect.Auth;
  Args[4].S = Cmd->P.Connect.User;
  Args[5].S = Cmd->P.Connect.Password;
  Args[6].S = "default";
  Args[7].U = 1;
}

static void ConnectFinish(MBIM_CORE *C, uint32_t Status) {
  uint32_t Session = C->Op.Command.P.Connect.SessionId;
  MW W;
  InfoBegin(C, &W, false);
  BuildConnect(C, &W, Session);
  OpRespond(C, Status, &W);
  OpDone(C);
}

static void ConnectFail(MBIM_CORE *C, bool Activated) {
  MBIM_CORE_OP *Op = &C->Op;
  uint32_t Session = Op->Command.P.Connect.SessionId;
  MBIM_CORE_SESSION *S = &C->Sessions[Session];
  AT_ARG Args[8];
  S->NwError = NwErrorFromAt(Op->Result, Op->Error);
  Op->FinalStatus = OpOk(C) ? MBIM_STATUS_FAILURE : OpStatus(C);
  if (Op->FinalStatus == MBIM_STATUS_SUCCESS) {
    Op->FinalStatus = MBIM_STATUS_FAILURE;
  }
  if (Activated) {
    ConnectArgs(C, Args);
    OpIssue(C, 20, MbimAtContextDeactivate, Args, 8);
    return;
  }
  S->State = MBIM_ACTIVATION_STATE_DEACTIVATED;
  ConnectFinish(C, Op->FinalStatus);
}

static void RunConnect(MBIM_CORE *C) {
  MBIM_CORE_OP *Op = &C->Op;
  const MBIM_CORE_COMMAND *Cmd = &Op->Command;
  uint32_t Session = Cmd->P.Connect.SessionId;
  MBIM_CORE_SESSION *S = &C->Sessions[Session];
  AT_ARG Args[8];
  switch (Op->Step) {
  case 0:
    if (S->State == MBIM_ACTIVATION_STATE_ACTIVATED) {
      ConnectFinish(C, MBIM_STATUS_SUCCESS);
      return;
    }
    if (!C->SwRadioOn) {
      S->State = MBIM_ACTIVATION_STATE_DEACTIVATED;
      ConnectFinish(C, MBIM_STATUS_RADIO_POWER_OFF);
      return;
    }
    memset(&Op->Ip, 0, sizeof(Op->Ip));
    Op->Ip.SessionId = Session;
    Op->Ip.Cid = C->Config.CidBase + Session;
    S->State = MBIM_ACTIVATION_STATE_ACTIVATING;
    S->NwError = 0;
    memcpy(S->ContextType, Cmd->P.Connect.ContextType, 16);
    S->IpType = Cmd->P.Connect.IpType;
    ConnectArgs(C, Args);
    OpIssue(C, 1, MbimAtContextDefine, Args, 8);
    return;
  case 1:
    if (!OpOk(C)) {
      ConnectFail(C, false);
      return;
    }
    ConnectArgs(C, Args);
    OpIssue(C, 2,
            Cmd->P.Connect.Auth != 0 ? MbimAtContextAuth
                                     : MbimAtContextAuthNone,
            Args, 8);
    return;
  case 2:
    if (!OpOk(C) && Cmd->P.Connect.Auth != 0) {
      ConnectFail(C, false);
      return;
    }
    ConnectArgs(C, Args);
    OpIssue(C, 3, MbimAtContextActivate, Args, 8);
    return;
  case 3:
    if (!OpOk(C)) {
      ConnectFail(C, false);
      return;
    }
    ConnectArgs(C, Args);
    OpIssue(C, 4, MbimAtDataBind, Args, 8);
    return;
  case 4:
    if (!OpOk(C)) {
      ConnectFail(C, true);
      return;
    }
    ConnectArgs(C, Args);
    OpIssue(C, 5, MbimAtContextReadDynamic, Args, 8);
    return;
  case 5:
    ConnectArgs(C, Args);
    OpIssue(C, 6, MbimAtContextMtu, Args, 8);
    return;
  case 6:
    if (!(Op->Ip.V4.Present || Op->Ip.V6.Present) ||
        (Op->Ip.V4.DnsCount == 0 && Op->Ip.V6.DnsCount == 0)) {
      ConnectArgs(C, Args);
      OpIssue(C, 7, MbimAtContextAddress, Args, 8);
    } else {
      OpGoto(C, 7);
    }
    return;
  case 7:
    if (!Op->Ip.V4.Present && !Op->Ip.V6.Present) {
      Op->Result = AtResultError;
      ConnectFail(C, true);
      return;
    }
    if (Op->Ip.V4.Present && Op->Ip.V4.Mtu == 0) {
      Op->Ip.V4.Mtu = C->Config.DefaultMtu;
    }
    if (Op->Ip.V6.Present && Op->Ip.V6.Mtu == 0) {
      Op->Ip.V6.Mtu = C->Config.DefaultMtu;
    }
    Op->Ip.IpType = Op->Ip.V4.Present && Op->Ip.V6.Present
                        ? MBIM_CONTEXT_IP_TYPE_IPV4V6
                        : (Op->Ip.V4.Present ? MBIM_CONTEXT_IP_TYPE_IPV4
                                             : MBIM_CONTEXT_IP_TYPE_IPV6);
    S->Ip = Op->Ip;
    S->IpType = Op->Ip.IpType;
    S->State = MBIM_ACTIVATION_STATE_ACTIVATED;
    if (C->Io.DataSessionChanged != NULL) {
      C->Io.DataSessionChanged(C->Io.Context, Session, true, &S->Ip);
    }
    ConnectFinish(C, MBIM_STATUS_SUCCESS);
    return;
  default:
    /* Cleanup after a failure past activation. */
    S->State = MBIM_ACTIVATION_STATE_DEACTIVATED;
    ConnectFinish(C, Op->FinalStatus);
    return;
  }
}

static void RunDisconnect(MBIM_CORE *C) {
  MBIM_CORE_OP *Op = &C->Op;
  uint32_t Session = Op->Command.P.Connect.SessionId;
  MBIM_CORE_SESSION *S = &C->Sessions[Session];
  AT_ARG Args[8];
  if (Op->Step == 0) {
    if (S->State != MBIM_ACTIVATION_STATE_ACTIVATED) {
      S->State = MBIM_ACTIVATION_STATE_DEACTIVATED;
      ConnectFinish(C, MBIM_STATUS_CONTEXT_NOT_ACTIVATED);
      return;
    }
    S->State = MBIM_ACTIVATION_STATE_DEACTIVATING;
    Op->Ip.Cid = C->Config.CidBase + Session;
    ConnectArgs(C, Args);
    OpIssue(C, 1, MbimAtContextDeactivate, Args, 8);
    return;
  }
  if (OpOk(C)) {
    S->NwError = 0;
    SessionDown(C, Session, false);
    ConnectFinish(C, MBIM_STATUS_SUCCESS);
  } else {
    S->State = MBIM_ACTIVATION_STATE_ACTIVATED;
    ConnectFinish(C, OpStatus(C));
  }
}

static void RunDeactivateAll(MBIM_CORE *C) {
  MBIM_CORE_OP *Op = &C->Op;
  AT_ARG Args[8];
  if (Op->Step == 1) {
    SessionDown(C, Op->Aux, true);
    Op->Index = Op->Aux + 1U;
  }
  while (Op->Index < C->Config.MaxSessions &&
         C->Sessions[Op->Index].State != MBIM_ACTIVATION_STATE_ACTIVATED) {
    Op->Index++;
  }
  if (Op->Index >= C->Config.MaxSessions) {
    OpDone(C);
    return;
  }
  Op->Aux = Op->Index;
  Op->Ip.Cid = C->Config.CidBase + Op->Index;
  memset(Args, 0, sizeof(Args));
  Args[0].U = Op->Ip.Cid;
  OpIssue(C, 1, MbimAtContextDeactivate, Args, 8);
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
    uint32_t Storage = C->SmsStorageKnown ? MBIM_SMS_STORAGE_INITIALIZED
                                          : MBIM_SMS_STORAGE_NOT_INITIALIZED;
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
    if (Storage == MBIM_SMS_STORAGE_NOT_INITIALIZED &&
        C->ReadyState == MBIM_SUBSCRIBER_READY_INITIALIZED &&
        C->SmsRetries < MBIM_CORE_SUBSCRIBER_RETRIES) {
      C->SmsRetries++;
      C->SmsRetryAt = C->Now + MBIM_CORE_SUBSCRIBER_RETRY_MS;
    } else if (Storage == MBIM_SMS_STORAGE_INITIALIZED) {
      C->SmsRetries = 0;
      C->SmsRetryAt = 0;
    }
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
  C->SmsRecordOverflow = false;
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
    const char *Format = C->Dialect[MbimAtSmsSend].Format;
    memset(Args, 0, sizeof(Args));
    Args[0].U = Op->Command.P.SmsSend.TpduLength;
    Args[1].S = Op->Command.P.SmsSend.Hex;
    Op->SmsReference = 0;
    OpIssuePayload(C, 1, MbimAtSmsSend, Args, 2,
                   FormatUsesArg(Format, '2') ? NULL
                                              : Op->Command.P.SmsSend.Hex);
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

static void RunSmsNew(MBIM_CORE *C) {
  MBIM_CORE_OP *Op = &C->Op;
  AT_ARG Args[1];
  MW W;
  if (Op->Step == 0) {
    uint32_t I;
    if (C->NewSmsCount == 0) {
      OpDone(C);
      return;
    }
    Op->Aux = C->NewSms[0];
    for (I = 1; I < C->NewSmsCount; I++) {
      C->NewSms[I - 1U] = C->NewSms[I];
    }
    C->NewSmsCount--;
    SmsRecordsReset(C);
    memset(Args, 0, sizeof(Args));
    Args[0].U = Op->Aux;
    OpIssue(C, 1, MbimAtSmsReadIndex, Args, 1);
    return;
  }
  if (OpOk(C) && C->SmsRecordCount != 0) {
    InfoBegin(C, &W, true);
    BuildSmsRead(&W, C->SmsRecords, C->SmsRecordCount);
    SendIndication(C, SVC_SMS, MBIM_CID_SMS_READ, &W);
  }
  InfoBegin(C, &W, true);
  BuildSmsStatus(&W, MBIM_SMS_STATUS_FLAG_NEW_MESSAGE, Op->Aux + 1U);
  SendIndication(C, SVC_SMS, MBIM_CID_SMS_MESSAGE_STORE_STATUS, &W);
  if (C->NewSmsCount != 0) {
    C->Jobs |= JOB_SMS_NEW;
  }
  OpDone(C);
}

static void RunOp(MBIM_CORE *C) {
  uint32_t Routine = C->Op.Routine;
  MW W;
  if (OpLostSim(C) ||
      (C->SimAbsent && Routine != RtSubscriber && OpUsesSim(Routine))) {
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
  case RtInit:
    RunInit(C);
    break;
  case RtExternal:
    RunExternal(C);
    break;
  case RtDeviceCaps:
    RunDeviceCaps(C);
    break;
  case RtSubscriber:
    RunSubscriber(C);
    break;
  case RtRadioQuery:
    RunRadio(C, false);
    break;
  case RtRadioSet:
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
  case RtSmsNew:
    RunSmsNew(C);
    break;
  case RtDeactivateAll:
    RunDeactivateAll(C);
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
  return C->ModemState == MbimModemReady && C->InitDone;
}

static void OpAbort(MBIM_CORE *C) {
  MBIM_CORE_OP *Op = &C->Op;
  if (Op->Routine == RtExternal) {
    if (C->ExternalCurrent.Client.Complete != NULL) {
      C->ExternalCurrent.Client.Complete(C->ExternalCurrent.Client.Context,
                                         C->ExternalCurrent.Tag,
                                         AtResultAborted,
                                         AT_ENGINE_NO_ERROR_CODE);
    }
  } else if (Op->HasCommand) {
    SendDone(C, &Op->Command, MBIM_STATUS_FAILURE, NULL);
  }
  if ((Op->Routine == RtConnect || Op->Routine == RtDisconnect) &&
      Op->Command.P.Connect.SessionId < C->Config.MaxSessions) {
    C->Sessions[Op->Command.P.Connect.SessionId].State =
        MBIM_ACTIVATION_STATE_DEACTIVATED;
  }
  OpDone(C);
}

/* Answers a command that needs the modem while the modem is not ready. */
static void AnswerNotReady(MBIM_CORE *C, const MBIM_CORE_COMMAND *Cmd) {
  MW W;
  switch (Cmd->Routine) {
  case RtDeviceCaps:
    InfoBegin(C, &W, false);
    BuildDeviceCaps(C, &W);
    SendDone(C, Cmd, MBIM_STATUS_SUCCESS, &W);
    return;
  case RtSubscriber:
    InfoBegin(C, &W, false);
    BuildSubscriber(C, &W, MBIM_SUBSCRIBER_READY_NOT_INITIALIZED);
    SendDone(C, Cmd, MBIM_STATUS_SUCCESS, &W);
    return;
  case RtRadioSet:
    C->DesiredRadioOn = Cmd->P.Radio.State == MBIM_RADIO_ON;
    InfoBegin(C, &W, false);
    BuildRadio(C, &W, C->DesiredRadioOn);
    SendDone(C, Cmd, MBIM_STATUS_SUCCESS, &W);
    return;
  case RtRadioQuery:
    InfoBegin(C, &W, false);
    BuildRadio(C, &W, C->DesiredRadioOn);
    SendDone(C, Cmd, MBIM_STATUS_SUCCESS, &W);
    return;
  default:
    SendDone(C, Cmd, MBIM_STATUS_NOT_INITIALIZED, NULL);
    return;
  }
}

static bool StartNextOp(MBIM_CORE *C) {
  static const struct {
    uint32_t Job;
    uint32_t Routine;
  } Jobs[] = {{JOB_DEACTIVATE_ALL, RtDeactivateAll},
              {JOB_SUBSCRIBER, RtSubscriber},
              {JOB_SMS_CONFIG, RtSmsConfigQuery},
              {JOB_REGISTRATION, RtRegistration},
              {JOB_SIGNAL, RtSignal},
              {JOB_SMS_NEW, RtSmsNew}};
  size_t I;
  if (C->ModemState == MbimModemReady && C->InitPending &&
      C->Now >= C->InitRetryAt) {
    OpStart(C, RtInit, NULL);
    return true;
  }
  if (C->ExternalCount != 0) {
    C->ExternalCurrent = C->External[C->ExternalHead];
    C->ExternalHead = (C->ExternalHead + 1U) % MBIM_CORE_EXTERNAL_COMMANDS;
    C->ExternalCount--;
    if (!AtReady(C)) {
      if (C->ExternalCurrent.Client.Complete != NULL) {
        C->ExternalCurrent.Client.Complete(
            C->ExternalCurrent.Client.Context, C->ExternalCurrent.Tag,
            AtResultAborted, AT_ENGINE_NO_ERROR_CODE);
      }
      return true;
    }
    OpStart(C, RtExternal, NULL);
    return true;
  }
  if (C->PendingCount != 0) {
    MBIM_CORE_COMMAND Cmd = C->Pending[C->PendingHead];
    C->PendingHead = (C->PendingHead + 1U) % MBIM_CORE_PENDING_COMMANDS;
    C->PendingCount--;
    if (!AtReady(C)) {
      AnswerNotReady(C, &Cmd);
      return true;
    }
    OpStart(C, Cmd.Routine, &Cmd);
    return true;
  }
  if (!AtReady(C)) {
    return false;
  }
  for (I = 0; I < sizeof(Jobs) / sizeof(Jobs[0]); I++) {
    if ((C->Jobs & Jobs[I].Job) != 0) {
      C->Jobs &= ~Jobs[I].Job;
      OpStart(C, Jobs[I].Routine, NULL);
      return true;
    }
  }
  return false;
}

static void Pump(MBIM_CORE *C) {
  uint32_t Round;
  for (Round = 0; Round < 256U; Round++) {
    AtEngineTick(&C->At, C->Now);
    if (C->Op.Routine != RtNone) {
      if (C->Op.InFlight) {
        break;
      }
      if (C->ModemState != MbimModemReady) {
        OpAbort(C);
        continue;
      }
      RunOp(C);
      continue;
    }
    if (!StartNextOp(C)) {
      break;
    }
  }
}

/* ------------------------------------------------------------------ */
/* Host commands                                                       */
/* ------------------------------------------------------------------ */

static bool TidInUse(const MBIM_CORE *C, uint32_t Tid) {
  uint32_t I;
  if (C->Op.Routine != RtNone && C->Op.HasCommand &&
      C->Op.Command.TransactionId == Tid) {
    return true;
  }
  for (I = 0; I < C->PendingCount; I++) {
    if (C->Pending[(C->PendingHead + I) % MBIM_CORE_PENDING_COMMANDS]
            .TransactionId == Tid) {
      return true;
    }
  }
  return false;
}

static void Queue(MBIM_CORE *C, MBIM_CORE_COMMAND *Cmd, uint32_t Routine) {
  Cmd->Routine = Routine;
  Cmd->SimGeneration = C->SimGeneration;
  if (C->PendingCount >= MBIM_CORE_PENDING_COMMANDS) {
    SendDone(C, Cmd, MBIM_STATUS_BUSY, NULL);
    return;
  }
  C->Pending[(C->PendingHead + C->PendingCount) % MBIM_CORE_PENDING_COMMANDS] =
      *Cmd;
  C->PendingCount++;
}

static bool PinTextValid(const char *Pin, bool Required) {
  size_t N = StrLen(Pin, 17);
  if (N == 0) {
    return !Required;
  }
  return N <= 16U && AllDigits(Pin, N);
}

static bool ApnValid(const char *Apn) {
  size_t N = StrLen(Apn, MBIM_ACCESS_STRING_MAX_CHARS + 1U);
  size_t I;
  for (I = 0; I < N; I++) {
    char Ch = Apn[I];
    if (!((Ch >= 'a' && Ch <= 'z') || (Ch >= 'A' && Ch <= 'Z') ||
          IsDigit(Ch) || Ch == '.' || Ch == '-' || Ch == '_')) {
      return false;
    }
  }
  return true;
}

static void HandleSubscribeList(MBIM_CORE *C, const MBIM_CORE_COMMAND *Cmd,
                                const uint8_t *Info, size_t Len) {
  uint32_t Count;
  uint32_t I;
  bool ServiceAll[2] = {false, false};
  uint32_t Mask[2] = {0, 0};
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
    if (UuidEqual(Info + Abs, mUuidBasic)) {
      Service = SVC_BASIC;
    } else if (UuidEqual(Info + Abs, mUuidSms)) {
      Service = SVC_SMS;
    } else {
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
  for (I = 0; I < 2U; I++) {
    C->SubscribeServiceAll[I] = ServiceAll[I];
    C->SubscribeMask[I] = Mask[I];
  }
  InfoBegin(C, &W, false);
  BuildSubscribeList(C, &W);
  SendDone(C, Cmd, MBIM_STATUS_SUCCESS, &W);
}

static void HandleConnectSet(MBIM_CORE *C, MBIM_CORE_COMMAND *Cmd,
                             const uint8_t *Info, size_t Len) {
  uint32_t Session;
  uint32_t Activate;
  uint32_t Auth;
  uint32_t IpType;
  int Rc;
  if (Len < MBIM_SET_CONNECT_FIXED_SIZE || !InU32(Info, Len, 0, &Session) ||
      !InU32(Info, Len, 4, &Activate) || !InU32(Info, Len, 36, &Auth) ||
      !InU32(Info, Len, 40, &IpType) || Session >= C->Config.MaxSessions ||
      Activate > 1U || Auth > MBIM_AUTH_PROTOCOL_MSCHAPV2 ||
      IpType > MBIM_CONTEXT_IP_TYPE_IPV4_AND_IPV6) {
    SendDone(C, Cmd, MBIM_STATUS_INVALID_PARAMETERS, NULL);
    return;
  }
  Cmd->P.Connect.SessionId = Session;
  Cmd->P.Connect.Activate = Activate;
  if (Activate == MBIM_ACTIVATION_COMMAND_DEACTIVATE) {
    Queue(C, Cmd, RtDisconnect);
    return;
  }
  if (Auth == MBIM_AUTH_PROTOCOL_MSCHAPV2) {
    SendDone(C, Cmd, MBIM_STATUS_NO_DEVICE_SUPPORT, NULL);
    return;
  }
  Cmd->P.Connect.Auth = Auth;
  Cmd->P.Connect.IpType = IpType;
  memcpy(Cmd->P.Connect.ContextType, Info + 44, 16);
  Rc = InOlString(Info, Len, 0, 8, Cmd->P.Connect.Apn,
                  sizeof(Cmd->P.Connect.Apn));
  if (Rc == IN_MALFORMED) {
    SendDone(C, Cmd, MBIM_STATUS_INVALID_PARAMETERS, NULL);
    return;
  }
  if (Rc != IN_OK || !ApnValid(Cmd->P.Connect.Apn)) {
    SendDone(C, Cmd, MBIM_STATUS_INVALID_ACCESS_STRING, NULL);
    return;
  }
  Rc = InOlString(Info, Len, 0, 16, Cmd->P.Connect.User,
                  sizeof(Cmd->P.Connect.User));
  if (Rc == IN_OK) {
    Rc = InOlString(Info, Len, 0, 24, Cmd->P.Connect.Password,
                    sizeof(Cmd->P.Connect.Password));
  }
  if (Rc != IN_OK ||
      memchr(Cmd->P.Connect.User, '"', sizeof(Cmd->P.Connect.User)) != NULL ||
      memchr(Cmd->P.Connect.User, '\\', sizeof(Cmd->P.Connect.User)) != NULL ||
      memchr(Cmd->P.Connect.Password, '"', sizeof(Cmd->P.Connect.Password)) !=
          NULL ||
      memchr(Cmd->P.Connect.Password, '\\',
             sizeof(Cmd->P.Connect.Password)) != NULL) {
    SendDone(C, Cmd,
             Rc == IN_MALFORMED ? MBIM_STATUS_INVALID_PARAMETERS
                                : MBIM_STATUS_INVALID_USER_NAME_PWD,
             NULL);
    return;
  }
  Queue(C, Cmd, RtConnect);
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
                      Cmd->P.Pin.Operation == MBIM_PIN_OPERATION_CHANGE)) {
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
    C->SignalInterval = Rd32(Info);
    C->RssiThreshold = Rd32(Info + 4);
    C->ErrorRateThreshold = Rd32(Info + 8);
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
    if (Set) {
      break;
    }
    InfoBegin(C, &W, false);
    BuildProvisioned(C, &W);
    SendDone(C, Cmd, MBIM_STATUS_SUCCESS, &W);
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
    BuildDeviceServices(&W);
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

static void HandleCommand(MBIM_CORE *C, uint32_t Tid, const uint8_t *Payload,
                          size_t Len) {
  MBIM_CORE_COMMAND Cmd;
  const uint8_t *Uuid = Payload;
  uint32_t Cid = Rd32(Payload + 16);
  uint32_t Type = Rd32(Payload + 20);
  uint32_t InfoLen = Rd32(Payload + 24);
  const uint8_t *Info = Payload + MBIM_COMMAND_PAYLOAD_HEADER_SIZE;
  C->Stats.CommandsReceived++;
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
  if (UuidEqual(Uuid, mUuidBasic)) {
    Cmd.Service = SVC_BASIC;
  } else if (UuidEqual(Uuid, mUuidSms)) {
    Cmd.Service = SVC_SMS;
  } else {
    SendDoneRaw(C, Tid, Uuid, Cid, MBIM_STATUS_NO_DEVICE_SUPPORT, NULL);
    return;
  }
  if (Type > MBIM_COMMAND_TYPE_SET) {
    SendDone(C, &Cmd, MBIM_STATUS_INVALID_PARAMETERS, NULL);
    return;
  }
  if (Cmd.Service == SVC_BASIC) {
    HandleBasicConnect(C, &Cmd, Info, InfoLen);
  } else {
    HandleSms(C, &Cmd, Info, InfoLen);
  }
}

static void CloseFunction(MBIM_CORE *C) {
  uint32_t I;
  C->Opened = false;
  C->ReasmActive = false;
  C->PendingCount = 0;
  C->PendingHead = 0;
  if (C->Op.Routine != RtNone) {
    C->Op.HasCommand = false;
  }
  C->OutUsed = 0;
  C->OutFragment = 0;
  for (I = 0; I < C->Config.MaxSessions; I++) {
    if (C->Sessions[I].State == MBIM_ACTIVATION_STATE_ACTIVATED) {
      C->Jobs |= JOB_DEACTIVATE_ALL;
    }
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
  if (Core->Config.CidBase == 0) {
    Core->Config.CidBase = 1;
  }
  if (Core->Config.SignalPollMs == 0) {
    Core->Config.SignalPollMs = 10000;
  }
  memcpy(Core->Dialect, mDialect3gpp, sizeof(Core->Dialect));
  if (Core->Config.MtkDialect) {
    for (I = 0; I < sizeof(mDialectMtk) / sizeof(mDialectMtk[0]); I++) {
      Core->Dialect[mDialectMtk[I].Id] = mDialectMtk[I].Entry;
    }
    Core->RegActIsMtkBitmask = true;
    Core->WaitForModemReadyUrc = true;
  }
  Core->Mct = Core->Config.MaxControlTransfer;
  Core->SubscribeAll = true;
  Core->DesiredRadioOn = true;
  Core->AttachState = ATTACH_UNKNOWN;
  Core->CopsMode = VALUE_UNKNOWN;
  Core->CsqRssi = VALUE_UNKNOWN;
  Core->CsqBer = VALUE_UNKNOWN;
  Core->Rsrp = VALUE_UNKNOWN;
  Core->IndicatedRssi = MBIM_RSSI_UNKNOWN;
  Core->IndicatedErrorRate = MBIM_ERROR_RATE_UNKNOWN;
  Core->IndicatedRegisterState = MBIM_REGISTER_STATE_UNKNOWN;
  Core->IndicatedPacketState = MBIM_PACKET_SERVICE_STATE_UNKNOWN;
  for (I = 0; I < 3U; I++) {
    Core->RegStat[I] = REG_UNKNOWN;
    Core->RegAct[I] = VALUE_UNKNOWN;
  }
  for (I = 0; I < 4U; I++) {
    Core->Retries[I] = MBIM_PIN_ATTEMPTS_UNKNOWN;
  }
  for (I = 0; I < MBIM_CORE_MAX_SESSIONS; I++) {
    Core->Sessions[I].State = MBIM_ACTIVATION_STATE_DEACTIVATED;
  }
  memset(&AtIo, 0, sizeof(AtIo));
  AtIo.Context = Core;
  AtIo.Write = CoreAtWrite;
  AtIo.Line = CoreAtLine;
  AtIo.Complete = CoreAtComplete;
  AtIo.Urc = CoreAtUrc;
  /* AtWrite takes the driver context, not the core. */
  AtEngineInitialize(&Core->At, &AtIo);
}

bool MbimCoreSetAtEntry(MBIM_CORE *Core, MBIM_AT_ID Id, const char *Format,
                        const char *Prefix, uint32_t TimeoutMs) {
  if ((uint32_t)Id >= MbimAtCount ||
      StrLen(Prefix, AT_ENGINE_MAX_PREFIX) >= AT_ENGINE_MAX_PREFIX) {
    return false;
  }
  Core->Dialect[Id].Format = Format;
  Core->Dialect[Id].Prefix = Prefix;
  Core->Dialect[Id].TimeoutMs = TimeoutMs;
  return true;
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
        Core->Opened = true;
        Core->SubscribeAll = true;
        Core->SubscribeServiceAll[0] = Core->SubscribeServiceAll[1] = false;
        Core->SubscribeMask[0] = Core->SubscribeMask[1] = 0;
        SendStatusMessage(Core, MBIM_OPEN_DONE, Tid, MBIM_STATUS_SUCCESS);
        if (Core->InitDone) {
          Core->SignalPollAt = Core->Now + Core->Config.SignalPollMs;
        }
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
  }
  Core->Stats.FragmentsFetched++;
  *More = Core->OutUsed != 0;
  return MbimCoreOk;
}

void MbimCoreAtReceive(MBIM_CORE *Core, const void *Data, size_t Length,
                       uint64_t NowMs) {
  Core->Now = NowMs;
  AtEngineFeed(&Core->At, Data, Length, NowMs);
  Pump(Core);
}

void MbimCoreSetModemState(MBIM_CORE *Core, MBIM_CORE_MODEM_STATE State,
                           uint64_t NowMs) {
  uint32_t Previous = Core->ModemState;
  uint32_t I;
  Core->Now = NowMs;
  if ((uint32_t)State == Previous) {
    Pump(Core);
    return;
  }
  Core->ModemState = (uint32_t)State;
  if (State == MbimModemReady) {
    Core->InitPending = true;
    Core->InitDone = false;
    Core->InitFailures = 0;
    Core->ModemReadyUrc = false;
    Core->InitRetryAt = Core->WaitForModemReadyUrc
                            ? NowMs + MBIM_CORE_MODEM_READY_WAIT_MS
                            : 0;
  } else if (Previous == MbimModemReady) {
    Core->InitPending = false;
    Core->InitDone = false;
    AtEngineReset(&Core->At);
    Core->Jobs = 0;
    ClearSimCache(Core);
    for (I = 0; I < Core->Config.MaxSessions; I++) {
      if (!(Core->Op.Routine == RtConnect &&
            Core->Op.Command.P.Connect.SessionId == I)) {
        SessionDown(Core, I, true);
      }
    }
    Core->Cpin = CpinUnknown;
    Core->SimAbsent = false;
    for (I = 0; I < 3U; I++) {
      Core->RegStat[I] = REG_UNKNOWN;
      Core->RegAct[I] = VALUE_UNKNOWN;
    }
    Core->AttachState = ATTACH_UNKNOWN;
    Core->CsqRssi = VALUE_UNKNOWN;
    Core->Rsrp = VALUE_UNKNOWN;
    if (Core->IndicatedReadyState != MBIM_SUBSCRIBER_READY_NOT_INITIALIZED) {
      IndicateSubscriber(Core);
    }
    Core->ReadyState = MBIM_SUBSCRIBER_READY_NOT_INITIALIZED;
    IndicateNetworkChanges(Core, false);
  }
  Pump(Core);
}

void MbimCoreTick(MBIM_CORE *Core, uint64_t NowMs) {
  Core->Now = NowMs;
  if (Core->ReasmActive && NowMs >= Core->ReasmDeadline) {
    Core->ReasmActive = false;
    FunctionError(Core, Core->ReasmTid, MBIM_ERROR_TIMEOUT_FRAGMENT);
  }
  if (AtReady(Core)) {
    if (Core->Opened && Core->SignalPollAt != 0 &&
        NowMs >= Core->SignalPollAt) {
      Core->Jobs |= JOB_SIGNAL;
      Core->SignalPollAt = NowMs + Core->Config.SignalPollMs;
    }
    if (Core->SubscriberRetryAt != 0 && NowMs >= Core->SubscriberRetryAt) {
      Core->SubscriberRetryAt = 0;
      Core->Jobs |= JOB_SUBSCRIBER;
    }
    if (Core->SmsRetryAt != 0 && NowMs >= Core->SmsRetryAt) {
      Core->SmsRetryAt = 0;
      Core->Jobs |= JOB_SMS_CONFIG;
    }
  }
  Pump(Core);
}

static uint64_t Earlier(uint64_t A, uint64_t B) { return A < B ? A : B; }

uint64_t MbimCoreNextDeadline(const MBIM_CORE *Core) {
  uint64_t Next = AtEngineNextDeadline(&Core->At);
  if (Core->ReasmActive) {
    Next = Earlier(Next, Core->ReasmDeadline);
  }
  if (Core->ModemState == MbimModemReady && Core->InitPending &&
      Core->Op.Routine == RtNone) {
    Next = Earlier(Next, Core->InitRetryAt);
  }
  if (AtReady(Core)) {
    if (Core->Opened && Core->SignalPollAt != 0) {
      Next = Earlier(Next, Core->SignalPollAt);
    }
    if (Core->SubscriberRetryAt != 0) {
      Next = Earlier(Next, Core->SubscriberRetryAt);
    }
    if (Core->SmsRetryAt != 0) {
      Next = Earlier(Next, Core->SmsRetryAt);
    }
  }
  return Next;
}

MBIM_CORE_RESULT MbimCoreSubmitAt(MBIM_CORE *Core, const char *Text,
                                  const char *Prefix, const char *Payload,
                                  uint32_t TimeoutMs, uint32_t Tag,
                                  const MBIM_CORE_AT_CLIENT *Client,
                                  uint64_t NowMs) {
  MBIM_CORE_EXTERNAL *X;
  size_t TextLen = StrLen(Text, AT_ENGINE_MAX_COMMAND);
  size_t PrefixLen = StrLen(Prefix, AT_ENGINE_MAX_PREFIX);
  size_t PayloadLen = StrLen(Payload, AT_ENGINE_MAX_PAYLOAD);
  Core->Now = NowMs;
  if (TextLen == 0 || TextLen + 1U >= AT_ENGINE_MAX_COMMAND ||
      PrefixLen >= AT_ENGINE_MAX_PREFIX ||
      PayloadLen + 1U >= AT_ENGINE_MAX_PAYLOAD || Client == NULL) {
    return MbimCoreInvalid;
  }
  if (Core->ExternalCount >= MBIM_CORE_EXTERNAL_COMMANDS) {
    return MbimCoreBufferTooSmall;
  }
  X = &Core->External[(Core->ExternalHead + Core->ExternalCount) %
                      MBIM_CORE_EXTERNAL_COMMANDS];
  memset(X, 0, sizeof(*X));
  X->Client = *Client;
  X->Tag = Tag;
  X->TimeoutMs = TimeoutMs != 0 ? TimeoutMs : 5000U;
  StrSet(X->Text, sizeof(X->Text), Text, TextLen);
  StrSet(X->Prefix, sizeof(X->Prefix), Prefix, PrefixLen);
  StrSet(X->Payload, sizeof(X->Payload), Payload, PayloadLen);
  Core->ExternalCount++;
  Pump(Core);
  return MbimCoreOk;
}

void MbimCoreSetUrcHook(MBIM_CORE *Core, MBIM_CORE_URC_HOOK Hook,
                        void *Context) {
  Core->UrcHook = Hook;
  Core->UrcHookContext = Context;
}

void MbimCoreGetSnapshot(const MBIM_CORE *Core, MBIM_CORE_SNAPSHOT *Snapshot) {
  uint32_t State;
  uint32_t Class;
  uint32_t I;
  *Snapshot = Core->Stats;
  RegistrationNow(Core, &State, &Class);
  Snapshot->ModemState = Core->ModemState;
  Snapshot->Opened = Core->Opened ? 1U : 0U;
  Snapshot->InitDone = Core->InitDone ? 1U : 0U;
  Snapshot->ReadyState = Core->ReadyState;
  Snapshot->RegisterState = State;
  Snapshot->PacketState = PacketStateNow(Core);
  Snapshot->RadioOn = Core->SwRadioOn ? 1U : 0U;
  Snapshot->SessionsUp = 0;
  for (I = 0; I < Core->Config.MaxSessions; I++) {
    if (Core->Sessions[I].State == MBIM_ACTIVATION_STATE_ACTIVATED) {
      Snapshot->SessionsUp++;
    }
  }
}
