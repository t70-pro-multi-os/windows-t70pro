/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Runs MbimCore against the dialogue of the stock modem: the commands, their
 * order and the shape of the answers are those of gsm0710muxd and
 * libmtk-ril.so in vendor.img; what the host sees follows MBIM 1.0 and the
 * WWAN pages of the WDK.
 */
#include "../MbimCore.h"
#include "../MbimProtocol.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define OK "OK\r\n"
#define IMEI "490154203237518"
#define INFO MBIM_COMMAND_DONE_HEADER_SIZE
#define PARAMETERS(Apn, Number, Type, Ip, Auth)                                                    \
  "AT+EAPNSET=\"" Apn "\"," Number ",\"type=" Type ";protocol=" Ip ";roaming_protocol=" Ip         \
  ";authtype=" Auth ";carrier_enabled=1;max_conns=0;max_conns_time=0;wait_time=0;"                 \
  "bearer_bitmask=2147352575;inactive_timer=0\""

static MBIM_CORE Core;
static uint64_t Now;
static uint32_t Tid;
static uint8_t Message[4096];
static struct {
  unsigned Writes, RejectWrites, Urcs, Completions, LinkUp, LinkDown, Available;
  AT_RESULT Result;
  uint32_t Session;
  MBIM_CORE_IP_INFO Ip;
  char LastAt[AT_ENGINE_MAX_COMMAND];
} Port;

static bool Write(void *Context, const uint8_t *Data, size_t Bytes) {
  assert(Context == &Port && Bytes > 1 && Bytes <= sizeof(Port.LastAt) && Data[Bytes - 1] == '\r');
  assert(!Port.LastAt[0]); /* one command at a time */
  if (Port.RejectWrites) {
    --Port.RejectWrites;
    return false;
  }
  memcpy(Port.LastAt, Data, Bytes - 1);
  Port.LastAt[Bytes - 1] = 0;
  ++Port.Writes;
  return true;
}

static void Available(void *Context) {
  assert(Context == &Port);
  ++Port.Available;
}

static void Session(void *Context, uint32_t Id, bool Up, const MBIM_CORE_IP_INFO *Ip) {
  assert(Context == &Port && Up == (Ip != NULL));
  Port.Session = Id;
  if (Up) Port.Ip = *Ip;
  ++*(Up ? &Port.LinkUp : &Port.LinkDown);
}

static void Statistics(void *Context, MBIM_CORE_PACKET_STATS *Stats) {
  assert(Context == &Port);
  Stats->InPackets = 0x100000002ULL;
  Stats->OutDiscards = 7;
}

static void Urc(void *Context, const char *Line, size_t Length, const char *Pdu, size_t PduBytes) {
  assert(Context == &Port && !Pdu && PduBytes == 0);
  assert(Length == 10 && !memcmp(Line, "NO CARRIER", Length));
  ++Port.Urcs;
}

static void Complete(void *Context, uint32_t Tag, AT_RESULT Result, uint32_t Error, uint32_t Flags) {
  assert(Context == &Port && Tag == 17 && Error == AT_ENGINE_NO_ERROR_CODE && Flags == 0);
  ++Port.Completions;
  Port.Result = Result;
}

static void CheckAt(void) {
  AT_ENGINE Engine;
  const AT_ENGINE_IO At = {.Context = &Port, .Write = Write, .Urc = Urc, .Complete = Complete};
  const uint8_t Lost[] = "NO CARRIER\r\n";
  memset(&Port, 0, sizeof(Port));
  AtEngineInitialize(&Engine, &At);
  assert(AtEngineSubmit(&Engine, "AT+CEREG?", "+CEREG", NULL, 1000, 17, 3) == AtSubmitOk);
  AtEngineFeed(&Engine, Lost, sizeof(Lost) - 1, 4);
  assert(Engine.Active && Port.Urcs == 1 && Port.Completions == 0);
  AtEngineFeed(&Engine, (const uint8_t *)OK, 4, 5);
  assert(Port.Completions == 1 && Port.Result == AtResultOk && AtEngineIdle(&Engine));
  Port.LastAt[0] = 0;
  assert(AtEngineSubmit(&Engine, "ata", NULL, NULL, 1000, 17, 6) == AtSubmitOk);
  AtEngineFeed(&Engine, Lost, sizeof(Lost) - 1, 7);
  assert(Port.Completions == 2 && Port.Result == AtResultNoCarrier && Port.Urcs == 1);
}

static void CheckAtRetryAndDrain(void) {
  AT_ENGINE Engine;
  const AT_ENGINE_IO Io = {.Context = &Port, .Write = Write, .Complete = Complete};
  memset(&Port, 0, sizeof(Port));
  AtEngineInitialize(&Engine, &Io);
  Port.RejectWrites = 2;
  assert(AtEngineSubmit(&Engine, "AT", NULL, NULL, 1000, 17, 10) == AtSubmitOk);
  assert(AtEngineNextDeadline(&Engine) == 20 && !Port.Writes && !Port.Completions);
  AtEngineTick(&Engine, 19);
  assert(Port.RejectWrites == 1);
  AtEngineTick(&Engine, 20);
  AtEngineFeed(&Engine, (const uint8_t *)OK, sizeof(OK) - 1, 21);
  assert(AtEngineNextDeadline(&Engine) == 30 && !Port.Writes && !Port.Completions);
  AtEngineTick(&Engine, 30);
  assert(Port.Writes == 1 && Engine.Stats.CommandsSent == 1 && Engine.Deadline == 1030);
  Port.LastAt[0] = '\0';
  AtEngineFeed(&Engine, (const uint8_t *)OK, sizeof(OK) - 1, 31);
  assert(Port.Completions == 1 && Port.Result == AtResultOk && AtEngineIdle(&Engine));

  Port.RejectWrites = 4;
  assert(AtEngineSubmit(&Engine, "AT", NULL, NULL, 1000, 17, 40) == AtSubmitOk);
  for (uint64_t At = 50; At <= 70; At += 10) AtEngineTick(&Engine, At);
  assert(Port.Writes == 1 && Port.Completions == 2 && Port.Result == AtResultIoError);
  assert(AtEngineIdle(&Engine) && AtEngineNextDeadline(&Engine) == UINT64_MAX);

  assert(AtEngineSubmit(&Engine, "AT", NULL, NULL, 100, 17, 80) == AtSubmitOk);
  assert(AtEngineSubmit(&Engine, "ATE0", NULL, NULL, 1000, 17, 81) == AtSubmitOk);
  Port.LastAt[0] = '\0';
  AtEngineTick(&Engine, 180);
  assert(Port.Completions == 3 && Port.Result == AtResultTimeout && Engine.Draining);
  const uint8_t Late[] = OK OK;
  AtEngineFeed(&Engine, Late, sizeof(Late) - 1, 181);
  assert(Port.Completions == 3 && strcmp(Port.LastAt, "ATE0") == 0);
  Port.LastAt[0] = '\0';
  AtEngineFeed(&Engine, (const uint8_t *)OK, sizeof(OK) - 1, 182);
  assert(Port.Completions == 4 && Port.Result == AtResultOk && AtEngineIdle(&Engine));
}

static void Initialize(void);

static void CheckDeadlines(void) {
  Initialize();
  assert(MbimCoreNextDeadline(&Core) == UINT64_MAX);

  MbimCoreSetModemState(&Core, MbimModemReady, Core.Now);
  assert(Core.InitPending && MbimCoreNextDeadline(&Core) == Core.InitAt);
  Core.InitPending = false;

  const uint64_t Base = Core.Now;
  Core.ReasmActive = true;
  Core.ReasmDeadline = Base + 500U;
  Core.SubscriberAt = Base + 200U;
  Core.SignalAt = Base + 300U;
  assert(MbimCoreNextDeadline(&Core) == Base + 200U);
  Core.SubscriberAt = 0;
  assert(MbimCoreNextDeadline(&Core) == Base + 300U);
  Core.SignalAt = 0;
  assert(MbimCoreNextDeadline(&Core) == Base + 500U);
  Core.ReasmDeadline = Base;
  assert(MbimCoreNextDeadline(&Core) == 0);
  Core.ReasmActive = false;
  Core.ReasmDeadline = Base + 500U;
  Core.SubscriberAt = Base - 1U;
  Core.SignalAt = Base + 300U;
  assert(MbimCoreNextDeadline(&Core) == 0);
  Core.SubscriberAt = 0;
  Core.SignalAt = 0;
  Core.ReasmDeadline = 0;

  Core.Op.Routine = 1U;
  Core.Op.InFlight = false;
  Core.Op.WaitUntil = Base + 125U;
  assert(MbimCoreNextDeadline(&Core) == Base + 125U);
  Core.Op.WaitUntil = Base - 1U;
  assert(MbimCoreNextDeadline(&Core) == 0);
  Core.Op.WaitUntil = 0;
  assert(MbimCoreNextDeadline(&Core) == 0);

  /* An in-flight AT command is woken by its exact timeout. A stale
   * operation wait must not turn that response wait into a busy loop. */
  Core.Op.InFlight = true;
  Core.At.Active = true;
  Core.At.PendingFailure = false;
  Core.At.Deadline = Base + 75U;
  assert(MbimCoreNextDeadline(&Core) == Base + 75U);
  Core.At.PendingFailure = true;
  assert(MbimCoreNextDeadline(&Core) == 0);
  Core.At.PendingFailure = false;
  Core.At.Active = false;
  Core.At.Draining = true;
  Core.At.DrainUntil = Base + 90U;
  assert(MbimCoreNextDeadline(&Core) == Base + 90U);
  Core.At.Draining = false;
  assert(MbimCoreNextDeadline(&Core) == UINT64_MAX);
}

/* ---- host side ---- */

static void Put32(uint8_t *P, uint32_t V) {
  for (unsigned I = 0; I < 4; ++I) P[I] = (uint8_t)(V >> (8U * I));
}

static uint32_t Get32(const uint8_t *P) {
  return P[0] | (uint32_t)P[1] << 8 | (uint32_t)P[2] << 16 | (uint32_t)P[3] << 24;
}

static void Submit(uint32_t Type, uint8_t *Request, size_t Bytes) {
  Put32(Request, Type);
  Put32(Request + 4, (uint32_t)Bytes);
  Put32(Request + 8, ++Tid);
  assert(MbimCoreSubmitFragment(&Core, Request, Bytes, ++Now) == MbimCoreOk);
}

static void Command(const uint8_t *Service, uint32_t Cid, uint32_t Type, const void *Info,
                    size_t Bytes) {
  uint8_t Request[1024] = {0};
  Put32(Request + 12, 1);
  memcpy(Request + 20, Service, 16);
  Put32(Request + 36, Cid);
  Put32(Request + 40, Type);
  Put32(Request + 44, (uint32_t)Bytes);
  if (Bytes) memcpy(Request + MBIM_COMMAND_MSG_HEADER_SIZE, Info, Bytes);
  Submit(MBIM_COMMAND_MSG, Request, MBIM_COMMAND_MSG_HEADER_SIZE + Bytes);
}

static const uint8_t Basic[16] = MBIM_UUID_BASIC_CONNECT_BYTES;
static const uint8_t Sms[16] = MBIM_UUID_SMS_BYTES;
static const uint8_t Extensions[16] = MBIM_UUID_BASIC_CONNECT_EXTENSIONS_BYTES;

static void Query(uint32_t Cid) { Command(Basic, Cid, MBIM_COMMAND_TYPE_QUERY, NULL, 0); }

static void Set(uint32_t Cid, const uint32_t *Values, size_t Count) {
  uint8_t Info[32];
  for (size_t I = 0; I < Count; ++I) Put32(Info + I * 4, Values[I]);
  Command(Basic, Cid, MBIM_COMMAND_TYPE_SET, Info, Count * 4);
}

static void Open(void) {
  uint8_t Request[MBIM_OPEN_MSG_SIZE] = {0};
  Put32(Request + 12, sizeof(Message));
  Submit(MBIM_OPEN_MSG, Request, sizeof(Request));
}

static bool Fetch(void) {
  size_t Bytes;
  bool More;
  if (MbimCoreFetchResponse(&Core, Message, sizeof(Message), &Bytes, &More) != MbimCoreOk) return false;
  assert(Get32(Message + 4) == Bytes);
  return true;
}

/* The answer to the last request; NULL while there is none. */
static const uint8_t *Answer(uint32_t Status) {
  while (Fetch()) {
    if (Get32(Message) == MBIM_COMMAND_DONE && Get32(Message + 8) == Tid) {
      assert(Get32(Message + 40) == Status);
      return Message + INFO;
    }
  }
  return NULL;
}

static const uint8_t *AnswerTransaction(uint32_t RequestedTid, uint32_t Status) {
  const uint32_t PreviousTid = Tid;
  Tid = RequestedTid;
  const uint8_t *Result = Answer(Status);
  Tid = PreviousTid;
  return Result;
}

/* The next indication; NULL when none is waiting. */
static const uint8_t *Indication(uint32_t Cid) {
  while (Fetch())
    if (Get32(Message) == MBIM_INDICATE_STATUS_MSG && Get32(Message + 36) == Cid)
      return Message + MBIM_INDICATE_STATUS_HEADER_SIZE;
  return NULL;
}

static void Discard(void) {
  while (Fetch()) {
  }
}

static bool TextIs(const uint8_t *Info, size_t Ol, const char *Text) {
  const uint32_t Offset = Get32(Info + Ol), Size = Get32(Info + Ol + 4);
  if (Size != 2 * strlen(Text)) return false;
  for (size_t I = 0; Text[I]; ++I)
    if (Info[Offset + 2 * I] != (uint8_t)Text[I] || Info[Offset + 2 * I + 1]) return false;
  return true;
}

/* Text at End of the structure at Base, named by the pair at Ol; the new end. */
static size_t PutText(uint8_t *Base, size_t Ol, size_t End, const char *Text) {
  const size_t Length = strlen(Text);
  if (!Length) return End;
  Put32(Base + Ol, (uint32_t)End);
  Put32(Base + Ol + 4, (uint32_t)(2 * Length));
  for (size_t I = 0; I < Length; ++I) Base[End + 2 * I] = (uint8_t)Text[I];
  return (End + 2 * Length + 3) & ~(size_t)3;
}

static void Connect(uint32_t Id, uint32_t Activate, const uint8_t *Type, const char *Apn,
                    const char *User, const char *Password, uint32_t Auth, uint32_t Ip) {
  uint8_t Info[640] = {0};
  size_t End = PutText(Info, 8, MBIM_SET_CONNECT_FIXED_SIZE, Apn);
  End = PutText(Info, 16, End, User);
  End = PutText(Info, 24, End, Password);
  Put32(Info, Id);
  Put32(Info + 4, Activate);
  Put32(Info + 36, Auth);
  Put32(Info + 40, Ip);
  memcpy(Info + 44, Type, 16);
  Command(Basic, MBIM_CID_CONNECT, MBIM_COMMAND_TYPE_SET, Info, End);
}

static const uint8_t Internet[16] = MBIM_CONTEXT_TYPE_INTERNET_BYTES;

static void Activate(uint32_t Id) {
  Connect(Id, MBIM_ACTIVATION_COMMAND_ACTIVATE, Internet, "internet", "", "",
          MBIM_AUTH_PROTOCOL_NONE, MBIM_CONTEXT_IP_TYPE_DEFAULT);
}

static void Deactivate(uint32_t Id) {
  Connect(Id, MBIM_ACTIVATION_COMMAND_DEACTIVATE, Internet, "", "", "", 0, 0);
}

/* ---- modem side ---- */

static void Modem(const char *Text) { MbimCoreAtReceive(&Core, Text, strlen(Text), ++Now); }

static void Tick(uint32_t Ms) { MbimCoreTick(&Core, Now += Ms); }

static void Expect(const char *Text, const char *Reply) {
  if (strcmp(Port.LastAt, Text)) {
    fprintf(stderr, "expected %s\ngot      %s\n", Text, Port.LastAt);
    abort();
  }
  Port.LastAt[0] = 0;
  Modem(Reply);
}

static void Idle(void) { Expect("", ""); }

static MBIM_CORE_CONFIG Config = {
    .MaxControlTransfer = sizeof(Message), .MaxSessions = 4, .DefaultMtu = 1500, .HardwareInfo = "HW"};

static void Initialize(void) {
  const MBIM_CORE_IO Io = {&Port, Write, Available, Session, Statistics};
  memset(&Port, 0, sizeof(Port));
  Now = 1000;
  MbimCoreInitialize(&Core, &Config, &Io);
  MbimCoreSetModemState(&Core, MbimModemBooting, Now);
  Open();
}

static void Handshake(void) {
  Expect("AT", OK);
  Expect("ATZ", OK);
  Expect("ATE0Q0V1", OK);
  Expect("AT+CMEE=1", OK);
  Expect("AT+CGSN", IMEI "\r\n" OK);
  Expect("AT+CGMR", "MOLY.LR12A.R3\r\n" OK);
}

static void Settings(void) {
  static const char *const Commands[] = {
      "AT+CMER=1,0,0,2,0", "AT+ESIMS=1",    "AT+ESADM=3",  "AT+EBOOT=0", "AT+EFUN=0",
      "AT+EREG=3",         "AT+EGREG=3",    "AT+CGEREP=1,0", "AT+EIAREG=1", "AT+ECSQ=1",
      "AT+EDALLOW=1",      "AT+EDALLOW=2,1", "AT+ECNCFG=1,1,,0",
      "AT+CLIP=1",         "AT+CIREG=2"};
  for (size_t I = 0; I < sizeof(Commands) / sizeof(Commands[0]); ++I) Expect(Commands[I], OK);
  Expect(Config.RadioOff ? "AT+EFUN=0" : "AT+EFUN=1", OK);
  Expect("AT+CFUN?", Config.RadioOff ? "+CFUN: 4\r\n" OK : "+CFUN: 1\r\n" OK);
}

static void Subscriber(void) {
  Expect("AT+CPIN?", "+CPIN: READY\r\n" OK);
  Expect("AT+CIMI", "001010000000001\r\n" OK);
  Expect("AT+ICCID?", "+ICCID: 8901000000000000001F\r\n" OK);
  Expect("AT+CNUM", OK);
}

/* What lets the modem attach to LTE; "" has the network choose. */
static void AttachDefault(void) { Expect("AT+EIAAPN=\"\",0", OK); }

static void SmsSetup(void) {
  Expect("AT+CMGF=0", OK);
  Expect("AT+CNMI=1,1,0,0,1", OK);
  Expect("AT+CPMS=\"SM\",\"SM\",\"SM\"", "+CPMS: 1,10,1,10,1,10\r\n" OK);
  Expect("AT+CPMS?", "+CPMS: \"SM\",1,10,\"SM\",1,10,\"SM\",1,10\r\n" OK);
  Expect("AT+CSCA?", "+CSCA: \"+15550100\",145\r\n" OK);
}

static void ImsQuery(void) { Expect("AT+CIREG?", "+CIREG: 2,0,0\r\n" OK); }

static void Operator(void) {
  Expect("AT+COPS=3,2", OK);
  Expect("AT+COPS?", "+COPS: 0,2,\"00101\",7\r\n" OK);
  Expect("AT+COPS=3,0", OK);
  Expect("AT+COPS?", "+COPS: 0,0,\"Test Network\",7\r\n" OK);
}

static void Registration(void) {
  Expect("AT+EGREG?", "+EGREG: 3,1,\"1234\",\"01234567\",4096,\"00\",0,0\r\n" OK);
  Expect("AT+EREG?", "+EREG: 3,1,\"1234\",\"01234567\",4096,0,0\r\n" OK);
  Operator();
}

/* An open function on a modem that is registered for LTE. */
static void Start(void) {
  Initialize();
  Modem("+EIND: 128\r\n");
  Idle();
  MbimCoreSetModemState(&Core, MbimModemReady, ++Now);
  Handshake();
  Settings();
  Subscriber();
  AttachDefault();
  Registration();
  SmsSetup();
  ImsQuery();
  Expect("AT+ECSQ", "+ECSQ: 21,99,-284,1,1,-40,-360,4096,1,3\r\n" OK);
  Idle();
}

/* ---- cases ---- */

static void CheckFragments(void) {
  static uint8_t Reference[1024], Part[1024];
  size_t Full, Bytes, Offset = MBIM_FRAGMENTED_HEADER_SIZE;
  uint32_t Total = 0, Index = 0;
  bool More;
  for (unsigned Pass = 0; Pass < 2; ++Pass) {
    Initialize();
    Discard();
    Query(MBIM_CID_DEVICE_SERVICES);
    if (Pass) break;
    assert(MbimCoreFetchResponse(&Core, Reference, sizeof(Reference), &Full, &More) == MbimCoreOk);
    assert(!More && Get32(Reference) == MBIM_COMMAND_DONE && Get32(Reference + 40) == MBIM_STATUS_SUCCESS);
    assert(Full > 100 && Get32(Reference + 12) == 1);
  }
  do {
    const size_t Capacity = Index ? sizeof(Part) : 64U;
    assert(MbimCoreFetchResponse(&Core, Part, Capacity, &Bytes, &More) == MbimCoreOk);
    assert(Get32(Part) == MBIM_COMMAND_DONE && Get32(Part + 4) == Bytes && Get32(Part + 8) == Tid);
    if (!Index) Total = Get32(Part + 12);
    assert(Total > 1 && Get32(Part + 12) == Total && Get32(Part + 16) == Index);
    assert(Bytes > MBIM_FRAGMENTED_HEADER_SIZE);
    const size_t Chunk = Bytes - MBIM_FRAGMENTED_HEADER_SIZE;
    assert(Offset + Chunk <= Full && !memcmp(Reference + Offset, Part + MBIM_FRAGMENTED_HEADER_SIZE, Chunk));
    Offset += Chunk;
    if (++Index == 1) {
      assert(MbimCoreFetchResponse(&Core, Part, 21, &Bytes, &More) == MbimCoreBufferTooSmall);
      assert(Bytes == 0 && More);
    }
  } while (More);
  assert(Index == Total && Offset == Full);
}

/* The network adapter exists only when DEVICE_CAPS is answered within the
   10 s of MbbCx.sys, and is named after the IMEI. */
static void CheckDeviceCaps(void) {
  const uint8_t *Info;
  Initialize();
  Query(MBIM_CID_DEVICE_CAPS);
  assert(MbimCoreNextDeadline(&Core) == Core.Pending[0].DueMs);
  assert(!Answer(MBIM_STATUS_SUCCESS));
  Query(MBIM_CID_SUBSCRIBER_READY_STATUS); /* overtakes it */
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info) == MBIM_SUBSCRIBER_READY_NOT_INITIALIZED);
  Modem("+EIND: 128\r\n");
  MbimCoreSetModemState(&Core, MbimModemReady, ++Now);
  assert(Core.InitPending && Core.Op.InFlight && MbimCoreNextDeadline(&Core) > Now);
  --Tid;
  Handshake();
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && TextIs(Info, 40, IMEI) && TextIs(Info, 48, "MOLY.LR12A.R3") && TextIs(Info, 56, "HW"));
  assert(Get32(Info + 28) == 4 && !Core.InitDone);

  /* A verified identifier is enough when optional CGMR fails. In
     particular, DEVICE_CAPS must not wait on the subsequent radio setup. */
  Initialize();
  Query(MBIM_CID_DEVICE_CAPS);
  Modem("+EIND: 128\r\n");
  MbimCoreSetModemState(&Core, MbimModemReady, ++Now);
  Expect("AT", OK);
  Expect("ATZ", OK);
  Expect("ATE0Q0V1", OK);
  Expect("AT+CMEE=1", OK);
  Expect("AT+CGSN", "+CGSN: \"" IMEI "\"\r\n" OK);
  assert(!Answer(MBIM_STATUS_SUCCESS));
  Expect("AT+CGMR", "ERROR\r\n");
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && TextIs(Info, 40, IMEI) && TextIs(Info, 48, "") && !Core.InitDone);

  MBIM_CORE_SNAPSHOT Snapshot;
  MbimCoreSetModemState(&Core, MbimModemFailed, ++Now);
  MbimCoreGetSnapshot(&Core, &Snapshot);
  assert(Snapshot.LastInitAtId == MbimAtEventIndicators &&
         Snapshot.InitFlags == (MbimInitReadyUrc | MbimInitDeviceIdRead | MbimInitFirmwareQueryDone));
  MbimCoreSetModemState(&Core, MbimModemBooting, ++Now);
  MbimCoreGetSnapshot(&Core, &Snapshot);
  assert(!Snapshot.InitFlags && !Snapshot.LastInitAtId);

  Initialize(); /* a modem that never comes up */
  Query(MBIM_CID_DEVICE_CAPS);
  const uint64_t Asked = Now;
  Tick(MBIM_CORE_CAPS_WAIT_MS - 1);
  assert(!Answer(MBIM_STATUS_SUCCESS));
  Tick(1);
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && TextIs(Info, 40, "") && Now - Asked < 10000);
  MbimCoreGetSnapshot(&Core, &Snapshot);
  assert(Snapshot.InitFlags == MbimInitCapsDeadline && Snapshot.LastInitAtId == MbimAtNone);

  Initialize(); /* and one whose start failed */
  Query(MBIM_CID_DEVICE_CAPS);
  Discard();
  MbimCoreSetModemState(&Core, MbimModemFailed, ++Now);
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && TextIs(Info, 40, ""));
  Query(MBIM_CID_SUBSCRIBER_READY_STATUS);
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info) == MBIM_SUBSCRIBER_READY_FAILURE);
}

/* start_muxer: "AT" goes out 10 s after a start without "+EIND: 128", twice
   with 5 s each, and the handshake starts over when nothing answers. */
static void CheckSilentModem(void) {
  MBIM_CORE_SNAPSHOT Snapshot;
  Initialize();
  MbimCoreSetModemState(&Core, MbimModemReady, ++Now);
  Tick(MBIM_CORE_MODEM_READY_WAIT_MS - 1);
  Idle();
  Tick(1);
  Expect("AT", "");
  Tick(5000);
  Tick(AT_ENGINE_DRAIN_MS);
  Expect("AT", "");
  Tick(5000);
  Tick(AT_ENGINE_DRAIN_MS);
  Idle();
  MbimCoreGetSnapshot(&Core, &Snapshot);
  assert(Snapshot.ModemState == MbimModemReady && !Snapshot.InitDone && Snapshot.InitFailures == 1 &&
         Snapshot.AtTimeouts == 2 && Snapshot.FailedAtId == MbimAtSync &&
         Snapshot.FailedAtResult == AtResultTimeout);
  Modem("+EIND: 128\r\n");
  Handshake();
  Settings();
  Expect("AT+CPIN?", OK);
}

static void CheckStart(void) {
  const uint8_t *Info;
  Start();
  assert(Core.Stats.InitElapsedMs > 0);
  assert(Core.Stats.SubscriberElapsedMs > Core.Stats.InitElapsedMs);
  assert(Core.Stats.RegistrationElapsedMs > Core.Stats.SubscriberElapsedMs);
  Info = Indication(MBIM_CID_RADIO_STATE);
  assert(Info && Get32(Info + 4) == MBIM_RADIO_ON);
  Info = Indication(MBIM_CID_SUBSCRIBER_READY_STATUS);
  assert(Info && Get32(Info) == MBIM_SUBSCRIBER_READY_INITIALIZED && TextIs(Info, 4, "001010000000001") &&
         TextIs(Info, 12, "8901000000000000001"));
  Info = Indication(MBIM_CID_REGISTER_STATE);
  assert(Info && Get32(Info + 4) == MBIM_REGISTER_STATE_HOME && Get32(Info + 12) == MBIM_DATA_CLASS_LTE &&
         TextIs(Info, 20, "00101") && TextIs(Info, 28, "Test Network"));
  Info = Indication(MBIM_CID_PACKET_SERVICE);
  assert(Info && Get32(Info + 4) == MBIM_PACKET_SERVICE_STATE_ATTACHED && Get32(Info + 8) == MBIM_DATA_CLASS_LTE);
  Info = Indication(MBIM_CID_LTE_ATTACH_STATUS);
  assert(Info && !memcmp(Message + 20, Extensions, 16) && Get32(Info) == MBIM_LTE_ATTACH_STATE_ATTACHED &&
         TextIs(Info, 8, ""));
  Info = Indication(MBIM_CID_SIGNAL_STATE);
  assert(Info && Get32(Info) == 21 && Get32(Info + 4) == MBIM_ERROR_RATE_UNKNOWN);
  assert(!Fetch());

  Query(MBIM_CID_PACKET_STATISTICS);
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info + 16) == 2 && Get32(Info + 20) == 1 && Get32(Info + 44) == 7);
  Query(MBIM_CID_PROVISIONED_CONTEXTS);
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info) == 0);
}

/* handleGetSimStatus: AT+CPIN? again every 200 ms while the SIM is busy. */
static void CheckBusySim(void) {
  const uint8_t *Info;
  Initialize();
  Modem("+EIND: 128\r\n");
  MbimCoreSetModemState(&Core, MbimModemReady, ++Now);
  Handshake();
  Settings();
  for (unsigned I = 1; I < MBIM_CORE_SIM_BUSY_TRIES; ++I) {
    Expect("AT+CPIN?", "+CME ERROR: 14\r\n");
    if (I == 1) {
      Expect("AT+EGREG?", "+EGREG: 3,0\r\n" OK);
      Expect("AT+EREG?", "+EREG: 3,0\r\n" OK);
      Expect("AT+COPS?", "+COPS: 0\r\n" OK);
      Expect("AT+ECSQ", "+ECSQ: 99,99,1,1,1,1,1,0,1,0\r\n" OK);
    }
    Idle();
    assert(Core.ReadyState == MBIM_SUBSCRIBER_READY_NOT_INITIALIZED);
    Tick(MBIM_CORE_SIM_BUSY_MS);
  }
  Discard();
  Expect("AT+CPIN?", "+CME ERROR: 14\r\n");
  Info = Indication(MBIM_CID_SUBSCRIBER_READY_STATUS);
  assert(Info && Get32(Info) == MBIM_SUBSCRIBER_READY_FAILURE);
  Tick(MBIM_CORE_SIM_BUSY_MS);
  Idle();
  Modem("+ESIMS: 1\r\n"); /* the modem reports the SIM after all */
  Subscriber();
  Info = Indication(MBIM_CID_SUBSCRIBER_READY_STATUS);
  assert(Info && Get32(Info) == MBIM_SUBSCRIBER_READY_INITIALIZED);
}

static void CheckSubscriberRecovery(void) {
  const uint32_t Off = MBIM_RADIO_OFF, On = MBIM_RADIO_ON;
  const uint8_t *Info;
  Start();
  Discard();

  Query(MBIM_CID_SUBSCRIBER_READY_STATUS);
  Expect("AT+CPIN?", "+CPIN: READY\r\n" OK);
  Expect("AT+CIMI", OK);
  Tick(AT_ENGINE_DRAIN_MS);
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info) == MBIM_SUBSCRIBER_READY_NOT_INITIALIZED);
  Idle();
  Tick(MBIM_CORE_SIM_BUSY_MS);
  Subscriber();
  Info = Indication(MBIM_CID_SUBSCRIBER_READY_STATUS);
  assert(Info && Get32(Info) == MBIM_SUBSCRIBER_READY_INITIALIZED);
  AttachDefault();
  Registration();
  SmsSetup();
  ImsQuery();
  Idle();

  Query(MBIM_CID_SUBSCRIBER_READY_STATUS);
  Expect("AT+CPIN?", "+CME ERROR: 100\r\n");
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info) == MBIM_SUBSCRIBER_READY_FAILURE);
  Set(MBIM_CID_RADIO_STATE, &Off, 1);
  Expect("AT+EFUN=0", OK);
  assert(Answer(MBIM_STATUS_SUCCESS));
  Expect("AT+EGREG?", "+EGREG: 3,0\r\n" OK);
  Expect("AT+EREG?", "+EREG: 3,0\r\n" OK);
  Expect("AT+COPS?", "+COPS: 0\r\n" OK);
  Idle();

  Set(MBIM_CID_RADIO_STATE, &On, 1);
  Expect("AT+EFUN=1", OK);
  assert(Answer(MBIM_STATUS_SUCCESS));
  Subscriber();
  Info = Indication(MBIM_CID_SUBSCRIBER_READY_STATUS);
  assert(Info && Get32(Info) == MBIM_SUBSCRIBER_READY_INITIALIZED);
  AttachDefault();
  Registration();
  SmsSetup();
  ImsQuery();
  Idle();
}

static void CheckSubscriberTimeoutRecovery(void) {
  const uint8_t *Info;
  Start();
  Discard();

  Query(MBIM_CID_SUBSCRIBER_READY_STATUS);
  Expect("AT+CPIN?", "");
  Tick(5000);
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info) == MBIM_SUBSCRIBER_READY_NOT_INITIALIZED);

  Tick(AT_ENGINE_DRAIN_MS);
  Expect("AT+CPIN?", "+CPIN: READY\r\n" OK);
  Expect("AT+CIMI", "001010000000001\r\n"); /* missing final OK */
  Tick(5000);
  assert(Core.ReadyState == MBIM_SUBSCRIBER_READY_NOT_INITIALIZED && !Core.Imsi[0]);

  Tick(AT_ENGINE_DRAIN_MS);
  Subscriber();
  Info = Indication(MBIM_CID_SUBSCRIBER_READY_STATUS);
  assert(Info && Get32(Info) == MBIM_SUBSCRIBER_READY_INITIALIZED);
  AttachDefault();
  Registration();
  SmsSetup();
  ImsQuery();
  Idle();
  Discard();

  Query(MBIM_CID_SUBSCRIBER_READY_STATUS);
  for (unsigned Attempt = 0; Attempt < 3; ++Attempt) {
    Expect("AT+CPIN?", "");
    Tick(5000);
    Tick(AT_ENGINE_DRAIN_MS);
  }
  /* Three unanswered queries used to leave the line failed forever.
     The next probe must run without a fresh URC or a Windows request. */
  assert(Core.ReadyState == MBIM_SUBSCRIBER_READY_NOT_INITIALIZED);
  const uint64_t Due = MbimCoreNextDeadline(&Core);
  assert(Due > Now && Due <= Now + 2000U);
  Query(MBIM_CID_SUBSCRIBER_READY_STATUS);
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info) == MBIM_SUBSCRIBER_READY_NOT_INITIALIZED);
  assert(MbimCoreNextDeadline(&Core) == Due);
  Tick((uint32_t)(Due - Now) - 1);
  Idle();
  Tick(1);
  Subscriber();
  Info = Indication(MBIM_CID_SUBSCRIBER_READY_STATUS);
  assert(Info && Get32(Info) == MBIM_SUBSCRIBER_READY_INITIALIZED);
  AttachDefault();
  Registration();
  SmsSetup();
  ImsQuery();
  Idle();
  assert(!Core.SubscriberAt && !Core.SimBusyTries && !Core.SimTimeoutTries);
}

/* A card already confirmed ready may temporarily refuse its subscriber
   read. The network can be registered while Windows still waits for it. */
static void CheckSubscriberReadRefusal(void) {
  Start();
  Discard();
  Query(MBIM_CID_SUBSCRIBER_READY_STATUS);
  Expect("AT+CPIN?", "+CPIN: READY\r\n" OK);
  Expect("AT+CIMI", "ERROR\r\n");

  const uint8_t *Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info) == MBIM_SUBSCRIBER_READY_NOT_INITIALIZED);
  MBIM_CORE_SNAPSHOT Snapshot;
  MbimCoreGetSnapshot(&Core, &Snapshot);
  assert(Snapshot.RegisterState == MBIM_REGISTER_STATE_HOME && !Snapshot.SessionsUp);
  assert(Core.SubscriberAt == Now + MBIM_CORE_SIM_BUSY_MS);

  /* No new Windows query, SIM event or RF toggle is necessary. */
  Tick(MBIM_CORE_SIM_BUSY_MS - 1U);
  Idle();
  Tick(1);
  Subscriber();
  Info = Indication(MBIM_CID_SUBSCRIBER_READY_STATUS);
  assert(Info && Get32(Info) == MBIM_SUBSCRIBER_READY_INITIALIZED);
  AttachDefault();
  Registration();
  SmsSetup();
  ImsQuery();
  Idle();

  Query(MBIM_CID_SUBSCRIBER_READY_STATUS);
  Expect("AT+CPIN?", "+CPIN: READY\r\n" OK);
  Expect("AT+CIMI", "+CME ERROR: 13\r\n");
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info) == MBIM_SUBSCRIBER_READY_BAD_SIM && !Core.SubscriberAt);
  Idle();
}

/* A final OK without the +CPIN line cannot confirm the card. */
static void CheckIncompletePin(void) {
  Start();
  Discard();
  Query(MBIM_CID_SUBSCRIBER_READY_STATUS);
  Expect("AT+CPIN?", OK);
  Tick(AT_ENGINE_DRAIN_MS);
  const uint8_t *Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info) == MBIM_SUBSCRIBER_READY_NOT_INITIALIZED);
  assert(Core.SubscriberAt && Core.SubscriberAt > Now);
  Tick(MBIM_CORE_SIM_BUSY_MS);
  Subscriber();
  Info = Indication(MBIM_CID_SUBSCRIBER_READY_STATUS);
  assert(Info && Get32(Info) == MBIM_SUBSCRIBER_READY_INITIALIZED);
  AttachDefault();
  Registration();
  SmsSetup();
  ImsQuery();
  Idle();

  Query(MBIM_CID_SUBSCRIBER_READY_STATUS);
  Expect("AT+CPIN?", "+CME ERROR: 100\r\n");
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info) == MBIM_SUBSCRIBER_READY_FAILURE);
  MbimLineDisplayPower(&Core, false);
  Tick(60000);
  Idle();
  MbimLineDisplayPower(&Core, true);
  Tick(1);
  Subscriber();
  AttachDefault();
  Registration();
  SmsSetup();
  ImsQuery();
  assert(Core.ReadyState == MBIM_SUBSCRIBER_READY_INITIALIZED);
  Idle();
}

static void CheckSubscriberRetryLimits(void) {
  Start();
  Discard();

  /* The final probe completes with failure, leaving no idle polling. */
  Query(MBIM_CID_SUBSCRIBER_READY_STATUS);
  for (unsigned I = 0; I < 6; ++I) {
    Expect("AT+CPIN?", "");
    Tick(5000);
    if (I == 0) assert(Answer(MBIM_STATUS_SUCCESS));
    Tick(AT_ENGINE_DRAIN_MS);
    if (I >= 2 && I < 5) {
      const uint64_t Next = MbimCoreNextDeadline(&Core);
      assert(Next > Now && Next <= Now + 15000U);
      Tick((uint32_t)(Next - Now));
    }
  }
  assert(Core.ReadyState == MBIM_SUBSCRIBER_READY_FAILURE);
  assert(MbimCoreNextDeadline(&Core) == UINT64_MAX);
  MbimLineDisplayPower(&Core, false);
  Tick(60000);
  Idle();
  MbimLineDisplayPower(&Core, true);
  Tick(1);
  Expect("AT+CPIN?", "+CME ERROR: 10\r\n");
  assert(Core.ReadyState == MBIM_SUBSCRIBER_READY_SIM_NOT_INSERTED);
  MbimLineDisplayPower(&Core, true);
  Tick(60000);
  Idle();
  assert(!Core.SubscriberAt);

  /* Radio off and shutdown cancel outstanding retries. */
  const uint32_t Off = MBIM_RADIO_OFF;
  Start();
  Discard();
  Query(MBIM_CID_SUBSCRIBER_READY_STATUS);
  Expect("AT+CPIN?", "");
  Tick(5000);
  assert(Core.SubscriberAt && Answer(MBIM_STATUS_SUCCESS));
  Set(MBIM_CID_RADIO_STATE, &Off, 1);
  Tick(AT_ENGINE_DRAIN_MS);
  Expect("AT+EFUN=0", OK);
  assert(Answer(MBIM_STATUS_SUCCESS));
  Expect("AT+EGREG?", "+EGREG: 3,0\r\n" OK);
  Expect("AT+EREG?", "+EREG: 3,0\r\n" OK);
  Expect("AT+COPS?", "+COPS: 0\r\n" OK);
  Tick(60000);
  Idle();
  assert(!Core.SubscriberAt);

  Start();
  Query(MBIM_CID_SUBSCRIBER_READY_STATUS);
  Expect("AT+CPIN?", "");
  Tick(5000);
  assert(Core.SubscriberAt);
  MbimCoreSetModemState(&Core, MbimModemOff, ++Now);
  Tick(60000);
  Idle();
  assert(!Core.SubscriberAt && MbimCoreNextDeadline(&Core) == UINT64_MAX);
}

static void CheckStartupQueries(void) {
  Initialize();
  Modem("+EIND: 128\r\n");
  MbimCoreSetModemState(&Core, MbimModemReady, ++Now);
  /* An outstanding sync must not make Windows wait for the whole AT setup. */
  Query(MBIM_CID_SUBSCRIBER_READY_STATUS);
  const uint8_t *Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info) == MBIM_SUBSCRIBER_READY_NOT_INITIALIZED);
  Query(MBIM_CID_RADIO_STATE);
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info + 4) == MBIM_RADIO_ON);
  assert(Port.Writes == 1);
  Handshake();
  Settings();
  Query(MBIM_CID_SUBSCRIBER_READY_STATUS);
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info) == MBIM_SUBSCRIBER_READY_NOT_INITIALIZED);
  Expect("AT+CPIN?", "");
  Tick(5000);
  assert(MbimCoreNextDeadline(&Core) == Core.SubscriberAt);
  Tick(AT_ENGINE_DRAIN_MS);
  Expect("AT+CPIN?", "+CPIN: READY\r\n" OK);
  Expect("AT+CIMI", "001010000000001\r\n" OK);
  Query(MBIM_CID_SUBSCRIBER_READY_STATUS);
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info) == MBIM_SUBSCRIBER_READY_NOT_INITIALIZED);
  Expect("AT+ICCID?", OK);
  Expect("AT+CNUM", OK);
  Info = Indication(MBIM_CID_SUBSCRIBER_READY_STATUS);
  assert(Info && Get32(Info) == MBIM_SUBSCRIBER_READY_INITIALIZED);
  AttachDefault();
  Registration();
  SmsSetup();
  ImsQuery();
  Expect("AT+ECSQ", OK);
  Idle();
}

/* The access point list of one session, as APN sync writes it. */
static void AccessPoints(void) {
  Expect("AT+EAPNLOCK=1", OK);
  Expect("AT+EAPNSET", OK);
  Expect("AT+EAPNSET=\"internet\",1,\"\",\"\"", OK);
  Expect(PARAMETERS("internet", "2", "default", "IPV4V6", "0"), OK);
  Expect("AT+EAPNLOCK=0", OK);
}

/* Session 0 on PDN 5 and network interface 203, that is ccmni3. */
static void FinishBearer(void) {
  AccessPoints();
  Expect("AT+EAPNACT=1,\"internet\",\"default\",0",
         "+EIF: 203,ifup,1,10.1.2.3,1450\r\n+CGEV: ME PDN ACT 5\r\n" OK);
  Expect("AT+EIF=203, \"ifst\", \"up\", 1", OK);
  Expect("AT+EPDN=5,\"ifst\",20", "+EPDN: 5, \"new\", 7, 203, 1450, 1, \"10.1.2.3\"\r\n" OK);
  Expect("AT+CGCONTRDP=5",
         "+CGCONTRDP: 5,5,\"internet\",\"10.1.2.3.255.0.0.0\",\"\",\"10.0.0.53\",\"10.0.0.54\"\r\n" OK);
  Idle();
}

static void Bearer(void) {
  Activate(0);
  FinishBearer();
}

static void CheckConnectCancellation(void) {
  Start();
  Discard();
  Activate(0);
  uint32_t ConnectTid = Tid;
  AccessPoints();
  Expect("AT+EAPNACT=1,\"internet\",\"default\",0", "+CGEV: ME PDN ACT 5\r\n" OK);
  assert(Core.Op.WaitUntil > Now && !Port.LinkUp);
  Deactivate(0);
  assert(AnswerTransaction(ConnectTid, MBIM_STATUS_CONTEXT_NOT_ACTIVATED));
  Expect("AT+EAPNACT=0,5,1", OK);
  assert(Answer(MBIM_STATUS_CONTEXT_NOT_ACTIVATED) && !Port.LinkUp);
  Idle();
  Bearer();
  assert(Answer(MBIM_STATUS_SUCCESS) && Port.LinkUp == 1);

  Start();
  Discard();
  Activate(0);
  ConnectTid = Tid;
  for (unsigned I = 0; I < MBIM_CORE_TASKS; ++I) {
    char Notice[64];
    snprintf(Notice, sizeof(Notice), "+CGEV: NW PDN ACT %u\r\n", I + 1U);
    Modem(Notice);
  }
  assert(Core.TaskCount == MBIM_CORE_TASKS);
  Deactivate(0);
  Expect("AT+EAPNLOCK=1", OK);
  assert(AnswerTransaction(ConnectTid, MBIM_STATUS_CONTEXT_NOT_ACTIVATED));
  for (unsigned I = 0; I < MBIM_CORE_TASKS; ++I) {
    char Confirm[32];
    snprintf(Confirm, sizeof(Confirm), "AT+EAPNACT=2,%u", I + 1U);
    Expect(Confirm, OK);
  }
  Expect("AT+EAPNLOCK=0", OK);
  assert(Answer(MBIM_STATUS_CONTEXT_NOT_ACTIVATED) && !Port.LinkUp);
  Idle();
}

static void CheckHostImsBlock(void) {
  static const uint8_t Ims[16] = MBIM_CONTEXT_TYPE_IMS_BYTES;
  MBIM_CORE_SNAPSHOT Snapshot;
  Config.BlockHostIms = true;
  Start();
  Discard();

  Connect(0, MBIM_ACTIVATION_COMMAND_ACTIVATE, Ims, "", "", "", 0, 0);
  assert(Answer(MBIM_STATUS_CONTEXT_NOT_SUPPORTED));
  Idle();
  Connect(0, MBIM_ACTIVATION_COMMAND_ACTIVATE, Internet,
          "IMS.mnc006.mcc450.gprs", "", "", 0, 0);
  assert(Answer(MBIM_STATUS_CONTEXT_NOT_SUPPORTED));
  Idle();
  MbimCoreGetSnapshot(&Core, &Snapshot);
  assert(Snapshot.HostImsBlockEnabled == 1 && Snapshot.HostImsBlocks == 2);

  Bearer();
  assert(Answer(MBIM_STATUS_SUCCESS) && Port.LinkUp == 1);

  Config.BlockHostIms = false;
  Start();
  Discard();
  Connect(0, MBIM_ACTIVATION_COMMAND_ACTIVATE, Ims, "ims", "", "", 0, 0);
  assert(!strcmp(Port.LastAt, "AT+EAPNLOCK=1"));
}

static void CheckConnect(void) {
  static const uint8_t V4[] = {10, 1, 2, 3}, Dns[] = {10, 0, 0, 53, 10, 0, 0, 54};
  static const uint8_t None[16] = MBIM_CONTEXT_TYPE_NONE_BYTES;
  const uint8_t *Info;
  const uint32_t Id = 0;
  Start();
  Discard();
  Command(Basic, MBIM_CID_IP_CONFIGURATION, MBIM_COMMAND_TYPE_QUERY, &Id, sizeof(Id));
  assert(Answer(MBIM_STATUS_CONTEXT_NOT_ACTIVATED));
  Command(Basic, MBIM_CID_CONNECT, MBIM_COMMAND_TYPE_QUERY, &Id, sizeof(Id));
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info + 4) == MBIM_ACTIVATION_STATE_DEACTIVATED && !memcmp(Info + 16, None, 16));
  Bearer();
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info) == 0 && Get32(Info + 4) == MBIM_ACTIVATION_STATE_ACTIVATED &&
         Get32(Info + 12) == MBIM_CONTEXT_IP_TYPE_IPV4 && !memcmp(Info + 16, Internet, 16) && Get32(Info + 32) == 0);
  assert(Port.LinkUp == 1 && Port.Session == 0 && Port.Ip.Interface == 3 && Port.Ip.V4.Mtu == 1450);
  /* With a live bearer and no host request there is no periodic AT work.
     The next unsolicited modem notification must reach the same session. */
  assert(MbimCoreNextDeadline(&Core) == UINT64_MAX);
  const unsigned BeforeStandby = Port.Writes;
  Tick(60000);
  assert(Port.LinkUp == 1 && !Port.LinkDown && Port.Writes == BeforeStandby);
  assert(Core.Sessions[0].State == MBIM_ACTIVATION_STATE_ACTIVATED);

  Command(Basic, MBIM_CID_IP_CONFIGURATION, MBIM_COMMAND_TYPE_QUERY, &Id, sizeof(Id));
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info + 4) == (MBIM_IP_CONFIGURATION_AVAILABLE_ADDRESS | MBIM_IP_CONFIGURATION_AVAILABLE_GATEWAY |
                                     MBIM_IP_CONFIGURATION_AVAILABLE_DNS | MBIM_IP_CONFIGURATION_AVAILABLE_MTU));
  assert(!(Get32(Info + 8) & MBIM_IP_CONFIGURATION_AVAILABLE_ADDRESS));
  assert(Get32(Info + 12) == 1 && Get32(Info + Get32(Info + 16)) == 32 &&
         !memcmp(Info + Get32(Info + 16) + 4, V4, sizeof(V4)));
  assert(Get32(Info + 28) && Get32(Info + Get32(Info + 28)) == 0); /* on-link default route */
  assert(Get32(Info + 36) == 2 && !memcmp(Info + Get32(Info + 40), Dns, sizeof(Dns)) && Get32(Info + 52) == 1450);

  Modem("+EIF: 203,mtu,1400\r\n");
  Info = Indication(MBIM_CID_IP_CONFIGURATION);
  assert(Info && Get32(Info + 52) == 1400);

  /* The same access point again: numbers go up by 100, the index with them. */
  Activate(1);
  Expect("AT+EAPNLOCK=1", OK);
  Expect("AT+EAPNSET", OK);
  Expect("AT+EAPNSET=\"internet\",1,\"\",\"\"", OK);
  Expect(PARAMETERS("internet", "2", "default", "IPV4V6", "0"), OK);
  Expect("AT+EAPNSET=\"internet\",101,\"\",\"\"", OK);
  Expect(PARAMETERS("internet", "102", "default", "IPV4V6", "0"), OK);
  Expect("AT+EAPNLOCK=0", OK);
  /* One bearer for each family; the interface comes up after the answer. */
  Expect("AT+EAPNACT=1,\"internet\",\"default\",100", "+CGEV: ME PDN ACT 6, 2, 7\r\n" OK);
  Idle();
  Tick(100);
  Idle();
  Modem("+EIF: 200,ifup,3,10.4.5.6,FE80::1,1500\r\n");
  Expect("AT+EIF=200, \"ifst\", \"up\", 3", OK);
  Expect("AT+EPDN=6,\"ifst\",20", "+EPDN: 6, \"new\", 7, 200, 1500, 1, \"10.4.5.6\"\r\n" OK);
  Expect("AT+EPDN=7,\"ifst\",20",
         "+EPDN: 7, \"new\", 7, 200, 0, 2, \"254.128.0.0.0.0.0.0.0.0.0.0.0.0.0.1/64\"\r\n" OK);
  Expect("AT+CGCONTRDP=6", "+CGCONTRDP: 6,6,\"internet\",\"10.4.5.6.255.0.0.0\",\"\",\"10.0.0.53\"\r\n" OK);
  Expect("AT+CGCONTRDP=7",
         "+CGCONTRDP: 7,7,\"internet\",\"\",\"\",\"32.1.13.184.0.0.0.0.0.0.0.0.0.0.0.53\"\r\n" OK);
  Idle();
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info) == 1 && Get32(Info + 12) == MBIM_CONTEXT_IP_TYPE_IPV4V6);
  assert(Port.LinkUp == 2 && Port.Session == 1 && Port.Ip.Interface == 0 && Port.Ip.V6.Present &&
         Port.Ip.V6.PrefixLength == 64 && Port.Ip.V6.Address[0] == 0xFE && Port.Ip.V6.Mtu == 1500 &&
         Port.Ip.V6.DnsCount == 1);

  /* A second activation of a session that is up succeeds as it is. */
  Activate(1);
  assert(Answer(MBIM_STATUS_SUCCESS));
  Idle();
  assert(Port.LinkUp == 2);

  Deactivate(1);
  Expect("AT+EAPNACT=0,6,1", "+EIF: 200,ifdown,3\r\n+CGEV: ME PDN DEACT 6\r\n" OK);
  Expect("AT+EAPNACT=0,7,1", "+CGEV: ME PDN DEACT 7\r\n" OK);
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info + 4) == MBIM_ACTIVATION_STATE_DEACTIVATED && Port.LinkDown == 1 && Port.Session == 1);
  Expect("AT+EIF=200, \"ifst\", \"down\", 0", OK);
  Idle();
  Deactivate(1);
  assert(Answer(MBIM_STATUS_CONTEXT_NOT_ACTIVATED));
}

/* What the access point carries reaches the modem escaped and complete. */
static void CheckAccessPoint(void) {
  static const uint8_t Mms[16] = MBIM_CONTEXT_TYPE_MMS_BYTES;
  Start();
  Discard();
  Connect(2, MBIM_ACTIVATION_COMMAND_ACTIVATE, Mms, "mms.test", "us\"er", "pa\\ss", MBIM_AUTH_PROTOCOL_CHAP,
          MBIM_CONTEXT_IP_TYPE_IPV6);
  Expect("AT+EAPNLOCK=1", OK);
  Expect("AT+EAPNSET", OK);
  Expect("AT+EAPNSET=\"mms.test\",1,\"us\\22er\",\"pa\\5Css\"", OK);
  Expect(PARAMETERS("mms.test", "2", "mms", "IPV6", "2"), OK);
  Expect("AT+EAPNLOCK=0", OK);
  Expect("AT+EAPNACT=1,\"mms.test\",\"mms\",0", "ERROR\r\n");
  assert(Answer(MBIM_STATUS_FAILURE));

  Connect(0, MBIM_ACTIVATION_COMMAND_ACTIVATE, Internet, "internet", "", "", MBIM_AUTH_PROTOCOL_MSCHAPV2, 0);
  assert(Answer(MBIM_STATUS_NO_DEVICE_SUPPORT));
  Connect(4, MBIM_ACTIVATION_COMMAND_ACTIVATE, Internet, "internet", "", "", 0, 0);
  assert(Answer(MBIM_STATUS_INVALID_PARAMETERS));
  Connect(0, MBIM_ACTIVATION_COMMAND_ACTIVATE, Internet, "inter\nnet", "", "", 0, 0);
  assert(Answer(MBIM_STATUS_INVALID_ACCESS_STRING));
  Idle();
}

/* WWAN_CONTEXT_STATE: how a refusal of the network reaches the user. */
static void CheckRefusals(void) {
  static const struct {
    const char *Reply;
    uint32_t Status, NwError;
  } Cases[] = {{"+CME ERROR: 3101\r\n", MBIM_STATUS_INVALID_USER_NAME_PWD, 29}, /* 0xC1D */
               {"+CME ERROR: 149\r\n", MBIM_STATUS_INVALID_USER_NAME_PWD, 29},
               {"+CME ERROR: 3355\r\n", MBIM_STATUS_INVALID_ACCESS_STRING, 27}, /* 0xD1B */
               {"+CME ERROR: 133\r\n", MBIM_STATUS_SERVICE_NOT_ACTIVATED, 33},
               {"+CME ERROR: 3098\r\n", MBIM_STATUS_FAILURE, 26}, /* 0xC1A */
               {OK, MBIM_STATUS_FAILURE, 0}};                     /* no PDN named */
  MBIM_CORE_SNAPSHOT Snapshot;
  const uint8_t *Info;
  Start();
  for (size_t I = 0; I < sizeof(Cases) / sizeof(Cases[0]); ++I) {
    Activate(0);
    AccessPoints();
    Expect("AT+EAPNACT=1,\"internet\",\"default\",0", Cases[I].Reply);
    Info = Answer(Cases[I].Status);
    assert(Info && Get32(Info + 4) == MBIM_ACTIVATION_STATE_DEACTIVATED && Get32(Info + 32) == Cases[I].NwError);
    Idle();
  }
  Activate(0);
  Expect("AT+EAPNLOCK=1", OK);
  Expect("AT+EAPNSET", "+CME ERROR: 4\r\n");
  assert(Answer(MBIM_STATUS_NO_DEVICE_SUPPORT));
  Expect("AT+EAPNLOCK=0", OK); /* the list is never left locked */
  Idle();
  /* No interface within the time Windows gives an activation. */
  Activate(0);
  AccessPoints();
  Expect("AT+EAPNACT=1,\"internet\",\"default\",0", "+CGEV: ME PDN ACT 5\r\n" OK);
  Tick(MBIM_CORE_INTERFACE_WAIT_MS - 1);
  Idle();
  Tick(1);
  Expect("AT+EPDN=5,\"ifst\",20", "+EPDN: 5, \"err\", 3110\r\n" OK);
  Info = Answer(MBIM_STATUS_FAILURE);
  assert(Info && Get32(Info + 32) == 38);
  Expect("AT+EAPNACT=0,5,1", "+CGEV: ME PDN DEACT 5\r\n" OK);
  Idle();
  MbimCoreGetSnapshot(&Core, &Snapshot);
  assert(Snapshot.ConnectAtId == MbimAtInterfaceInfo && Snapshot.ConnectResult == AtResultOk &&
         Snapshot.ConnectCause == 3110 && Snapshot.SessionsUp == 0);
  assert(Port.LinkUp == 0 && Port.LinkDown == 0);
}

/* confirmPdnUsage: the modem waits for an answer to each of these events. */
static void CheckNetworkRelease(void) {
  const uint8_t *Info;
  Start();
  Bearer();
  Discard();
  Modem("+CGEV: NW PDN DEACT 5\r\n");
  Expect("AT+EPDN=5,\"deact_info\"", "+EPDN: 5, \"deact_info\", 3111\r\n" OK);
  Info = Indication(MBIM_CID_CONNECT);
  assert(Info && Get32(Info + 4) == MBIM_ACTIVATION_STATE_DEACTIVATED && Get32(Info + 32) == 39);
  Expect("AT+EAPNACT=2,5", OK);
  Idle();
  assert(Port.LinkDown == 1);

  Modem("+CGEV: NW PDN ACT 9\r\n");
  Expect("AT+EAPNACT=2,9", OK);
  Modem("+CGEV: NW ACT 9, 10, 1\r\n"); /* a dedicated bearer */
  Expect("AT+EAPNACT=3,10", OK);
  Modem("+CGEV: NW DEACT 9, 10, 1\r\n");
  Expect("AT+EAPNACT=2,10", OK);
  Idle();

  Bearer(); /* and the session can come back */
  assert(Port.LinkUp == 2);
  /* The network takes the bearer away while the host activates another. */
  Activate(1);
  Expect("AT+EAPNLOCK=1", "+CGEV: ME PDN DEACT 5\r\n" OK);
  Expect("AT+EAPNSET", OK);
  Expect("AT+EAPNSET=\"internet\",1,\"\",\"\"", OK);
  Expect(PARAMETERS("internet", "2", "default", "IPV4V6", "0"), OK);
  Expect("AT+EAPNSET=\"internet\",101,\"\",\"\"", OK);
  Expect(PARAMETERS("internet", "102", "default", "IPV4V6", "0"), OK);
  Expect("AT+EAPNLOCK=0", OK);
  Expect("AT+EAPNACT=1,\"internet\",\"default\",100", "+CGEV: ME PDN ACT 6\r\n" OK);
  Expect("AT+EPDN=5,\"deact_info\"", "+EPDN: 5, \"deact_info\", 0\r\n" OK);
  assert(Port.LinkDown == 2 && Port.Session == 0);
  Expect("AT+EAPNACT=2,5", OK);
  Modem("+EIF: 200,ifup,1,10.4.5.6,1500\r\n");
  Expect("AT+EIF=200, \"ifst\", \"up\", 1", OK);
  Expect("AT+EPDN=6,\"ifst\",20", "+EPDN: 6, \"new\", 7, 200, 1500, 1, \"10.4.5.6\"\r\n" OK);
  Expect("AT+CGCONTRDP=6", OK);
  assert(Answer(MBIM_STATUS_SUCCESS) && Port.LinkUp == 3 && Port.Session == 1);
}

/* MBIM_MS_SET_LTE_ATTACH_CONFIG with the access points of the three roaming
   conditions, in another order than the answer has. */
static void AttachConfig(uint32_t Operation, uint32_t Count, uint32_t LastRoaming, const char *const *Apns) {
  const uint32_t Roaming[3] = {MBIM_LTE_ATTACH_ROAMING_NON_PARTNER, MBIM_LTE_ATTACH_ROAMING_HOME, LastRoaming};
  uint8_t Info[640] = {0};
  size_t End = 32;
  Put32(Info, Operation);
  Put32(Info + 4, Count);
  for (unsigned I = 0; I < 3; ++I) {
    uint8_t *const Context = Info + End;
    size_t Bytes = PutText(Context, 12, MBIM_LTE_ATTACH_CONTEXT_FIXED_SIZE, Apns[Roaming[I]]);
    Bytes = PutText(Context, 20, Bytes, "me");
    Bytes = PutText(Context, 28, Bytes, "secret");
    Put32(Context, MBIM_CONTEXT_IP_TYPE_IPV4);
    Put32(Context + 4, Roaming[I]);
    Put32(Context + 8, 4);
    Put32(Context + 40, MBIM_AUTH_PROTOCOL_PAP);
    Put32(Info + 8 + 8 * I, (uint32_t)End);
    Put32(Info + 12 + 8 * I, (uint32_t)Bytes);
    End += Bytes;
  }
  Command(Extensions, MBIM_CID_LTE_ATTACH_CONFIG, MBIM_COMMAND_TYPE_SET, Info, End);
}

/* MbbCx.sys takes three elements and wants their sizes exact. NULL for what a
   SIM without a configuration has. */
static void AttachConfigIs(const uint8_t *Info, const char *const *Apns) {
  assert(Info && Get32(Info) == 3);
  for (unsigned I = 0; I < 3; ++I) {
    const uint8_t *const Context = Info + Get32(Info + 4 + 8 * I);
    const size_t Text = Apns ? ((2 * strlen(Apns[I]) + 3) & ~(size_t)3) + 4 + 12 : 0;
    assert(Get32(Info + 8 + 8 * I) == MBIM_LTE_ATTACH_CONTEXT_FIXED_SIZE + Text && Get32(Context + 4) == I);
    assert(Get32(Context) == (Apns ? MBIM_CONTEXT_IP_TYPE_IPV4 : MBIM_CONTEXT_IP_TYPE_DEFAULT) &&
           Get32(Context + 8) == (Apns ? 4 : MBIM_CONTEXT_SOURCE_MODEM) &&
           Get32(Context + 40) == (Apns ? MBIM_AUTH_PROTOCOL_PAP : MBIM_AUTH_PROTOCOL_NONE));
    assert(TextIs(Context, 12, Apns ? Apns[I] : "") && TextIs(Context, 20, Apns ? "me" : "") &&
           TextIs(Context, 28, Apns ? "secret" : ""));
  }
}

static void QueryExtension(uint32_t Cid) { Command(Extensions, Cid, MBIM_COMMAND_TYPE_QUERY, NULL, 0); }

#define ATTACH_ENTRY(Apn)                                                                          \
  Expect("AT+EAPNSET=\"" Apn "\",1,\"me\",\"secret\"", OK);                                       \
  Expect(PARAMETERS(Apn, "2", "default", "IP", "1"), OK)
#define ATTACH(Apn)                                                                                \
  Expect("AT+EAPNLOCK=1", OK);                                                                     \
  Expect("AT+EAPNSET", OK);                                                                        \
  ATTACH_ENTRY(Apn);                                                                               \
  Expect("AT+EAPNLOCK=0", OK);                                                                     \
  Expect("AT+EIAAPN=\"" Apn "\",0", OK)

/* "MB LTE Attach Operations": the access point that the modem needs before it
   attaches (AT+EIAAPN), and the one it attached with (+EIAREG). */
static void CheckLteAttach(void) {
  static const char *const First[3] = {"Internet", "partner", "abroad"}, *const Second[3] = {"two", "two", "two"};
  static const uint8_t Mms[16] = MBIM_CONTEXT_TYPE_MMS_BYTES;
  const uint8_t *Info;
  MBIM_CORE_SNAPSHOT Snapshot;
  Initialize();
  QueryExtension(MBIM_CID_LTE_ATTACH_CONFIG); /* whose? */
  assert(Answer(MBIM_STATUS_READ_FAILURE));
  AttachConfig(MBIM_LTE_ATTACH_OPERATION_DEFAULT, 3, 1, First);
  assert(Answer(MBIM_STATUS_WRITE_FAILURE));
  Start();
  Discard();
  QueryExtension(MBIM_CID_LTE_ATTACH_CONFIG);
  AttachConfigIs(Answer(MBIM_STATUS_SUCCESS), NULL);

  AttachConfig(MBIM_LTE_ATTACH_OPERATION_DEFAULT, 2, 1, First);
  assert(Answer(MBIM_STATUS_INVALID_PARAMETERS));
  AttachConfig(MBIM_LTE_ATTACH_OPERATION_DEFAULT, 3, 0, First); /* home twice */
  assert(Answer(MBIM_STATUS_INVALID_PARAMETERS));
  AttachConfig(MBIM_LTE_ATTACH_OPERATION_DEFAULT, 3, 3, (const char *const[]){"a", "b", "c", "d"});
  assert(Answer(MBIM_STATUS_INVALID_PARAMETERS));
  AttachConfig(2, 3, 1, First);
  assert(Answer(MBIM_STATUS_INVALID_PARAMETERS));
  QueryExtension(5);
  assert(Answer(MBIM_STATUS_NO_DEVICE_SUPPORT));
  Command(Extensions, MBIM_CID_LTE_ATTACH_STATUS, MBIM_COMMAND_TYPE_SET, NULL, 0);
  assert(Answer(MBIM_STATUS_NO_DEVICE_SUPPORT));
  Idle();

  AttachConfig(MBIM_LTE_ATTACH_OPERATION_DEFAULT, 3, 1, First);
  ATTACH("Internet");
  AttachConfigIs(Answer(MBIM_STATUS_SUCCESS), First);
  Modem("+EIAREG: ME ATTACH \"internet\",IPV4V6,0\r\n");
  Registration();
  Info = Indication(MBIM_CID_LTE_ATTACH_STATUS);
  assert(Info && !memcmp(Message + 20, Extensions, 16) && Get32(Info) == MBIM_LTE_ATTACH_STATE_ATTACHED &&
         Get32(Info + 4) == MBIM_CONTEXT_IP_TYPE_IPV4V6 && TextIs(Info, 8, "internet"));
  Idle();

  /* A session with that access point has the entry, whatever the case. */
  Bearer();
  Deactivate(0);
  Expect("AT+EAPNACT=0,5,1", "+CGEV: ME PDN DEACT 5\r\n" OK);
  Idle();
  /* Next to another one it stays in the list for a later attach. */
  Connect(1, MBIM_ACTIVATION_COMMAND_ACTIVATE, Mms, "mms.test", "", "", 0, MBIM_CONTEXT_IP_TYPE_IPV4);
  Expect("AT+EAPNLOCK=1", OK);
  Expect("AT+EAPNSET", OK);
  Expect("AT+EAPNSET=\"mms.test\",1,\"\",\"\"", OK);
  Expect(PARAMETERS("mms.test", "2", "mms", "IP", "0"), OK);
  ATTACH_ENTRY("Internet");
  Expect("AT+EAPNLOCK=0", OK);
  Expect("AT+EAPNACT=1,\"mms.test\",\"mms\",0",
         "+EIF: 201,ifup,1,10.7.8.9,1500\r\n+CGEV: ME PDN ACT 6\r\n" OK);
  Expect("AT+EIF=201, \"ifst\", \"up\", 1", OK);
  Expect("AT+EPDN=6,\"ifst\",20", "+EPDN: 6, \"new\", 7, 201, 1500, 1, \"10.7.8.9\"\r\n" OK);
  Expect("AT+CGCONTRDP=6", OK);
  assert(Answer(MBIM_STATUS_SUCCESS));

  /* What the modem refuses is not stored, and the old one goes back. */
  AttachConfig(MBIM_LTE_ATTACH_OPERATION_DEFAULT, 3, 1, Second);
  Expect("AT+EAPNLOCK=1", OK);
  Expect("AT+EAPNSET", OK);
  Expect("AT+EAPNSET=\"mms.test\",1,\"\",\"\"", "+CGEV: NW DETACH\r\n" OK); /* that session is gone */
  ATTACH_ENTRY("two");
  Expect("AT+EAPNLOCK=0", OK);
  Expect("AT+EIAAPN=\"two\",0", "+CME ERROR: 5730\r\n");
  assert(Answer(MBIM_STATUS_WRITE_FAILURE));
  MbimCoreGetSnapshot(&Core, &Snapshot);
  assert(!Snapshot.AttachAccess && Snapshot.FailedAtId == MbimAtAttachAccess && Snapshot.FailedAtError == 5730);
  ATTACH("Internet");
  Registration();
  Idle();
  MbimCoreGetSnapshot(&Core, &Snapshot);
  assert(Snapshot.AttachAccess);
  AttachConfig(MBIM_LTE_ATTACH_OPERATION_DEFAULT, 3, 1, Second);
  Expect("AT+EAPNLOCK=1", OK);
  Expect("AT+EAPNSET", "+CME ERROR: 100\r\n");
  assert(Answer(MBIM_STATUS_WRITE_FAILURE));
  Expect("AT+EAPNLOCK=0", OK);
  ATTACH("Internet");
  Idle();
  QueryExtension(MBIM_CID_LTE_ATTACH_CONFIG);
  AttachConfigIs(Answer(MBIM_STATUS_SUCCESS), First);

  /* Out of LTE the last attach still stands; out of the network it does not. */
  Modem("+EGREG: 1,\"1234\",\"01234567\",4,\"00\",0,0\r\n");
  Expect("AT+EGREG?", "+EGREG: 3,1,\"1234\",\"01234567\",4,\"00\",0,0\r\n" OK);
  Expect("AT+EREG?", "+EREG: 3,1,\"1234\",\"01234567\",4,0,0\r\n" OK);
  Operator();
  Info = Indication(MBIM_CID_LTE_ATTACH_STATUS);
  assert(Info && Get32(Info) == MBIM_LTE_ATTACH_STATE_DETACHED && TextIs(Info, 8, "internet"));
  Modem("+EGREG: 2\r\n");
  Expect("AT+EGREG?", "+EGREG: 3,2\r\n" OK);
  Expect("AT+EREG?", "+EREG: 3,2\r\n" OK);
  Expect("AT+COPS?", "+COPS: 0\r\n" OK);
  QueryExtension(MBIM_CID_LTE_ATTACH_STATUS);
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info) == MBIM_LTE_ATTACH_STATE_DETACHED && TextIs(Info, 8, ""));

  /* The context for the other roaming condition. */
  Modem("+EGREG: 5,\"1234\",\"01234567\",4096,\"00\",0,1\r\n");
  Expect("AT+EGREG?", "+EGREG: 3,5,\"1234\",\"01234567\",4096,\"00\",0,1\r\n" OK);
  Expect("AT+EREG?", "+EREG: 3,5,\"1234\",\"01234567\",4096,0,1\r\n" OK);
  Operator();
  ATTACH("abroad");
  /* The modem ties it to the SIM: again after an event of the SIM. */
  Query(MBIM_CID_SUBSCRIBER_READY_STATUS);
  Subscriber();
  assert(Answer(MBIM_STATUS_SUCCESS));
  Idle();
  Modem("+ESIMS: 1\r\n");
  Subscriber();
  ATTACH("abroad");
  Idle();

  /* It outlives a restart of the modem, not a change of the SIM. */
  MbimCoreSetModemState(&Core, MbimModemFailed, ++Now);
  MbimCoreSetModemState(&Core, MbimModemBooting, ++Now);
  Modem("+EIND: 128\r\n");
  MbimCoreSetModemState(&Core, MbimModemReady, ++Now);
  Handshake();
  Settings();
  Subscriber();
  ATTACH("Internet");
  Registration();
  SmsSetup();
  ImsQuery();
  Expect("AT+ECSQ", OK);
  AttachConfig(MBIM_LTE_ATTACH_OPERATION_RESTORE_FACTORY, 0, 1, First);
  AttachDefault();
  AttachConfigIs(Answer(MBIM_STATUS_SUCCESS), NULL);
  AttachConfig(MBIM_LTE_ATTACH_OPERATION_DEFAULT, 3, 1, First);
  ATTACH("Internet");
  AttachConfigIs(Answer(MBIM_STATUS_SUCCESS), First);
  Modem("+CPIN: REMOVED\r\n");
  Expect("AT+CPIN?", "+CME ERROR: 10\r\n");
  QueryExtension(MBIM_CID_LTE_ATTACH_CONFIG);
  assert(Answer(MBIM_STATUS_READ_FAILURE));
  Modem("+ESIMS: 1\r\n");
  Expect("AT+CPIN?", "+CPIN: READY\r\n" OK);
  Expect("AT+CIMI", "001010000000002\r\n" OK);
  Expect("AT+ICCID?", "+ICCID: 8901000000000000002F\r\n" OK);
  Expect("AT+CNUM", OK);
  AttachDefault();
  QueryExtension(MBIM_CID_LTE_ATTACH_CONFIG);
  AttachConfigIs(Answer(MBIM_STATUS_SUCCESS), NULL);
}

/* MBIM_CID_DEVICE_SERVICES has to name both LTE attach CIDs for Windows to
   use them, and a subscription covers one service at a time. */
static void CheckServices(void) {
  const uint8_t *Info, *Service;
  uint8_t List[12 + 24] = {0};
  Start();
  Discard();
  Query(MBIM_CID_DEVICE_SERVICES);
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info) == 3);
  Service = Info + Get32(Info + 8 + 8 * 2);
  assert(!memcmp(Service, Extensions, 16) && Get32(Service + 24) == 2 &&
         Get32(Service + 28) == MBIM_CID_LTE_ATTACH_CONFIG && Get32(Service + 32) == MBIM_CID_LTE_ATTACH_STATUS);
  Put32(List, 1);
  Put32(List + 4, 12);
  Put32(List + 8, 24);
  memcpy(List + 12, Extensions, 16);
  Put32(List + 28, 1);
  Put32(List + 32, MBIM_CID_LTE_ATTACH_STATUS);
  Command(Basic, MBIM_CID_DEVICE_SERVICE_SUBSCRIBE_LIST, MBIM_COMMAND_TYPE_SET, List, sizeof(List));
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info) == 1 && !memcmp(Info + Get32(Info + 4), List + 12, 24));
  Modem("+EGREG: 0\r\n");
  Expect("AT+EGREG?", "+EGREG: 3,0\r\n" OK);
  Expect("AT+EREG?", "+EREG: 3,0\r\n" OK);
  Expect("AT+COPS?", "+COPS: 0\r\n" OK);
  assert(Fetch() && !memcmp(Message + 20, Extensions, 16) && Get32(Message + 36) == MBIM_CID_LTE_ATTACH_STATUS);
  assert(!Fetch());
}

static void SubscribeRegisterPacket(void) {
  uint8_t List[12 + 28] = {0};
  Put32(List, 1);
  Put32(List + 4, 12);
  Put32(List + 8, 28);
  memcpy(List + 12, Basic, 16);
  Put32(List + 28, 2);
  Put32(List + 32, MBIM_CID_REGISTER_STATE);
  Put32(List + 36, MBIM_CID_PACKET_SERVICE);
  Command(Basic, MBIM_CID_DEVICE_SERVICE_SUBSCRIBE_LIST, MBIM_COMMAND_TYPE_SET, List, sizeof(List));
  const uint8_t *Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info) == 1 &&
         !memcmp(Info + Get32(Info + 4), Basic, 16));
}

static void ExpectNetworkLossNotices(void) {
  unsigned RegisterCount = 0, PacketCount = 0;
  while (Fetch()) {
    if (Get32(Message) != MBIM_INDICATE_STATUS_MSG) continue;
    const uint8_t *Info = Message + MBIM_INDICATE_STATUS_HEADER_SIZE;
    if (Get32(Message + 36) == MBIM_CID_REGISTER_STATE) {
      ++RegisterCount;
      assert(Get32(Info + 4) == MBIM_REGISTER_STATE_UNKNOWN);
    } else if (Get32(Message + 36) == MBIM_CID_PACKET_SERVICE) {
      ++PacketCount;
      assert(Get32(Info + 4) == MBIM_PACKET_SERVICE_STATE_DETACHED);
    }
  }
  assert(RegisterCount == 1 && PacketCount == 1);
}

static void CheckNetworkNoticeRetry(void) {
  /* A physical network change while basic CIDs are unsubscribed must be
     replayed from current state when those CIDs are subscribed again. */
  Start();
  Discard();
  uint8_t List[12 + 24] = {0};
  Put32(List, 1);
  Put32(List + 4, 12);
  Put32(List + 8, 24);
  memcpy(List + 12, Extensions, 16);
  Put32(List + 28, 1);
  Put32(List + 32, MBIM_CID_LTE_ATTACH_STATUS);
  Command(Basic, MBIM_CID_DEVICE_SERVICE_SUBSCRIBE_LIST, MBIM_COMMAND_TYPE_SET, List, sizeof(List));
  assert(Answer(MBIM_STATUS_SUCCESS));
  MbimCoreSetModemState(&Core, MbimModemFailed, ++Now);
  while (Fetch()) {
    /* The still subscribed LTE attach CID can report the loss independently. */
    assert(Get32(Message) == MBIM_INDICATE_STATUS_MSG &&
           !memcmp(Message + 20, Extensions, 16) &&
           Get32(Message + 36) == MBIM_CID_LTE_ATTACH_STATUS);
  }
  SubscribeRegisterPacket();
  ExpectNetworkLossNotices();

  /* Rejected indications must be rebuilt when the host frees queue space. */
  Start();
  Discard();
  assert(Core.IndicatedRegisterState == MBIM_REGISTER_STATE_HOME &&
         Core.IndicatedPacketState == MBIM_PACKET_SERVICE_STATE_ATTACHED);
  while (Core.OutUsed < MBIM_CORE_OUT_QUEUE_BYTES - MBIM_CORE_INDICATION_HEADROOM + 256U) {
    const size_t Before = Core.OutUsed;
    Query(MBIM_CID_PACKET_STATISTICS);
    assert(Core.OutUsed > Before);
  }
  MbimCoreSetModemState(&Core, MbimModemFailed, ++Now);
  assert(Core.IndicatedRegisterState == MBIM_REGISTER_STATE_HOME &&
         Core.IndicatedPacketState == MBIM_PACKET_SERVICE_STATE_ATTACHED);
  ExpectNetworkLossNotices();
  assert(Core.IndicatedRegisterState == MBIM_REGISTER_STATE_UNKNOWN &&
         Core.IndicatedPacketState == MBIM_PACKET_SERVICE_STATE_DETACHED);
}

static void CheckPacketDetach(void) {
  const uint32_t Detach = MBIM_PACKET_SERVICE_ACTION_DETACH;
  const uint8_t *Info;
  Start();
  Bearer();
  Discard();
  Set(MBIM_CID_PACKET_SERVICE, &Detach, 1);
  Expect("AT+EAPNACT=0,5,1", "+CGEV: ME PDN DEACT 5\r\n" OK);
  assert(Port.LinkDown == 1);
  Expect("AT+CGATT=0", OK);
  Expect("AT+CGATT?", "+CGATT: 0\r\n" OK);
  Expect("AT+EGREG?", "+EGREG: 3,0\r\n" OK);
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info + 4) == MBIM_PACKET_SERVICE_STATE_DETACHED && Get32(Info + 8) == MBIM_DATA_CLASS_NONE);
  Idle();
}

/* A radio request can be queued, rejected, or abandoned by a disappearing
   Windows adapter. None of those transitions is a confirmed radio change. */
static void CheckRadioPreference(void) {
  MBIM_CORE_SNAPSHOT Snapshot;
  const uint32_t Off = MBIM_RADIO_OFF, On = MBIM_RADIO_ON;
  Start();
  Discard();
  Set(MBIM_CID_RADIO_STATE, &Off, 1);
  MbimCoreGetSnapshot(&Core, &Snapshot);
  assert(Snapshot.RadioWanted && Snapshot.RadioOn);
  Expect("AT+EFUN=0", "ERROR\r\n");
  assert(Answer(MBIM_STATUS_FAILURE));
  MbimCoreGetSnapshot(&Core, &Snapshot);
  assert(Snapshot.RadioWanted && Core.DesiredRadioOn && Core.SwRadioOn);
  Set(MBIM_CID_RADIO_STATE, &Off, 1);
  Expect("AT+EFUN=0", OK);
  assert(Answer(MBIM_STATUS_SUCCESS));
  MbimCoreGetSnapshot(&Core, &Snapshot);
  assert(!Snapshot.RadioWanted && !Snapshot.RadioOn);
  Expect("AT+EGREG?", "+EGREG: 3,0\r\n" OK);
  Expect("AT+EREG?", "+EREG: 3,0\r\n" OK);
  Expect("AT+COPS?", "+COPS: 0\r\n" OK);
  Set(MBIM_CID_RADIO_STATE, &On, 1);
  MbimCoreGetSnapshot(&Core, &Snapshot);
  assert(!Snapshot.RadioWanted);
  Expect("AT+EFUN=1", "ERROR\r\n");
  Tick(1000);
  Expect("AT+EFUN=1", "ERROR\r\n");
  Tick(1000);
  Expect("AT+EFUN=1", "ERROR\r\n");
  assert(Answer(MBIM_STATUS_FAILURE));
  MbimCoreGetSnapshot(&Core, &Snapshot);
  assert(!Snapshot.RadioWanted && !Core.DesiredRadioOn && !Core.SwRadioOn);

  /* A partial query followed by an error never toggles the slot. */
  Query(MBIM_CID_RADIO_STATE);
  Expect("AT+CFUN?", "+CFUN: 1\r\nERROR\r\n");
  assert(Answer(MBIM_STATUS_FAILURE));
  assert(!Core.SwRadioOn && !Core.DesiredRadioOn);

  Start();
  Discard();
  Set(MBIM_CID_RADIO_STATE, &Off, 1);
  MbimCoreSetModemState(&Core, MbimModemOff, ++Now);
  MbimCoreGetSnapshot(&Core, &Snapshot);
  assert(Snapshot.RadioWanted && Core.DesiredRadioOn);
  assert(Answer(MBIM_STATUS_NOT_INITIALIZED));

  Start();
  Discard();
  Query(MBIM_CID_SIGNAL_STATE);
  Set(MBIM_CID_RADIO_STATE, &Off, 1);
  Open(); /* a new client replaces the previous one before the SET ran */
  Expect("AT+ECSQ", OK);
  MbimCoreGetSnapshot(&Core, &Snapshot);
  assert(Snapshot.RadioWanted && Core.DesiredRadioOn);
  Idle();
}

static void CheckRadio(void) {
  const uint32_t Off = MBIM_RADIO_OFF, On = MBIM_RADIO_ON;
  const uint8_t *Info;
  Start();
  Bearer();
  Discard();
  Set(MBIM_CID_RADIO_STATE, &Off, 1);
  Expect("AT+EAPNACT=0,5,1", "+CGEV: ME PDN DEACT 5\r\n" OK);
  Expect("AT+EFUN=0", "+EREG: 0\r\n+EGREG: 0\r\n" OK);
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info) == MBIM_RADIO_ON && Get32(Info + 4) == MBIM_RADIO_OFF && Port.LinkDown == 1);
  Expect("AT+EGREG?", "+EGREG: 3,0\r\n" OK);
  Expect("AT+EREG?", "+EREG: 3,0\r\n" OK);
  Expect("AT+COPS?", "+COPS: 0\r\n" OK);
  Info = Indication(MBIM_CID_REGISTER_STATE);
  assert(Info && Get32(Info + 4) == MBIM_REGISTER_STATE_DEREGISTERED && Get32(Info + 12) == MBIM_DATA_CLASS_NONE);
  Idle();
  Activate(0);
  assert(Answer(MBIM_STATUS_RADIO_POWER_OFF));
  Set(MBIM_CID_PACKET_SERVICE, (const uint32_t[]){MBIM_PACKET_SERVICE_ACTION_ATTACH}, 1);
  assert(Answer(MBIM_STATUS_RADIO_POWER_OFF));
  Query(MBIM_CID_SIGNAL_STATE);
  Expect("AT+ECSQ", "+ECSQ: 21,99,-284,1,1,-40,-360,4096,1,3\r\n" OK);
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info) == MBIM_RSSI_UNKNOWN);
  Set(MBIM_CID_RADIO_STATE, &On, 1);
  Expect("AT+EFUN=1", OK);
  assert(Answer(MBIM_STATUS_SUCCESS));
  Registration();
  ImsQuery();
  Idle();
  Bearer();

  /* OID_WWAN_RADIO_STATE: the driver keeps the state across a restart. */
  MBIM_CORE_SNAPSHOT Snapshot;
  Config.RadioOff = true;
  Initialize();
  Query(MBIM_CID_RADIO_STATE);
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info + 4) == MBIM_RADIO_OFF);
  Modem("+EIND: 128\r\n");
  MbimCoreSetModemState(&Core, MbimModemReady, ++Now);
  Handshake();
  Settings();
  Info = Indication(MBIM_CID_RADIO_STATE);
  assert(Info && Get32(Info) == MBIM_RADIO_ON && Get32(Info + 4) == MBIM_RADIO_OFF);
  MbimCoreGetSnapshot(&Core, &Snapshot);
  assert(!Snapshot.RadioOn && !Snapshot.RadioWanted);
  Config.RadioOff = false;
  Initialize();
  Set(MBIM_CID_RADIO_STATE, &Off, 1); /* while the modem starts */
  assert(Answer(MBIM_STATUS_SUCCESS));
  MbimCoreGetSnapshot(&Core, &Snapshot);
  assert(!Snapshot.RadioWanted);
}

/* Replay a long screen-off interval with two kinds of modem traffic:
   duplicate registration reports and changing signal bars. */
static void CheckStandbyLink(void) {
  Start();
  Bearer();
  Discard();
  Modem("+ECSQ: 0,99,-324,1,1,-40,-360,4096,1,3\r\n");
  assert(Core.SignalAt && MbimCoreNextDeadline(&Core) == Core.SignalAt);
  const unsigned Writes = Port.Writes;
  MBIM_CORE_SNAPSHOT Snapshot;
  MbimLineDisplayPower(&Core, false);
  assert(MbimCoreNextDeadline(&Core) == UINT64_MAX);
  for (unsigned Minute = 0; Minute < 60; ++Minute) {
    Tick(60000);
    Modem("+EGREG: 1,\"1234\",\"01234567\",4096,\"00\",0,0\r\n");
    Modem("+EREG: 1,\"1234\",\"01234567\",4096,0,0\r\n");
    Modem("+ECSQ: 0,99,-324,1,1,-40,-360,4096,1,3\r\n");
    assert(MbimCoreNextDeadline(&Core) == UINT64_MAX && !Fetch());
  }
  assert(Port.Writes == Writes && Port.LinkUp == 1 && !Port.LinkDown);
  MbimCoreGetSnapshot(&Core, &Snapshot);
  assert(Snapshot.Standby[0] == (MbimStandbyDisplayOff | MbimStandbyRegisteredAtEntry | MbimStandbyDataAtEntry));
  assert(Core.Sessions[0].State == MBIM_ACTIVATION_STATE_ACTIVATED);
  assert(Core.SwRadioOn && Core.ReadyState == MBIM_SUBSCRIBER_READY_INITIALIZED);
  Modem("+CMTI: \"SM\",1\r\n");
  const uint8_t *Info = Indication(MBIM_CID_SMS_MESSAGE_STORE_STATUS);
  assert(Info && Get32(Info + 4) == 2);
  MbimLineDisplayPower(&Core, true);
  Tick(1);
  Expect("AT+CFUN?", "+CFUN: 1\r\n" OK);
  Registration();
  Info = Indication(MBIM_CID_SIGNAL_STATE);
  assert(Info && Get32(Info) == 16);
  Idle();
  assert(!Port.LinkDown && MbimCoreNextDeadline(&Core) == UINT64_MAX);

  /* Network idle hints can arrive independently of the display. A real
     registration loss and an explicit host request still need a reply. */
  Start();
  Discard();
  const uint32_t Enabled = MBIM_NETWORK_IDLE_HINT_ENABLED;
  const uint32_t Disabled = MBIM_NETWORK_IDLE_HINT_DISABLED;
  Set(MBIM_CID_NETWORK_IDLE_HINT, &Enabled, 1);
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info) == Enabled);
  Modem("+EGREG: 1\r\n");
  Idle();
  Query(MBIM_CID_REGISTER_STATE);
  Registration();
  assert(Answer(MBIM_STATUS_SUCCESS));
  Modem("+EGREG: 0\r\n");
  Expect("AT+EGREG?", "+EGREG: 3,0\r\n" OK);
  Expect("AT+EREG?", "+EREG: 3,0\r\n" OK);
  Expect("AT+COPS?", "+COPS: 0\r\n" OK);
  Info = Indication(MBIM_CID_REGISTER_STATE);
  assert(Info && Get32(Info + 4) == MBIM_REGISTER_STATE_DEREGISTERED);
  Modem("+EGREG: 1\r\n");
  Registration();
  Modem("+EGREG: 1\r\n");
  Idle();
  Set(MBIM_CID_NETWORK_IDLE_HINT, &Disabled, 1);
  assert(Answer(MBIM_STATUS_SUCCESS));
  Registration();
  Idle();

  /* An explicit signal interval and queries keep working in standby. */
  Start();
  Discard();
  Set(MBIM_CID_SIGNAL_STATE, (const uint32_t[]){1, 1, 0}, 3);
  assert(Answer(MBIM_STATUS_SUCCESS));
  MbimLineDisplayPower(&Core, false);
  Tick(5000);
  Modem("+ECSQ: 0,99,-324,1,1,-40,-360,4096,1,3\r\n");
  Info = Indication(MBIM_CID_SIGNAL_STATE);
  assert(Info && Get32(Info) == 16 && Get32(Info + 8) == 1);
  Query(MBIM_CID_SIGNAL_STATE);
  Expect("AT+ECSQ", "+ECSQ: 0,99,-276,1,1,-40,-360,4096,1,3\r\n" OK);
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info) == 22);
  Idle();

  /* Even with the screen off, a radio-off request must release the bearer. */
  Start();
  Bearer();
  Discard();
  MbimLineDisplayPower(&Core, false);
  Modem("+EGREG: 1\r\n");
  const uint32_t Off = MBIM_RADIO_OFF;
  Set(MBIM_CID_RADIO_STATE, &Off, 1);
  Expect("AT+EAPNACT=0,5,1", "+CGEV: ME PDN DEACT 5\r\n" OK);
  Expect("AT+EFUN=0", OK);
  assert(Answer(MBIM_STATUS_SUCCESS));
  Expect("AT+EGREG?", "+EGREG: 3,0\r\n" OK);
  Expect("AT+EREG?", "+EREG: 3,0\r\n" OK);
  Expect("AT+COPS?", "+COPS: 0\r\n" OK);
  MbimLineDisplayPower(&Core, true);
  Tick(1);
  Idle();
  assert(!Core.SwRadioOn && !Core.DesiredRadioOn && Port.LinkDown == 1);
  MbimCoreGetSnapshot(&Core, &Snapshot);
  assert(Snapshot.Standby[0] == (MbimStandbyRegisteredAtEntry | MbimStandbyDataAtEntry |
                                  MbimStandbyHostRadioOff | MbimStandbyRegistrationLost | MbimStandbySessionEnded));
  MbimLineDisplayPower(&Core, false);
  MbimCoreGetSnapshot(&Core, &Snapshot);
  assert(Snapshot.Standby[0] == MbimStandbyDisplayOff);
}

/* RF can already be on while the packet network is still unavailable.
   A CS registration cannot unblock a PS bearer. No request selects a PLMN. */
static void CheckStandbyRegistration(void) {
  const uint32_t Off = MBIM_RADIO_OFF;
  Start();
  Discard();
  MbimLineDisplayPower(&Core, false);
  Set(MBIM_CID_RADIO_STATE, &Off, 1);
  Expect("AT+EFUN=0", "ERROR\r\n");
  assert(Answer(MBIM_STATUS_FAILURE));
  MbimLineDisplayPower(&Core, true);
  Tick(1);
  Expect("AT+CFUN?", OK);
  Tick(AT_ENGINE_DRAIN_MS);
  assert(MbimCoreNextDeadline(&Core) == Now + 1000U);
  Tick(1000);
  Expect("AT+CFUN?", "+CFUN: 1\r\n" OK);
  Expect("AT+EGREG?", "+EGREG: 3,3\r\n" OK);
  Expect("AT+EREG?", "+EREG: 3,1,\"01\",\"02\",4096,0,0\r\n" OK);
  Operator();
  Activate(0);
  assert(Core.PendingCount == 1 && !Port.LinkUp);
  assert(Core.Stats.ActivationDeferred == 1 && Core.Stats.FailedRadioOff == 1);
  Tick(1000);
  Registration();
  assert(!Core.Stats.RecoveryPhase && !Core.RecoveryAt);
  FinishBearer();
  assert(Answer(MBIM_STATUS_SUCCESS) && Port.LinkUp == 1);

  /* A new Windows CONNECT can restart an exhausted or paused recovery. */
  for (unsigned Pause = 0; Pause < 2; ++Pause) {
    Start();
    Discard();
    MbimLineDisplayPower(&Core, false);
    Set(MBIM_CID_RADIO_STATE, &Off, 1);
    Expect("AT+EFUN=0", "ERROR\r\n");
    MbimLineDisplayPower(&Core, true);
    Tick(1);
    Expect("AT+CFUN?", "ERROR\r\n");
    if (Pause) {
      assert(Core.RecoveryAt > Now && Core.RecoveryTries == 1);
      MbimLineDisplayPower(&Core, false);
    } else {
      for (unsigned I = 0; I < 3; ++I) {
        const uint64_t Next = MbimCoreNextDeadline(&Core);
        assert(Next > Now && Next <= Now + 10000U);
        Tick((uint32_t)(Next - Now));
        Expect("AT+CFUN?", "ERROR\r\n");
      }
    }
    assert(!Core.RecoveryAt && MbimCoreNextDeadline(&Core) == UINT64_MAX);
    Activate(0);
    assert(Core.PendingCount == 1);
    Expect("AT+CFUN?", "+CFUN: 1\r\n" OK);
    Registration();
    FinishBearer();
    assert(Answer(MBIM_STATUS_SUCCESS) && Port.LinkUp == 1);
  }

  Set(MBIM_CID_RADIO_STATE, &Off, 1);
  Expect("AT+EAPNACT=0,5,1", OK);
  Expect("AT+EFUN=0", OK);
  assert(Answer(MBIM_STATUS_SUCCESS) && !Core.Stats.RecoveryPhase);
  Expect("AT+EGREG?", "+EGREG: 3,0\r\n" OK);
  Expect("AT+EREG?", "+EREG: 3,0\r\n" OK);
  Expect("AT+COPS?", "+COPS: 0\r\n" OK);
  Tick(60000);
  Idle();
}

static void CheckRadioResume(void) {
  Start();
  Modem("+EGREG: 0\r\n");
  Expect("AT+EGREG?", "+EGREG: 3,0\r\n" OK);
  Expect("AT+EREG?", "+EREG: 3,0\r\n" OK);
  Expect("AT+COPS?", "+COPS: 0\r\n" OK);
  Discard();
  MbimLineDisplayPower(&Core, false);
  MbimLineDisplayPower(&Core, true);
  Tick(1);
  Expect("AT+CFUN?", "+CFUN: 1\r\n" OK);
  Registration();
  const uint8_t *Recovered = Indication(MBIM_CID_REGISTER_STATE);
  assert(Recovered && Get32(Recovered + 4) == MBIM_REGISTER_STATE_HOME);
  Idle();

  Start();
  Discard();

  MbimLineDisplayPower(&Core, false);
  Tick(60000);
  Idle();
  MbimLineDisplayPower(&Core, true);
  Tick(1);
  Expect("AT+CFUN?", "+CFUN: 4\r\n" OK);
  Expect("AT+EFUN=1", "ERROR\r\n");
  const uint64_t Retry = Core.Op.WaitUntil;
  Modem("RING\r\n");
  Modem("+ECSQ: 0,99,-324,1,1,-40,-360,4096,1,3\r\n");
  assert(Core.Op.WaitUntil == Retry && !Core.Op.Superseded && !Port.LastAt[0]);
  Tick((uint32_t)(Retry - Now - 1U));
  assert(!Port.LastAt[0]);
  Tick(1);
  Expect("AT+EFUN=1", OK);
  const uint8_t *Info = Indication(MBIM_CID_RADIO_STATE);
  assert(Info && Get32(Info + 4) == MBIM_RADIO_ON && Core.SwRadioOn);
  Registration();
  ImsQuery();
  Idle();

  /* An explicit off request during the check takes precedence. */
  MbimLineDisplayPower(&Core, true);
  Tick(1);
  const uint32_t Off = MBIM_RADIO_OFF;
  Set(MBIM_CID_RADIO_STATE, &Off, 1);
  Expect("AT+CFUN?", "+CFUN: 4\r\n" OK);
  Expect("AT+EFUN=0", OK);
  assert(Answer(MBIM_STATUS_SUCCESS) && !Core.DesiredRadioOn && !Core.SwRadioOn);
  Expect("AT+EGREG?", "+EGREG: 3,0\r\n" OK);
  Expect("AT+EREG?", "+EREG: 3,0\r\n" OK);
  Expect("AT+COPS?", "+COPS: 0\r\n" OK);
  Idle();
  MbimLineDisplayPower(&Core, true);
  Tick(1);
  Idle();
}

/* OID_WWAN_VISIBLE_PROVIDERS and NDIS_STATUS_WWAN_HOME_PROVIDER. */
static void CheckProviders(void) {
  const uint8_t *Info, *Provider;
  Start();
  Bearer();
  Discard();
  Query(MBIM_CID_VISIBLE_PROVIDERS); /* the channel belongs to the session */
  assert(Answer(MBIM_STATUS_BUSY));
  Idle();
  Deactivate(0);
  Expect("AT+EAPNACT=0,5,1", "+CGEV: ME PDN DEACT 5\r\n" OK);
  Query(MBIM_CID_VISIBLE_PROVIDERS);
  Expect("AT+COPS=?", "+COPS: (2,\"Test Network\",\"Test\",\"00101\",7),(3,\"\",\"Other\",\"00102\",7),,"
                      "(0,1,2,3,4),(0,1,2)\r\n" OK);
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info) == 2);
  Provider = Info + Get32(Info + 4);
  assert(TextIs(Provider, 0, "00101") && TextIs(Provider, 12, "Test Network") &&
         Get32(Provider + 8) == (MBIM_PROVIDER_STATE_HOME | MBIM_PROVIDER_STATE_VISIBLE | MBIM_PROVIDER_STATE_REGISTERED));
  Provider = Info + Get32(Info + 12);
  assert(TextIs(Provider, 0, "00102") && TextIs(Provider, 12, "Other") &&
         Get32(Provider + 8) == (MBIM_PROVIDER_STATE_VISIBLE | MBIM_PROVIDER_STATE_FORBIDDEN));

  Query(MBIM_CID_HOME_PROVIDER);
  Expect("AT+CRSM=176,28589,0,0,4", "+CRSM: 144,0,\"00000003\"\r\n" OK);
  Expect("AT+CRSM=176,28486,0,0,17", "+CRSM: 144,0,\"0054657374FFFFFFFFFFFFFFFFFFFFFFFF\"\r\n" OK);
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && TextIs(Info, 0, "001010") && TextIs(Info, 12, "Test")); /* a three-digit MNC */
  Idle();

  Initialize(); /* a SIM without a subscriber */
  Modem("+EIND: 128\r\n");
  MbimCoreSetModemState(&Core, MbimModemReady, ++Now);
  Handshake();
  Settings();
  Query(MBIM_CID_HOME_PROVIDER);
  Expect("AT+CPIN?", "+CPIN: READY\r\n" OK);
  Expect("AT+CIMI", OK);
  Tick(AT_ENGINE_DRAIN_MS);
  Expect("AT+CIMI", OK);
  Tick(AT_ENGINE_DRAIN_MS);
  assert(Answer(MBIM_STATUS_READ_FAILURE));
}

/* convertRegState and the access technology bits of libmtk-ril.so. */
static void CheckRegistration(void) {
  static const struct {
    const char *Line;
    uint32_t State, Class;
  } Cases[] = {
      {"+EGREG: 5,\"1234\",\"01234567\",8192,\"00\",0,1", MBIM_REGISTER_STATE_ROAMING, MBIM_DATA_CLASS_LTE},
      {"+EGREG: 1,\"1234\",\"01234567\",128,\"00\",0,0", MBIM_REGISTER_STATE_HOME,
       MBIM_DATA_CLASS_HSDPA | MBIM_DATA_CLASS_HSUPA},
      {"+EGREG: 1,\"1234\",\"01234567\",4,\"00\",0,0", MBIM_REGISTER_STATE_HOME, MBIM_DATA_CLASS_UMTS},
      {"+EGREG: 1,\"1234\",\"01234567\",2,\"00\",0,0", MBIM_REGISTER_STATE_HOME, MBIM_DATA_CLASS_EDGE}};
  const uint8_t *Info;
  uint8_t Register[28] = {0};
  MBIM_CORE_SNAPSHOT Snapshot;
  Start();
  Discard();
  for (size_t I = 0; I < sizeof(Cases) / sizeof(Cases[0]); ++I) {
    char Line[96], Reply[112];
    snprintf(Line, sizeof(Line), "%s\r\n", Cases[I].Line);
    Modem(Line);
    snprintf(Reply, sizeof(Reply), "+EGREG: 3,%s\r\n" OK, Cases[I].Line + 8);
    Expect("AT+EGREG?", Reply);
    Expect("AT+EREG?", "+EREG: 3,1,\"1234\",\"01234567\",4,0,0\r\n" OK);
    Operator();
    Info = Indication(MBIM_CID_REGISTER_STATE);
    assert(Info && Get32(Info + 4) == Cases[I].State && Get32(Info + 12) == Cases[I].Class);
    Info = Indication(MBIM_CID_PACKET_SERVICE); /* for a new class, not for roaming */
    assert(I ? Info && Get32(Info + 8) == Cases[I].Class : !Info);
  }

  /* A manual selection the network refuses: its cause and the provider asked for. */
  Put32(Register, 16);
  Put32(Register + 4, 10);
  Put32(Register + 8, MBIM_REGISTER_ACTION_MANUAL);
  for (unsigned I = 0; I < 5; ++I) Register[16 + 2 * I] = (uint8_t)"99970"[I];
  Command(Basic, MBIM_CID_REGISTER_STATE, MBIM_COMMAND_TYPE_SET, Register, sizeof(Register));
  Expect("AT+COPS=1,2,\"99970\"", "+CME ERROR: 32\r\n");
  Expect("AT+EGREG?", "+EGREG: 3,3,\"FFFF\",\"0FFFFFFF\",0,\"FF\",0,0,0,11\r\n" OK);
  Expect("AT+EREG?", "+EREG: 3,3,\"FFFF\",\"0FFFFFFF\",0,0,0,0,11\r\n" OK);
  Expect("AT+COPS?", "+COPS: 1\r\n" OK);
  Info = Answer(MBIM_STATUS_FAILURE);
  assert(Info && Get32(Info) == 11 && Get32(Info + 4) == MBIM_REGISTER_STATE_DENIED &&
         Get32(Info + 8) == MBIM_REGISTER_MODE_MANUAL && TextIs(Info, 20, "99970"));
  MbimCoreGetSnapshot(&Core, &Snapshot);
  assert(Snapshot.RegisterState == MBIM_REGISTER_STATE_DENIED && Snapshot.RejectCause == 11);
}

/* NDIS_STATUS_WWAN_SIGNAL_STATE: 5 dB, and one report in 5 s by default. */
static void CheckSignal(void) {
  const uint8_t *Info;
  Start();
  Discard();
  Modem("+ECSQ: 0,99,-276,1,1,-40,-360,4096,1,3\r\n"); /* -69 dBm, 22 */
  assert(!Indication(MBIM_CID_SIGNAL_STATE));
  Modem("+ECSQ: 0,99,-324,1,1,-40,-360,4096,1,3\r\n"); /* -81 dBm, 16 */
  assert(!Indication(MBIM_CID_SIGNAL_STATE));
  Tick(5000);
  Info = Indication(MBIM_CID_SIGNAL_STATE);
  assert(Info && Get32(Info) == 16 && Get32(Info + 8) == 5);
  Tick(5000);
  Modem("+ECSQ: 0,99,1,-436,1,1,1,4,1,1\r\n"); /* UMTS: RSCP, -109 dBm */
  Info = Indication(MBIM_CID_SIGNAL_STATE);
  assert(Info && Get32(Info) == 2);

  Set(MBIM_CID_SIGNAL_STATE, (const uint32_t[]){0, MBIM_SIGNAL_THRESHOLD_DISABLED, 0}, 3);
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info + 8) == 5 && Get32(Info + 12) == MBIM_SIGNAL_THRESHOLD_DISABLED &&
         Get32(Info + 16) == MBIM_SIGNAL_THRESHOLD_DISABLED);
  Idle(); /* from the cache */
  Tick(5000);
  Modem("+ECSQ: 0,99,-200,1,1,-40,-360,4096,1,3\r\n");
  assert(!Indication(MBIM_CID_SIGNAL_STATE));
}

static void PinSet(uint32_t Type, uint32_t Operation) {
  uint8_t Pin[40] = {0};
  Put32(Pin, Type);
  Put32(Pin + 4, Operation);
  for (unsigned I = 0; I < 2; ++I) { /* "0123" and "4567" */
    Put32(Pin + 8 + 8 * I, 24 + 8 * I);
    Put32(Pin + 12 + 8 * I, 8);
    for (unsigned J = 0; J < 4; ++J) Pin[24 + 8 * I + 2 * J] = (uint8_t)('0' + 4 * I + J);
  }
  Command(Basic, MBIM_CID_PIN, MBIM_COMMAND_TYPE_SET, Pin, sizeof(Pin));
}

/* The state after an operation, and what the host is told about it. */
static void PinResult(const char *Cpin, const char *Retries, uint32_t Status, uint32_t Type, uint32_t State,
                      uint32_t Attempts) {
  const uint8_t *Info;
  Expect("AT+CPIN?", Cpin);
  Expect("AT+EPINC", Retries);
  Info = Answer(Status);
  assert(Info && Get32(Info) == Type && Get32(Info + 4) == State && Get32(Info + 8) == Attempts);
}

/* NDIS_STATUS_WWAN_PIN_INFO, "Responding to ..." for each operation. */
static void CheckPin(void) {
  const uint8_t *Info;
  Initialize();
  Modem("+EIND: 128\r\n");
  MbimCoreSetModemState(&Core, MbimModemReady, ++Now);
  Handshake();
  Settings();
  Expect("AT+CPIN?", "+CPIN: SIM PIN\r\n" OK);
  Expect("AT+ICCID?", "+ICCID: 8901000000000000001F\r\n" OK);
  Info = Indication(MBIM_CID_SUBSCRIBER_READY_STATUS);
  assert(Info && Get32(Info) == MBIM_SUBSCRIBER_READY_DEVICE_LOCKED);
  Expect("AT+EGREG?", "+EGREG: 3,0\r\n" OK);
  Expect("AT+EREG?", "+EREG: 3,0\r\n" OK);
  Expect("AT+COPS?", "+COPS: 0\r\n" OK);
  Expect("AT+ECSQ", "+ECSQ: 99,99,1,1,1,1,1,0,1,0\r\n" OK);
  Idle();

  Query(MBIM_CID_PIN_LIST); /* must be there in this state, without the SIM */
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info) == MBIM_PIN_MODE_ENABLED && Get32(Info + 16) == MBIM_PIN_MODE_NOT_SUPPORTED);
  PinSet(MBIM_PIN_TYPE_PIN1, MBIM_PIN_OPERATION_DISABLE);
  PinResult("+CPIN: SIM PIN\r\n" OK, "+EPINC: 3,3,10,9\r\n" OK, MBIM_STATUS_PIN_REQUIRED, MBIM_PIN_TYPE_PIN1,
            MBIM_PIN_STATE_LOCKED, 3);
  PinSet(MBIM_PIN_TYPE_PIN1, MBIM_PIN_OPERATION_ENTER);
  Expect("AT+CPIN=\"0123\"", "+CME ERROR: 16\r\n");
  PinResult("+CPIN: SIM PIN\r\n" OK, "+EPINC: 2,3,10,9\r\n" OK, MBIM_STATUS_FAILURE, MBIM_PIN_TYPE_PIN1,
            MBIM_PIN_STATE_LOCKED, 2);
  PinSet(MBIM_PIN_TYPE_PIN1, MBIM_PIN_OPERATION_ENTER);
  Expect("AT+CPIN=\"0123\"", OK);
  PinResult("+CPIN: READY\r\n" OK, "+EPINC: 3,3,10,9\r\n" OK, MBIM_STATUS_SUCCESS, MBIM_PIN_TYPE_NONE,
            MBIM_PIN_STATE_UNLOCKED, MBIM_PIN_ATTEMPTS_UNKNOWN);
  Subscriber();
  Info = Indication(MBIM_CID_SUBSCRIBER_READY_STATUS);
  assert(Info && Get32(Info) == MBIM_SUBSCRIBER_READY_INITIALIZED);
  AttachDefault();
  Registration();
  SmsSetup();
  ImsQuery();
  Bearer();
  Discard();

  /* A PIN that is not expected. */
  PinSet(MBIM_PIN_TYPE_PIN1, MBIM_PIN_OPERATION_ENTER);
  Expect("AT+CPIN=\"0123\"", "+CME ERROR: 3\r\n");
  PinResult("+CPIN: READY\r\n" OK, "+EPINC: 3,3,10,9\r\n" OK, MBIM_STATUS_FAILURE, MBIM_PIN_TYPE_NONE,
            MBIM_PIN_STATE_UNLOCKED, MBIM_PIN_ATTEMPTS_UNKNOWN);
  PinSet(MBIM_PIN_TYPE_PIN2, MBIM_PIN_OPERATION_ENABLE);
  assert(Answer(MBIM_STATUS_NO_DEVICE_SUPPORT));
  /* Already in the requested state. */
  PinSet(MBIM_PIN_TYPE_PIN1, MBIM_PIN_OPERATION_ENABLE);
  Expect("AT+CLCK=\"SC\",2", "+CLCK: 1\r\n" OK);
  PinResult("+CPIN: READY\r\n" OK, "+EPINC: 3,3,10,9\r\n" OK, MBIM_STATUS_SUCCESS, MBIM_PIN_TYPE_NONE,
            MBIM_PIN_STATE_UNLOCKED, MBIM_PIN_ATTEMPTS_UNKNOWN);
  PinSet(MBIM_PIN_TYPE_PIN1, MBIM_PIN_OPERATION_CHANGE);
  Expect("AT+CLCK=\"SC\",2", "+CLCK: 1\r\n" OK);
  Expect("AT+CPWD=\"SC\",\"0123\",\"4567\"", OK);
  PinResult("+CPIN: READY\r\n" OK, "+EPINC: 3,3,10,9\r\n" OK, MBIM_STATUS_SUCCESS, MBIM_PIN_TYPE_NONE,
            MBIM_PIN_STATE_UNLOCKED, MBIM_PIN_ATTEMPTS_UNKNOWN);
  PinSet(MBIM_PIN_TYPE_PIN1, MBIM_PIN_OPERATION_DISABLE);
  Expect("AT+CLCK=\"SC\",2", "+CLCK: 1\r\n" OK);
  Expect("AT+CLCK=\"SC\",0,\"0123\"", "+CME ERROR: 16\r\n");
  PinResult("+CPIN: READY\r\n" OK, "+EPINC: 2,3,10,9\r\n" OK, MBIM_STATUS_FAILURE, MBIM_PIN_TYPE_PIN1,
            MBIM_PIN_STATE_UNLOCKED, 2);
  PinSet(MBIM_PIN_TYPE_PIN1, MBIM_PIN_OPERATION_CHANGE);
  Expect("AT+CLCK=\"SC\",2", "+CLCK: 0\r\n" OK);
  PinResult("+CPIN: READY\r\n" OK, "+EPINC: 2,3,10,9\r\n" OK, MBIM_STATUS_PIN_DISABLED, MBIM_PIN_TYPE_NONE,
            MBIM_PIN_STATE_UNLOCKED, MBIM_PIN_ATTEMPTS_UNKNOWN);
  Idle();

  /* The last attempt blocks PIN1: the session ends with it. */
  PinSet(MBIM_PIN_TYPE_PIN1, MBIM_PIN_OPERATION_ENABLE);
  Expect("AT+CLCK=\"SC\",2", "+CLCK: 0\r\n" OK);
  Expect("AT+CLCK=\"SC\",1,\"0123\"", "+CME ERROR: 12\r\n");
  PinResult("+CPIN: SIM PUK\r\n" OK, "+EPINC: 0,3,1,9\r\n" OK, MBIM_STATUS_FAILURE, MBIM_PIN_TYPE_PUK1,
            MBIM_PIN_STATE_LOCKED, 1);
  Expect("AT+CPIN?", "+CPIN: SIM PUK\r\n" OK);
  Expect("AT+ICCID?", "+ICCID: 8901000000000000001F\r\n" OK);
  Info = Indication(MBIM_CID_CONNECT);
  assert(Info && Get32(Info + 4) == MBIM_ACTIVATION_STATE_DEACTIVATED && Port.LinkDown == 1);
  Info = Indication(MBIM_CID_SUBSCRIBER_READY_STATUS);
  assert(Info && Get32(Info) == MBIM_SUBSCRIBER_READY_DEVICE_LOCKED);
  Expect("AT+EAPNACT=0,5,1", "+CGEV: ME PDN DEACT 5\r\n" OK);
  Idle();
  /* And the last attempt on PUK1 leaves a bad SIM. */
  PinSet(MBIM_PIN_TYPE_PUK1, MBIM_PIN_OPERATION_ENTER);
  Expect("AT+EPIN1=\"0123\",\"4567\"", "+CME ERROR: 16\r\n");
  PinResult("+CPIN: SIM PUK\r\n" OK, "+EPINC: 0,3,0,9\r\n" OK, MBIM_STATUS_FAILURE, MBIM_PIN_TYPE_NONE,
            MBIM_PIN_STATE_LOCKED, 0);
  Expect("AT+CPIN?", "+CPIN: SIM PUK\r\n" OK);
  Expect("AT+ICCID?", "+ICCID: 8901000000000000001F\r\n" OK);
  Info = Indication(MBIM_CID_SUBSCRIBER_READY_STATUS);
  assert(Info && Get32(Info) == MBIM_SUBSCRIBER_READY_BAD_SIM);
  Idle();
}

static void CheckSimRemoval(void) {
  const uint8_t *Info;
  Start();
  Bearer();
  Discard();
  Query(MBIM_CID_SUBSCRIBER_READY_STATUS);
  Expect("AT+CPIN?", "+CPIN: READY\r\n" OK);
  Expect("AT+CIMI", "+CPIN: REMOVED\r\n");
  assert(Port.LinkDown == 1 && Core.ReadyState == MBIM_SUBSCRIBER_READY_SIM_NOT_INSERTED);
  assert(!Core.SmsStorageKnown && Core.MncLength == 0 && Core.Spn[0] == '\0');
  Info = Indication(MBIM_CID_CONNECT);
  assert(Info && Get32(Info + 4) == MBIM_ACTIVATION_STATE_DEACTIVATED);
  Info = Indication(MBIM_CID_SUBSCRIBER_READY_STATUS);
  assert(Info && Get32(Info) == MBIM_SUBSCRIBER_READY_SIM_NOT_INSERTED);
  Modem("001010000000001\r\n" OK); /* the late answer names no subscriber */
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info) == MBIM_SUBSCRIBER_READY_SIM_NOT_INSERTED);
  assert(Core.Imsi[0] == '\0' && Core.Iccid[0] == '\0');
  Expect("AT+CPIN?", "+CME ERROR: 10\r\n");
  Idle();
  assert(!Indication(MBIM_CID_SUBSCRIBER_READY_STATUS) && Port.LinkDown == 1);

  Modem("+ESIMS: 1\r\n");
  Expect("AT+CPIN?", "+CPIN: READY\r\n" OK);
  Expect("AT+CIMI", "001010000000002\r\n" OK);
  Expect("AT+ICCID?", "+ICCID: 8901000000000000002F\r\n" OK);
  Expect("AT+CNUM", OK);
  Info = Indication(MBIM_CID_SUBSCRIBER_READY_STATUS);
  assert(Info && Get32(Info) == MBIM_SUBSCRIBER_READY_INITIALIZED && TextIs(Info, 4, "001010000000002"));
}

static void CheckSimRemovalDuringConnect(void) {
  Start();
  Discard();
  Activate(0);
  Port.LastAt[0] = 0;
  Modem("+CPIN: REMOVED\r\n" OK);
  assert(Answer(MBIM_STATUS_SIM_NOT_INSERTED) && Core.Sessions[0].State == MBIM_ACTIVATION_STATE_DEACTIVATED);
  Expect("AT+EAPNLOCK=0", OK);
  Expect("AT+CPIN?", "+CPIN: NOT INSERTED\r\n+CPIN: READY\r\n" OK);
  Idle();
  assert(Core.ReadyState == MBIM_SUBSCRIBER_READY_SIM_NOT_INSERTED);
  Activate(0);
  assert(Answer(MBIM_STATUS_SIM_NOT_INSERTED));
  Idle();
}

/* MbbCx can close its link before the parent leaves D0. The new
   client first learns NOT_INITIALIZED, then must get READY even when
   the same card was already initialized in the previous host session. */
static void CheckReadyAfterIdle(void) {
  const uint8_t *Info;
  uint8_t Close[MBIM_MESSAGE_HEADER_SIZE] = {0};
  Start();
  Discard();
  Submit(MBIM_CLOSE_MSG, Close, sizeof(Close));
  assert(Fetch() && Get32(Message) == MBIM_CLOSE_DONE);
  MbimCoreSetModemState(&Core, MbimModemOff, ++Now);
  Tick(15U * 60U * 1000U);
  MbimCoreSetModemState(&Core, MbimModemBooting, ++Now);
  Open();
  Query(MBIM_CID_SUBSCRIBER_READY_STATUS);
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info) == MBIM_SUBSCRIBER_READY_NOT_INITIALIZED);
  Tick(74000);
  Modem("+EIND: 128\r\n");
  MbimCoreSetModemState(&Core, MbimModemReady, ++Now);
  Handshake();
  Settings();
  Subscriber();
  Info = Indication(MBIM_CID_SUBSCRIBER_READY_STATUS);
  assert(Info && Get32(Info) == MBIM_SUBSCRIBER_READY_INITIALIZED);
  AttachDefault();
  Registration();
  Info = Indication(MBIM_CID_REGISTER_STATE);
  assert(Info && Get32(Info + 4) == MBIM_REGISTER_STATE_HOME);
  SmsSetup();
  ImsQuery();
  Expect("AT+ECSQ", OK);
  Idle();
  assert(!Indication(MBIM_CID_SUBSCRIBER_READY_STATUS));
}

/* Readiness can change while Windows edits the subscription list or has
   not yet drained the control queue. Replay the live state exactly once. */
static void CheckDeferredReady(void) {
  uint8_t List[36] = {0};
  const uint8_t *Info;
  const uint32_t Ready = MBIM_CID_SUBSCRIBER_READY_STATUS;
  Start();
  Discard();
  Command(Basic, MBIM_CID_DEVICE_SERVICE_SUBSCRIBE_LIST, MBIM_COMMAND_TYPE_SET, List, 4);
  assert(Answer(MBIM_STATUS_SUCCESS));
  Modem("+CPIN: REMOVED\r\n");
  Expect("AT+CPIN?", "+CME ERROR: 10\r\n");
  assert(!Fetch());
  Put32(List, 1);
  Put32(List + 4, 12);
  Put32(List + 8, 24);
  memcpy(List + 12, Basic, 16);
  Put32(List + 28, 1);
  Put32(List + 32, Ready);
  Command(Basic, MBIM_CID_DEVICE_SERVICE_SUBSCRIBE_LIST, MBIM_COMMAND_TYPE_SET, List, sizeof(List));
  assert(Answer(MBIM_STATUS_SUCCESS));
  Info = Indication(Ready);
  assert(Info && Get32(Info) == MBIM_SUBSCRIBER_READY_SIM_NOT_INSERTED);
  assert(!Indication(Ready));

  Start();
  Discard();
  while (Core.OutUsed < MBIM_CORE_OUT_QUEUE_BYTES - MBIM_CORE_INDICATION_HEADROOM + 256U) {
    const size_t Before = Core.OutUsed;
    Query(MBIM_CID_PACKET_STATISTICS);
    assert(Core.OutUsed > Before);
  }
  Modem("+CPIN: REMOVED\r\n");
  Expect("AT+CPIN?", "+CME ERROR: 10\r\n");
  Info = Indication(Ready);
  assert(Info && Get32(Info) == MBIM_SUBSCRIBER_READY_SIM_NOT_INSERTED);
  assert(!Indication(Ready));
}

/* The host closes the function, or the modem dies, while a session starts. */
static void CheckInterruptedConnect(void) {
  uint8_t Close[MBIM_MESSAGE_HEADER_SIZE] = {0};
  const uint8_t *Info;
  Start();
  Bearer();
  Activate(1);
  Expect("AT+EAPNLOCK=1", OK);
  Discard();
  Submit(MBIM_CLOSE_MSG, Close, sizeof(Close));
  assert(Fetch() && Get32(Message) == MBIM_CLOSE_DONE && !Fetch() && Port.LinkDown == 1);
  Expect("AT+EAPNSET", OK);
  Expect("AT+EAPNACT=0,5,1", "+CGEV: ME PDN DEACT 5\r\n" OK);
  Expect("AT+EAPNLOCK=0", OK);
  Idle();
  assert(!Fetch());

  Open();
  Bearer();
  Activate(1);
  Discard();
  Port.LastAt[0] = 0;
  MbimCoreSetModemState(&Core, MbimModemFailed, ++Now);
  Info = Indication(MBIM_CID_CONNECT);
  assert(Info && Get32(Info) == 0 && Get32(Info + 4) == MBIM_ACTIVATION_STATE_DEACTIVATED && Port.LinkDown == 2);
  Info = Indication(MBIM_CID_SUBSCRIBER_READY_STATUS);
  assert(Info && Get32(Info) == MBIM_SUBSCRIBER_READY_FAILURE);
  assert(Answer(MBIM_STATUS_NOT_INITIALIZED));
  Idle();
  /* A modem that is started again gets the whole start-up dialogue. */
  MbimCoreSetModemState(&Core, MbimModemBooting, ++Now);
  Modem("+EIND: 128\r\n");
  MbimCoreSetModemState(&Core, MbimModemReady, ++Now);
  Handshake();
  Settings();
  Subscriber();
  AttachDefault();
  Registration();
  SmsSetup();
  ImsQuery();
  Expect("AT+ECSQ", "+ECSQ: 21,99,-284,1,1,-40,-360,4096,1,3\r\n" OK);
  Discard();
  Query(MBIM_CID_SUBSCRIBER_READY_STATUS); /* OID_WWAN_READY_INFO never fails */
  Port.LastAt[0] = 0;
  MbimCoreSetModemState(&Core, MbimModemFailed, ++Now);
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info) == MBIM_SUBSCRIBER_READY_FAILURE);
  /* MbbCx closes the function after the driver has left D0. */
  MbimCoreSetModemState(&Core, MbimModemOff, ++Now);
  Discard();
  Submit(MBIM_CLOSE_MSG, Close, sizeof(Close));
  assert(Fetch() && Get32(Message) == MBIM_CLOSE_DONE && Get32(Message + 12) == MBIM_STATUS_SUCCESS && !Fetch());
}

static void CheckSms(void) {
  uint8_t Send[20 + 16] = {0};
  static const uint8_t Pdu[] = {0x00, 0x01, 0x00, 0x03, 0x81, 0x21, 0xF3, 0x00, 0x00, 0x01, 0x41};
  uint8_t Read[12] = {0};
  const uint8_t *Info;
  Initialize();
  Modem("+EIND: 128\r\n");
  MbimCoreSetModemState(&Core, MbimModemReady, ++Now);
  Handshake();
  Settings();
  /* OID_WWAN_SMS_CONFIGURATION: asked before the messages can be read. */
  Command(Sms, MBIM_CID_SMS_CONFIGURATION, MBIM_COMMAND_TYPE_QUERY, NULL, 0);
  Subscriber();
  Expect("AT+CPMS?", "+CPMS: \"ME\",0,20,\"ME\",0,20,\"ME\",0,20\r\n" OK);
  Expect("AT+CSCA?", OK);
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info) == MBIM_SMS_STORAGE_NOT_INITIALIZED);
  AttachDefault();
  Registration();
  Expect("AT+CMGF=0", OK);
  Expect("AT+CNMI=1,1,0,0,1", "+CMS ERROR: 314\r\n");
  ImsQuery();
  Expect("AT+ECSQ", OK);
  Idle();
  assert(!Indication(MBIM_CID_SMS_CONFIGURATION));
  Modem("+EIND: 1\r\n"); /* the modem is ready for messages */
  SmsSetup();
  Info = Indication(MBIM_CID_SMS_CONFIGURATION);
  assert(Info && Get32(Info) == MBIM_SMS_STORAGE_INITIALIZED && Get32(Info + 8) == 10 && TextIs(Info, 16, "+15550100"));
  Discard();
  Put32(Send, MBIM_SMS_FORMAT_PDU);
  Put32(Send + 4, 12);
  Put32(Send + 8, 8 + sizeof(Pdu));
  Put32(Send + 12, 8);
  Put32(Send + 16, sizeof(Pdu));
  memcpy(Send + 20, Pdu, sizeof(Pdu));
  Command(Sms, MBIM_CID_SMS_SEND, MBIM_COMMAND_TYPE_SET, Send, 20 + 12);
  Expect("AT+CMGS=10,\"0001000381" "21F300000141\"", "+CMGS: 42\r\n" OK);
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info) == 42);
  /* NDIS_STATUS_WWAN_SMS_STATUS: a stored message is announced, not sent. */
  Modem("+CMTI: \"SM\",3\r\n");
  Idle();
  assert(Fetch() && Get32(Message) == MBIM_INDICATE_STATUS_MSG &&
         Get32(Message + 36) == MBIM_CID_SMS_MESSAGE_STORE_STATUS &&
         Get32(Message + MBIM_INDICATE_STATUS_HEADER_SIZE) == MBIM_SMS_STATUS_FLAG_NEW_MESSAGE &&
         Get32(Message + MBIM_INDICATE_STATUS_HEADER_SIZE + 4) == 4 && !Fetch());
  Put32(Read, MBIM_SMS_FORMAT_PDU);
  Put32(Read + 4, MBIM_SMS_FLAG_INDEX);
  Put32(Read + 8, 4);
  Command(Sms, MBIM_CID_SMS_READ, MBIM_COMMAND_TYPE_QUERY, Read, sizeof(Read));
  Expect("AT+CMGR=3", "+CMGR: 0,,11\r\n0001000381" "21F300000141\r\n" OK);
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info + 4) == 1 && Get32(Info + Get32(Info + 8)) == 4);
  /* NDIS_STATUS_WWAN_SMS_RECEIVE: a class-0 message comes with its event. */
  Modem("+CMT: ,11\r\n0001000381" "21F300000141\r\n");
  Info = Indication(MBIM_CID_SMS_READ);
  assert(Info && Get32(Info + 4) == 1 && Get32(Info + Get32(Info + 8)) == MBIM_MESSAGE_INDEX_NONE);
  /* A full SIM fits in one answer. */
  Put32(Read + 4, MBIM_SMS_FLAG_ALL);
  Command(Sms, MBIM_CID_SMS_READ, MBIM_COMMAND_TYPE_QUERY, Read, sizeof(Read));
  static char List[MBIM_CORE_SMS_RECORDS * 400];
  size_t End = 0;
  for (unsigned I = 0; I < MBIM_CORE_SMS_RECORDS; ++I) {
    End += (size_t)snprintf(List + End, sizeof(List) - End, "+CMGL: %u,1,,175\r\n00", I);
    for (unsigned J = 0; J < 175; ++J) End += (size_t)snprintf(List + End, sizeof(List) - End, "%02X", J & 0xFFU);
    End += (size_t)snprintf(List + End, sizeof(List) - End, "\r\n");
  }
  snprintf(List + End, sizeof(List) - End, OK);
  Expect("AT+CMGL=4", List);
  {
    static uint8_t Whole[MBIM_CORE_BUILD_BYTES];
    size_t Bytes, Length = 0;
    bool More = true;
    while (More) {
      assert(MbimCoreFetchResponse(&Core, Message, sizeof(Message), &Bytes, &More) == MbimCoreOk);
      memcpy(Whole + Length, Message + MBIM_FRAGMENTED_HEADER_SIZE, Bytes - MBIM_FRAGMENTED_HEADER_SIZE);
      Length += Bytes - MBIM_FRAGMENTED_HEADER_SIZE;
    }
    Info = Whole + INFO - MBIM_FRAGMENTED_HEADER_SIZE;
    assert(Get32(Whole + 20) == MBIM_STATUS_SUCCESS && Get32(Info + 4) == MBIM_CORE_SMS_RECORDS);
    Info += Get32(Info + 8 + 8 * (MBIM_CORE_SMS_RECORDS - 1));
    assert(Get32(Info) == MBIM_CORE_SMS_RECORDS && Get32(Info + 12) == 176 && Info[Get32(Info + 8) + 175] == 174);
  }
  Idle();
}

_Static_assert(sizeof(MDM_PHONE_REQUEST) == 44, "phone request ABI");
_Static_assert(sizeof(MDM_PHONE_STATUS) == 68, "phone status ABI");

static MDM_PHONE_STATUS PhoneStatus(void) {
  MDM_PHONE_STATUS S;
  MbimCorePhoneStatus(&Core, &S);
  assert(S.Version == 1 && S.Sequence && S.Number[31] == 0);
  assert(S.SmsReady == Core.SmsReady && S.SmsStorageKnown == Core.SmsStorageKnown);
  return S;
}

static bool PhoneRequest(uint32_t Action, const char *Number) {
  MDM_PHONE_REQUEST R = {.Version = 1, .Action = Action, .Sequence = PhoneStatus().Sequence};
  if (Number) {
    assert(strlen(Number) < sizeof(R.Number));
    memcpy(R.Number, Number, strlen(Number));
  }
  return MbimCorePhoneRequest(&Core, &R, ++Now);
}

static void CheckPhoneIms(void) {
  Initialize();
  Modem("RING\r\n+CIREGU: 1\r\n");
  assert(!PhoneRequest(4, NULL) && !PhoneStatus().Ims && !PhoneStatus().State);
  Start();
  MDM_PHONE_STATUS S = PhoneStatus();
  assert(S.Ims == 1 && S.SmsReady && S.SmsStorageKnown && !S.SmsEvents);
  assert(!PhoneRequest(1, "555") && !PhoneRequest(2, NULL) && !PhoneRequest(3, NULL));
  /* A vendor report has no portable bit layout. Confirm registration with
     the standard read command, committing the answer only on success. */
  Modem("+EIMSREG");
  Idle();
  Modem("INFO: 1,0\r\n");
  Expect("AT+CIREG?", "+CIREG: 2,1,1\r\n");
  assert(PhoneStatus().Ims == 1);
  Modem(OK);
  assert(PhoneStatus().Ims == 2 && PhoneStatus().Sequence != S.Sequence);
  Modem("+CIREGU: 2,0\r\n+CIREGU: -1\r\n");
  assert(PhoneStatus().Ims == 2);
  assert(PhoneRequest(4, NULL) && PhoneStatus().Pending == 4);
  Expect("AT+CIREG?", "+CIREG: 2,1\r\n+CIREGU: 0,1\r\n" OK);
  Expect("AT+CLCCS", OK);
  S = PhoneStatus();
  assert(S.Ims == 1 && !S.Pending && !S.Result && !S.State);
  assert(PhoneRequest(4, NULL));
  Expect("AT+CIREG?", "+CIREG: 1,1\r\nERROR\r\n");
  Expect("AT+CLCCS", OK);
  assert(!PhoneStatus().Ims && PhoneStatus().Result == AtResultError);
  Modem("+CIREGU: 1,\"1\"\r\n");
  MDM_PHONE_REQUEST R = {.Version = 1, .Action = 1, .Sequence = S.Sequence, .Number = "555"};
  assert(!MbimCorePhoneRequest(&Core, &R, ++Now)); /* stale */
  R.Sequence = PhoneStatus().Sequence;
  R.Version = 2;
  assert(!MbimCorePhoneRequest(&Core, &R, ++Now));
  R.Version = 1;
  memset(R.Number, '5', sizeof(R.Number));
  assert(!MbimCorePhoneRequest(&Core, &R, ++Now)); /* unterminated */
  assert(!PhoneRequest(0, NULL) && !PhoneRequest(5, NULL) && !PhoneRequest(4, "5"));
  assert(!PhoneRequest(1, "") && !PhoneRequest(1, "+") && !PhoneRequest(1, "+5+5"));
  assert(!PhoneRequest(1, "5;") && !PhoneRequest(1, "*5#") && !PhoneRequest(1, "5\rAT"));
  Idle();
}

#define LIST_RING "+CLCCS: 3,1,0,0,0,1,5,0\r\n"
#define LIST_ACTIVE "+CLCCS: 3,1,1,1,\"m=audio\",0,6,0\r\n"

static void CheckPhoneIncoming(void) {
  Start();
  Discard();
  Modem("+CRING: FAX\r\n+CLIP: \"555\",129\r\n+ECPI: 8,0\r\n");
  assert(!PhoneStatus().State && !PhoneStatus().Number[0]);
  Modem("+CRING: VOICE\r\n+CLIP: \"555\",145,,,\"\",1\r\n");
  assert(PhoneStatus().State == 1 && !PhoneStatus().Number[0]);
  Modem("RING\r\n+CLIP: \"555\",145\r\n+ECPI: 3,0,0\r\n");
  assert(!strcmp(PhoneStatus().Number, "+555"));
  assert(!PhoneRequest(1, "555") && PhoneRequest(2, NULL));
  assert(PhoneStatus().Pending == 2 && !PhoneRequest(3, NULL));
  Expect("AT+CLCCS", LIST_RING OK);
  Expect("ATA", "+ECPI: 3,6,0\r\n+ESPEECH: 1\r\n" OK);
  assert(PhoneStatus().State == 1); /* neither URC nor ATA OK proves connection */
  Expect("AT+CLCCS", LIST_ACTIVE);
  assert(PhoneStatus().State == 1);
  Modem(OK);
  assert(PhoneStatus().State == 3 && !PhoneStatus().Pending && !PhoneStatus().Result);
  assert(!strcmp(PhoneStatus().Number, "+555"));
  assert(!PhoneRequest(2, NULL) && PhoneRequest(3, NULL));
  Expect("AT+CLCCS", LIST_ACTIVE OK);
  assert(PhoneStatus().State == 4);
  Expect("AT+CHLD=13", OK);
  assert(PhoneStatus().State == 4);
  Expect("AT+CLCCS", OK);
  assert(!PhoneStatus().State && !PhoneStatus().Result && !PhoneStatus().Number[0]);
  Modem("RING\r\n+CLIP: \"555\",129\r\n");
  assert(PhoneRequest(3, NULL));
  Expect("AT+CLCCS", LIST_RING OK);
  Expect("AT+CHLD=0", "NO CARRIER\r\n");
  assert(!PhoneStatus().State && !PhoneStatus().Result && !PhoneStatus().Number[0]);
  Idle();
  /* A final error cannot publish tentative call rows. Multiple calls,
     a mismatched index and an event in the middle of a query fail closed. */
  Modem("+ECPI: 3,0\r\n");
  assert(PhoneRequest(2, NULL));
  Expect("AT+CLCCS", LIST_ACTIVE "+CME ERROR: 3\r\n");
  assert(PhoneStatus().State == 1 && PhoneStatus().Result);
  assert(PhoneRequest(2, NULL));
  Expect("AT+CLCCS", "ERROR\r\n");
  Expect("AT+CLCC", "+CLCC: 3,1,4,0,0\r\n+CLCC: 2,0,0,0,0\r\n" OK);
  assert(PhoneStatus().State == 1 && PhoneStatus().Result);
  assert(PhoneRequest(2, NULL));
  Expect("AT+CLCC", "+CLCC: 2,1,4,0,0\r\n" OK);
  assert(PhoneStatus().Result == AtResultAborted);
  assert(PhoneRequest(3, NULL));
  Expect("AT+CLCC", "+CLCC: 2,1,4,0,0\r\nNO CARRIER\r\nRING\r\n" OK);
  assert(PhoneStatus().State == 1 && !PhoneStatus().Pending && PhoneStatus().Result);
  Idle();
  Modem("NO CARRIER\r\n");
  assert(!PhoneStatus().State);
}

static void CheckActiveVoiceLifetime(void) {
  Start();
  Discard();
  Modem("RING\r\n");
  assert(PhoneRequest(2, NULL));
  Expect("AT+CLCCS", LIST_RING OK);
  Expect("ATA", OK);
  assert(!Core.VoiceValidUntil);
  Expect("AT+CLCCS", LIST_ACTIVE OK);
  uint32_t epoch = Core.CallEpoch;
  uint64_t proof = Core.VoiceValidUntil;
  assert(epoch && proof > Now && Core.CallCheckAt > Now);
  Tick(4000);
  Expect("AT+CLCCS", LIST_ACTIVE OK);
  assert(Core.CallEpoch == epoch && Core.VoiceValidUntil > proof);
  Tick(4000);
  Expect("AT+CLCCS", LIST_ACTIVE LIST_RING OK);
  assert(!Core.VoiceValidUntil && Core.CallCheckAt > Now);
  Tick(4000);
  Expect("AT+CLCCS", LIST_ACTIVE OK);
  assert(Core.VoiceValidUntil > Now);
  Modem("NO CARRIER\r\n");
  assert(!Core.VoiceValidUntil && epoch != Core.CallEpoch && !Core.CallCheckAt);
  Idle();
}

static void CheckPhoneDial(void) {
  Start();
  Modem("+CIREGU: 1\r\n");
  assert(PhoneRequest(1, "+555"));
  Expect("AT+CLCCS", "+CME ERROR: 4\r\n");
  Expect("AT+CLCC", OK);
  assert(PhoneStatus().State == 2 && PhoneStatus().Pending == 1);
  Expect("ATD+555;", "OK\r\n");
  assert(PhoneStatus().State == 2);
  Expect("AT+CLCC", "+CLCC: 1,0,3,0,0\r\n" OK);
  assert(PhoneStatus().State == 2 && !PhoneStatus().Pending);
  assert(!strcmp(PhoneStatus().Number, "+555"));
  assert(MbimCoreNextDeadline(&Core) == Core.CallCheckAt);
  Tick(2000);
  Expect("AT+CLCC", "+CLCC: 1,0,2,0,0\r\n" OK);
  Modem("+ECPI: 1,6,0\r\n");
  assert(PhoneStatus().State == 2);
  Expect("AT+CLCC", "+CLCC: 1,0,0,0,0\r\n" OK);
  assert(PhoneStatus().State == 3);
  Modem("+ECPI: 1,133,0\r\n");
  assert(!PhoneStatus().State && !PhoneStatus().Number[0] && !PhoneStatus().Result);
  assert(PhoneRequest(1, "555"));
  Expect("AT+CLCC", OK);
  Expect("ATD555;", "BUSY\r\n");
  assert(!PhoneStatus().State && PhoneStatus().Result == AtResultBusy);
  assert(PhoneRequest(1, "555"));
  Expect("AT+CLCC", OK);
  Expect("ATD555;", "NO CARRIER\r\nRING\r\n");
  assert(PhoneStatus().State == 1 && !PhoneStatus().Number[0]);
  Modem("NO CARRIER\r\n");
  assert(PhoneRequest(1, "555"));
  Expect("AT+CLCC", OK);
  Expect("ATD555;", OK);
  Expect("AT+CLCC", OK); /* command accepted but no call */
  assert(!PhoneStatus().State && PhoneStatus().Result == AtResultNoCarrier);
  assert(PhoneRequest(1, "555"));
  Expect("AT+CLCC", "+CLCC: 1,0,0,1,0\r\n" OK); /* data */
  assert(!PhoneStatus().State && PhoneStatus().Result);
  assert(PhoneRequest(1, "555"));
  Expect("AT+CLCC", "+CLCC: 1,0,0\r\n" OK);
  assert(!PhoneStatus().State && PhoneStatus().Result);
  Idle();
}

static void CheckPhoneSerialization(void) {
  const uint32_t Off = MBIM_RADIO_OFF;
  Start();
  Discard();
  Query(MBIM_CID_SIGNAL_STATE);
  Modem("+CMT: ,2\r\nRING\r\n+CLIP: \"555\",129\r\n");
  assert(PhoneStatus().State == 1 && !PhoneStatus().SmsEvents);
  assert(PhoneRequest(2, NULL));
  assert(!strcmp(Port.LastAt, "AT+ECSQ"));
  Modem("NO ANSWER\r\n");
  assert(!PhoneStatus().State && !PhoneStatus().Pending && PhoneStatus().Result == AtResultAborted);
  assert(Core.At.Active); /* not a final for this query */
  Expect("AT+ECSQ", OK);
  assert(Answer(MBIM_STATUS_SUCCESS));
  Idle();

  /* A phone operation can wait behind one owner of the AT port. */
  Query(MBIM_CID_SIGNAL_STATE);
  Modem("RING\r\n");
  assert(PhoneRequest(3, NULL));
  Expect("AT+ECSQ", "BUSY\r\n" OK);
  assert(Answer(MBIM_STATUS_SUCCESS));
  assert(!PhoneStatus().Pending && !PhoneStatus().State);
  Query(MBIM_CID_SIGNAL_STATE);
  Modem("RING\r\n");
  assert(PhoneRequest(2, NULL));
  Expect("AT+ECSQ", OK);
  assert(Answer(MBIM_STATUS_SUCCESS));
  Expect("AT+CLCCS", LIST_RING OK);
  Expect("ATA", "+CME ERROR: 3\r\n");
  assert(PhoneStatus().State == 1 && PhoneStatus().Result == AtResultCmeError);
  Modem("NO CARRIER\r\n+CIREGU: 1\r\n");
  Query(MBIM_CID_VISIBLE_PROVIDERS);
  assert(PhoneRequest(1, "555"));
  assert(MbimCoreNextDeadline(&Core) == Core.PhoneQueueUntil);
  Tick(5000);
  assert(!PhoneStatus().Pending && PhoneStatus().Result == AtResultTimeout);
  Expect("AT+COPS=?", OK);
  Idle();

  /* A list can go stale while it is being received. */
  assert(PhoneRequest(1, "555"));
  Expect("AT+CLCCS", "+CIREGU: 0\r\n" OK);
  assert(!PhoneStatus().State && PhoneStatus().Result == AtResultAborted);
  Modem("+CIREGU: 1\r\n");
  assert(PhoneRequest(1, "555"));
  Expect("AT+CLCCS", "+ECPI: 3,6,0\r\n" OK);
  assert(PhoneStatus().Result == AtResultAborted);
  Expect("AT+CLCCS", OK);
  assert(PhoneRequest(1, "555"));
  Expect("AT+CLCCS", "+CLCC: 2,1,0,0,0\r\n" OK);
  assert(PhoneStatus().Result == AtResultError);
  assert(PhoneRequest(1, "555"));
  Expect("AT+CLCCS", "+CLCCS: 1,0,bad,0,0,1,6,0\r\n" OK);
  assert(PhoneStatus().Result == AtResultError && !PhoneStatus().State);
  assert(PhoneRequest(1, "555"));
  char LongLine[AT_ENGINE_MAX_LINE + 2];
  memset(LongLine, '0', sizeof(LongLine));
  LongLine[sizeof(LongLine) - 2] = '\r';
  LongLine[sizeof(LongLine) - 1] = 0;
  Expect("AT+CLCCS", LongLine);
  Modem(OK);
  assert(PhoneStatus().Result == AtResultError);
  assert(PhoneRequest(1, "555"));
  Expect("AT+CLCCS", OK);
  Expect("ATD555;", "");
  Tick(30000);
  assert(Core.At.Draining && !PhoneStatus().Pending && PhoneStatus().Result == AtResultTimeout);
  assert(MbimCoreNextDeadline(&Core) == Core.At.DrainUntil);
  Idle();
  Modem(OK); /* late final, now recheck without a second ATD */
  Expect("AT+CLCCS", OK);
  Idle();
  assert(!PhoneStatus().State);
  Modem("RING\r\n");
  assert(PhoneRequest(2, NULL));
  Expect("AT+CLCCS", LIST_RING OK);
  Expect("ATA", "+CPIN: REMOVED\r\n");
  MDM_PHONE_STATUS S = PhoneStatus();
  assert(!S.Ims && !S.State && !S.Pending && !S.SmsReady && !S.SmsStorageKnown);
  assert(!S.Number[0] && !PhoneRequest(2, NULL));
  Modem("+CIREGU: 1\r\n+ECPI: 3,6\r\n+CMTI: \"SM\",1\r\n" OK);
  Expect("AT+CPIN?", "+CME ERROR: 10\r\n");
  assert(!PhoneStatus().State && !PhoneStatus().Ims && !PhoneStatus().SmsEvents);
  Idle();

  Start();
  Modem("RING\r\n+CLIP: \"555\",129\r\n+CIREGU: 1\r\n");
  assert(PhoneRequest(2, NULL));
  Expect("AT+CLCCS", LIST_RING OK);
  Expect("ATA", "");
  uint32_t Sequence = PhoneStatus().Sequence;
  MbimCoreSetModemState(&Core, MbimModemOff, ++Now);
  S = PhoneStatus();
  assert(S.Sequence != Sequence && !S.State && !S.Pending && !S.Number[0] && !S.Ims);
  assert(!S.SmsReady && !S.SmsStorageKnown && !Core.CallCheckAt);
  Modem(OK "RING\r\n+CLIP: \"555\",129\r\n+CIREGU: 1\r\n");
  assert(PhoneStatus().Sequence == S.Sequence && !PhoneRequest(1, "555"));
  Idle();

  Start();
  Modem("RING\r\n+CIREGU: 1\r\n");
  Set(MBIM_CID_RADIO_STATE, &Off, 1);
  Expect("AT+EFUN=0", OK);
  assert(!PhoneStatus().State && !PhoneStatus().Ims && !PhoneRequest(2, NULL));
}

static void CheckPhoneSms(void) {
  Start();
  Discard();
  MDM_PHONE_STATUS S = PhoneStatus();
  Modem("+CMTI: \"SM\",1\r\n+CMT: ,2\r\n0001\r\n");
  assert(PhoneStatus().SmsEvents == 2 && PhoneStatus().Sequence != S.Sequence);
  assert(!PhoneStatus().Number[0] && PhoneStatus().SmsReady && PhoneStatus().SmsStorageKnown);
  Modem("+CMTI: \"SM\",invalid\r\n+CMT: ,2\r\nnot-hex\r\n+CDS: 1\r\n00\r\n");
  assert(PhoneStatus().SmsEvents == 2);
  Modem("+EIND: 1\r\n");
  Expect("AT+CMGF=0", "ERROR\r\n");
  assert(!PhoneStatus().SmsReady && !PhoneStatus().SmsStorageKnown);
  Modem("+EIND: 1\r\n");
  SmsSetup();
  assert(PhoneStatus().SmsReady && PhoneStatus().SmsStorageKnown && PhoneStatus().SmsEvents == 2);
  Modem("+EIND: 1\r\n");
  Expect("AT+CMGF=0", OK);
  Expect("AT+CNMI=1,1,0,0,1", OK);
  Expect("AT+CPMS=\"SM\",\"SM\",\"SM\"", "+CPMS: 1,10,1,10,1,10\r\n" OK);
  Expect("AT+CPMS?", "+CPMS: \"SM\",1,10\r\n");
  assert(PhoneStatus().SmsReady && !PhoneStatus().SmsStorageKnown);
  Modem("ERROR\r\n");
  Expect("AT+CSCA?", OK);
  assert(!PhoneStatus().SmsStorageKnown);
  Command(Sms, MBIM_CID_SMS_CONFIGURATION, MBIM_COMMAND_TYPE_QUERY, NULL, 0);
  Expect("AT+CPMS?", "+CPMS: \"SM\",11,10\r\n" OK);
  Expect("AT+CSCA?", OK);
  assert(!PhoneStatus().SmsStorageKnown);
  Modem("+CPIN: REMOVED\r\n");
  assert(!PhoneStatus().SmsReady && !PhoneStatus().SmsStorageKnown && !PhoneStatus().SmsEvents);
}

static void SetProvisioned(uint32_t Id, const uint8_t *Type, const char *Apn,
                           const char *User, const char *Password, uint32_t Compression,
                           uint32_t Auth, const char *ProviderId) {
  uint8_t Info[640] = {0};
  size_t End = PutText(Info, 20, MBIM_SET_PROVISIONED_CONTEXT_FIXED_SIZE, Apn);
  End = PutText(Info, 28, End, User);
  End = PutText(Info, 36, End, Password);
  End = PutText(Info, 52, End, ProviderId);
  Put32(Info, Id);
  memcpy(Info + 4, Type, 16);
  Put32(Info + 44, Compression);
  Put32(Info + 48, Auth);
  Command(Basic, MBIM_CID_PROVISIONED_CONTEXTS, MBIM_COMMAND_TYPE_SET, Info, End);
}

static const uint8_t *ProvisionedAt(const uint8_t *Info, uint32_t Index, uint32_t ExpectedId,
                                    const uint8_t *ExpectedType, const char *Apn,
                                    const char *User, const char *Password, uint32_t Auth) {
  const uint32_t Off = Get32(Info + 4 + 8 * Index), Size = Get32(Info + 8 + 8 * Index);
  const uint8_t *Ctx = Info + Off;
  assert(Off >= 4 + 8 * Get32(Info) && Size >= MBIM_CONTEXT_FIXED_SIZE);
  assert(Get32(Ctx) == ExpectedId && !memcmp(Ctx + 4, ExpectedType, 16));
  assert(TextIs(Ctx, 20, Apn) && TextIs(Ctx, 28, User) && TextIs(Ctx, 36, Password));
  assert(Get32(Ctx + 44) == MBIM_COMPRESSION_NONE && Get32(Ctx + 48) == Auth);
  return Ctx;
}

/* The first Windows client may send CONNECT while AT initialization
 * is still in progress. It has no previously saved APN on a clean OS. */
static void CheckConnectDuringInit(void) {
  Initialize();
  Discard();
  Modem("+EIND: 128\r\n");
  MbimCoreSetModemState(&Core, MbimModemReady, ++Now);
  Connect(0, MBIM_ACTIVATION_COMMAND_ACTIVATE, Internet, "", "", "",
          MBIM_AUTH_PROTOCOL_NONE, MBIM_CONTEXT_IP_TYPE_DEFAULT);
  const uint32_t Request = Tid;
  Handshake();
  Settings();
  Expect("AT+CPIN?", "+CPIN: READY\r\n" OK);
  Expect("AT+CIMI", "450050000000001\r\n" OK);
  Expect("AT+ICCID?", "+ICCID: 8901000000000000001F\r\n" OK);
  Expect("AT+CNUM", OK);
  AttachDefault();
  Registration();

  /* The original request uses the APN derived once the SIM is known. */
  Expect("AT+EAPNLOCK=1", OK);
  Expect("AT+EAPNSET", OK);
  Expect("AT+EAPNSET=\"lte.sktelecom.com\",1,\"\",\"\"", OK);
  Expect(PARAMETERS("lte.sktelecom.com", "2", "default", "IPV4V6", "0"), OK);
  Expect("AT+EAPNLOCK=0", OK);
  Expect("AT+EAPNACT=1,\"lte.sktelecom.com\",\"default\",0",
         "+EIF: 202,ifup,1,10.5.6.7,1450\r\n+CGEV: ME PDN ACT 7\r\n" OK);
  Expect("AT+EIF=202, \"ifst\", \"up\", 1", OK);
  Expect("AT+EPDN=7,\"ifst\",20", "+EPDN: 7, \"new\", 7, 202, 1450, 1, \"10.5.6.7\"\r\n" OK);
  Expect("AT+CGCONTRDP=7", OK);
  const uint8_t *Info = AnswerTransaction(Request, MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info + 4) == MBIM_ACTIVATION_STATE_ACTIVATED && Port.LinkUp == 1);
  SmsSetup();
  ImsQuery();
  Expect("AT+ECSQ", OK);
  Idle();
}

static void CheckInitConnectCancelled(void) {
  for (unsigned Remove = 0; Remove < 2; ++Remove) {
    Initialize();
    Discard();
    Modem("+EIND: 128\r\n");
    MbimCoreSetModemState(&Core, MbimModemReady, ++Now);
    Connect(0, MBIM_ACTIVATION_COMMAND_ACTIVATE, Internet, "", "", "",
            MBIM_AUTH_PROTOCOL_NONE, MBIM_CONTEXT_IP_TYPE_DEFAULT);
    assert(Core.PendingCount == 1);
    if (Remove) {
      Modem("+CPIN: REMOVED\r\n");
      assert(Answer(MBIM_STATUS_SIM_NOT_INSERTED));
    } else {
      Expect("AT", "");
      const uint64_t Due = Core.Pending[0].DueMs;
      Tick((uint32_t)(Due - Now - 1U));
      assert(Core.PendingCount == 1);
      Tick(1);
      assert(Answer(MBIM_STATUS_NOT_INITIALIZED));
    }
    assert(!Core.PendingCount && !Port.LinkUp);
  }
}

static void CheckProvisionedContexts(void) {
  static const uint8_t None[16] = MBIM_CONTEXT_TYPE_NONE_BYTES;
  static const uint8_t Mms[16] = MBIM_CONTEXT_TYPE_MMS_BYTES;
  const uint8_t *Info;
  uint8_t Extra[4] = {0};

  /* Before SIM initialization, Query and Set report NOT_INITIALIZED. */
  Initialize();
  Query(MBIM_CID_PROVISIONED_CONTEXTS);
  assert(Answer(MBIM_STATUS_NOT_INITIALIZED));
  SetProvisioned(MBIM_CONTEXT_ID_APPEND, Internet, "apn.one", "", "", 0, 0, "");
  assert(Answer(MBIM_STATUS_NOT_INITIALIZED));

  /* Synthetic test PLMN 00101 starts with 0 contexts. */
  Start();
  Discard();
  Command(Basic, MBIM_CID_PROVISIONED_CONTEXTS, MBIM_COMMAND_TYPE_QUERY, Extra, sizeof(Extra));
  assert(Answer(MBIM_STATUS_INVALID_PARAMETERS));
  Query(MBIM_CID_PROVISIONED_CONTEXTS);
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info) == 0);

  /* Set validation errors. */
  Command(Basic, MBIM_CID_PROVISIONED_CONTEXTS, MBIM_COMMAND_TYPE_SET, Extra, sizeof(Extra));
  assert(Answer(MBIM_STATUS_INVALID_PARAMETERS));
  SetProvisioned(MBIM_CONTEXT_ID_APPEND, Internet, "apn.one", "", "", MBIM_COMPRESSION_ENABLE, 0, "");
  assert(Answer(MBIM_STATUS_NO_DEVICE_SUPPORT));
  SetProvisioned(MBIM_CONTEXT_ID_APPEND, Internet, "apn.one", "", "", 2, 0, "");
  assert(Answer(MBIM_STATUS_INVALID_PARAMETERS));
  SetProvisioned(MBIM_CONTEXT_ID_APPEND, Internet, "apn.one", "", "", 0, MBIM_AUTH_PROTOCOL_MSCHAPV2, "");
  assert(Answer(MBIM_STATUS_NO_DEVICE_SUPPORT));
  SetProvisioned(MBIM_CONTEXT_ID_APPEND, Internet, "apn.one", "", "", 0, 0, "123");
  assert(Answer(MBIM_STATUS_INVALID_PARAMETERS));
  SetProvisioned(MBIM_CONTEXT_ID_APPEND, Internet, "apn.one", "", "", 0, 0, "4500A");
  assert(Answer(MBIM_STATUS_INVALID_PARAMETERS));
  SetProvisioned(MBIM_CONTEXT_ID_APPEND, Internet, "apn.one", "", "", 0, 0, "1234567");
  assert(Answer(MBIM_STATUS_INVALID_PARAMETERS));
  SetProvisioned(MBIM_CONTEXT_ID_APPEND, None, "", "", "", 0, 0, "");
  assert(Answer(MBIM_STATUS_INVALID_PARAMETERS));
  SetProvisioned(99, None, "", "", "", 0, 0, "");
  assert(Answer(MBIM_STATUS_INVALID_PARAMETERS));

  /* Append, Query, Update, empty-APN Connect fallback, Delete and MEMORY_FULL. */
  SetProvisioned(MBIM_CONTEXT_ID_APPEND, Internet, "apn.one", "u1", "p1", 0, MBIM_AUTH_PROTOCOL_PAP, "45005");
  assert(Answer(MBIM_STATUS_SUCCESS) && Get32(Message + 44) == 0);
  SetProvisioned(MBIM_CONTEXT_ID_APPEND, Mms, "mms.kr", "", "", 0, MBIM_AUTH_PROTOCOL_NONE, "");
  assert(Answer(MBIM_STATUS_SUCCESS) && Get32(Message + 44) == 0);
  Query(MBIM_CID_PROVISIONED_CONTEXTS);
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info) == 2);
  ProvisionedAt(Info, 0, 1, Internet, "apn.one", "u1", "p1", MBIM_AUTH_PROTOCOL_PAP);
  ProvisionedAt(Info, 1, 2, Mms, "mms.kr", "", "", MBIM_AUTH_PROTOCOL_NONE);

  SetProvisioned(1, Internet, "apn.updated", "user2", "pass2", 0, MBIM_AUTH_PROTOCOL_CHAP, "45005");
  assert(Answer(MBIM_STATUS_SUCCESS));
  Query(MBIM_CID_PROVISIONED_CONTEXTS);
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info) == 2);
  ProvisionedAt(Info, 0, 1, Internet, "apn.updated", "user2", "pass2", MBIM_AUTH_PROTOCOL_CHAP);

  /* Empty APN in MBIM_CID_CONNECT falls back to the matching provisioned context. */
  Connect(0, MBIM_ACTIVATION_COMMAND_ACTIVATE, Internet, "", "", "",
          MBIM_AUTH_PROTOCOL_NONE, MBIM_CONTEXT_IP_TYPE_DEFAULT);
  Expect("AT+EAPNLOCK=1", OK);
  Expect("AT+EAPNSET", OK);
  Expect("AT+EAPNSET=\"apn.updated\",1,\"user2\",\"pass2\"", OK);
  Expect(PARAMETERS("apn.updated", "2", "default", "IPV4V6", "2"), OK);
  Expect("AT+EAPNLOCK=0", OK);
  Expect("AT+EAPNACT=1,\"apn.updated\",\"default\",0",
         "+EIF: 202,ifup,1,10.5.6.7,1450\r\n+CGEV: ME PDN ACT 7\r\n" OK);
  Expect("AT+EIF=202, \"ifst\", \"up\", 1", OK);
  Expect("AT+EPDN=7,\"ifst\",20", "+EPDN: 7, \"new\", 7, 202, 1450, 1, \"10.5.6.7\"\r\n" OK);
  Expect("AT+CGCONTRDP=7", OK);
  assert(Answer(MBIM_STATUS_SUCCESS));
  Deactivate(0);
  Expect("AT+EAPNACT=0,7,1", "+CGEV: ME PDN DEACT 7\r\n" OK);
  assert(Answer(MBIM_STATUS_SUCCESS));
  Discard();

  /* Delete context 1 and fill to MEMORY_FULL. */
  SetProvisioned(1, None, "", "", "", 0, 0, "");
  assert(Answer(MBIM_STATUS_SUCCESS));
  Query(MBIM_CID_PROVISIONED_CONTEXTS);
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info) == 1);
  ProvisionedAt(Info, 0, 2, Mms, "mms.kr", "", "", MBIM_AUTH_PROTOCOL_NONE);
  for (unsigned K = 0; K < MBIM_CORE_PROVISIONED_CONTEXTS - 1U; ++K) {
    SetProvisioned(MBIM_CONTEXT_ID_APPEND, Internet, "fill.apn", "", "", 0, 0, "");
    assert(Answer(MBIM_STATUS_SUCCESS));
  }
  SetProvisioned(MBIM_CONTEXT_ID_APPEND, Internet, "overflow.apn", "", "", 0, 0, "");
  assert(Answer(MBIM_STATUS_MEMORY_FULL));

  /* Carrier auto-provisioning (SKT 45005), +EIAREG auto-update, host override,
     survival across modem reset, SIM removal, and SIM swap (KT 45008, LGU+ 45006). */
  Modem("+CPIN: REMOVED\r\n");
  Expect("AT+CPIN?", "+CME ERROR: 10\r\n");
  Query(MBIM_CID_PROVISIONED_CONTEXTS);
  assert(Answer(MBIM_STATUS_SIM_NOT_INSERTED));
  Modem("+ESIMS: 1\r\n");
  Expect("AT+CPIN?", "+CPIN: READY\r\n" OK);
  Expect("AT+CIMI", "450050000000001\r\n" OK);
  Expect("AT+ICCID?", "+ICCID: 8982050000000000001F\r\n" OK);
  Expect("AT+CNUM", OK);
  AttachDefault();
  Registration();
  SmsSetup();
  ImsQuery();
  Idle();
  Discard();
  Query(MBIM_CID_PROVISIONED_CONTEXTS);
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info) == 1);
  ProvisionedAt(Info, 0, 1, Internet, "lte.sktelecom.com", "", "", MBIM_AUTH_PROTOCOL_NONE);

  /* Live +EIAREG updates the auto-seeded entry (e.g. MVNO custom attach APN). */
  Modem("+EIAREG: ME ATTACH \"mvno.skt.example\",IPV4V6,0\r\n");
  Registration();
  Idle();
  Discard();
  Query(MBIM_CID_PROVISIONED_CONTEXTS);
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info) == 1);
  ProvisionedAt(Info, 0, 1, Internet, "mvno.skt.example", "", "", MBIM_AUTH_PROTOCOL_NONE);

  /* Host-modified entry is NOT overwritten by later +EIAREG and survives modem reset. */
  SetProvisioned(1, Internet, "user.custom.apn", "", "", 0, 0, "45005");
  assert(Answer(MBIM_STATUS_SUCCESS));
  Modem("+EIAREG: ME ATTACH \"mvno.skt.example\",IPV4V6,0\r\n");
  Registration();
  Idle();
  Discard();
  Query(MBIM_CID_PROVISIONED_CONTEXTS);
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info) == 1);
  ProvisionedAt(Info, 0, 1, Internet, "user.custom.apn", "", "", MBIM_AUTH_PROTOCOL_NONE);

  MbimCoreSetModemState(&Core, MbimModemFailed, ++Now);
  MbimCoreSetModemState(&Core, MbimModemBooting, ++Now);
  Modem("+EIND: 128\r\n");
  MbimCoreSetModemState(&Core, MbimModemReady, ++Now);
  Handshake();
  Settings();
  Expect("AT+CPIN?", "+CPIN: READY\r\n" OK);
  Expect("AT+CIMI", "450050000000001\r\n" OK);
  Expect("AT+ICCID?", "+ICCID: 8982050000000000001F\r\n" OK);
  Expect("AT+CNUM", OK);
  AttachDefault();
  Registration();
  SmsSetup();
  ImsQuery();
  Expect("AT+ECSQ", OK);
  Idle();
  Discard();
  Query(MBIM_CID_PROVISIONED_CONTEXTS);
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info) == 1);
  ProvisionedAt(Info, 0, 1, Internet, "user.custom.apn", "", "", MBIM_AUTH_PROTOCOL_NONE);

  /* Swap to KT (45008) then LG U+ (45006): old SIM contexts reset and re-seed. */
  Modem("+CPIN: REMOVED\r\n");
  Expect("AT+CPIN?", "+CME ERROR: 10\r\n");
  Modem("+ESIMS: 1\r\n");
  Expect("AT+CPIN?", "+CPIN: READY\r\n" OK);
  Expect("AT+CIMI", "450080000000002\r\n" OK);
  Expect("AT+ICCID?", "+ICCID: 8982080000000000002F\r\n" OK);
  Expect("AT+CNUM", OK);
  AttachDefault();
  Registration();
  SmsSetup();
  ImsQuery();
  Idle();
  Discard();
  Query(MBIM_CID_PROVISIONED_CONTEXTS);
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info) == 1);
  ProvisionedAt(Info, 0, 1, Internet, "lte.ktfwing.com", "", "", MBIM_AUTH_PROTOCOL_NONE);

  Modem("+CPIN: REMOVED\r\n");
  Expect("AT+CPIN?", "+CME ERROR: 10\r\n");
  Modem("+ESIMS: 1\r\n");
  Expect("AT+CPIN?", "+CPIN: READY\r\n" OK);
  Expect("AT+CIMI", "450060000000003\r\n" OK);
  Expect("AT+ICCID?", "+ICCID: 8982060000000000003F\r\n" OK);
  Expect("AT+CNUM", OK);
  AttachDefault();
  Registration();
  SmsSetup();
  ImsQuery();
  Idle();
  Discard();
  Query(MBIM_CID_PROVISIONED_CONTEXTS);
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info) == 1);
  ProvisionedAt(Info, 0, 1, Internet, "internet.lguplus.co.kr", "", "", MBIM_AUTH_PROTOCOL_NONE);
}

int main(void) {
  CheckAt();
  CheckAtRetryAndDrain();
  CheckDeadlines();
  CheckFragments();
  CheckDeviceCaps();
  CheckSilentModem();
  CheckStart();
  CheckBusySim();
  CheckSubscriberRecovery();
  CheckSubscriberTimeoutRecovery();
  CheckSubscriberReadRefusal();
  CheckIncompletePin();
  CheckSubscriberRetryLimits();
  CheckStartupQueries();
  CheckHostImsBlock();
  CheckConnectCancellation();
  CheckConnect();
  CheckAccessPoint();
  CheckRefusals();
  CheckNetworkRelease();
  CheckLteAttach();
  CheckConnectDuringInit();
  CheckInitConnectCancelled();
  CheckProvisionedContexts();
  CheckServices();
  CheckNetworkNoticeRetry();
  CheckPacketDetach();
  CheckRadioPreference();
  CheckRadio();
  CheckStandbyRegistration();
  CheckRadioResume();
  CheckStandbyLink();
  CheckProviders();
  CheckRegistration();
  CheckSignal();
  CheckPin();
  CheckSimRemoval();
  CheckSimRemovalDuringConnect();
  CheckReadyAfterIdle();
  CheckDeferredReady();
  CheckInterruptedConnect();
  CheckSms();
  CheckPhoneIms();
  CheckPhoneIncoming();
  CheckPhoneDial();
  CheckActiveVoiceLifetime();
  CheckPhoneSerialization();
  CheckPhoneSms();
  puts("MBIM: start-up, identity, SIM, registration, LTE attach, signal, sessions, SMS, IMS, calls and fragments passed");
  return 0;
}
