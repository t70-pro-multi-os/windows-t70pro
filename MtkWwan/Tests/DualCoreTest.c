/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Offline DSDS peer. Reuse the existing synthetic MBIM host and its
 * complete data bearer dialogue for slot zero. No transport outside RAM. */
#define main MbimSingleCoreTestMain
#include "MbimTransportTest.c"
#undef main

static MBIM_CORE Second;
static MBIM_ROUTES Routes;
static struct {
  char LastAt[AT_ENGINE_MAX_COMMAND];
  unsigned Writes;
} Other;

static bool WriteOther(void *Context, const uint8_t *Data, size_t Bytes) {
  assert(Context == &Other && Bytes > 1 && Bytes <= sizeof(Other.LastAt));
  assert(!Other.LastAt[0] && Data[Bytes - 1] == '\r');
  memcpy(Other.LastAt, Data, Bytes - 1);
  Other.LastAt[Bytes - 1] = 0;
  ++Other.Writes;
  return true;
}

static SIM_STATUS Status(void) {
  SIM_STATUS S;
  MbimLinesStatus(&Routes, &S);
  assert(S.Version == SIM_IO_VERSION);
  return S;
}

static SIM_TARGET Target(unsigned Slot) {
  assert(Slot < SIM_COUNT);
  return (SIM_TARGET){Slot, Status().Lines[Slot].Generation};
}

static void Quiescent(void) {
  assert(!Port.LastAt[0] && !Other.LastAt[0]);
  assert(AtEngineIdle(&Core.At) && AtEngineIdle(&Second.At));
}

static void ReplyAt(unsigned Slot, const char *Expected, const char *Reply, unsigned Line) {
  char *Text = Slot ? Other.LastAt : Port.LastAt;
  if (strcmp(Text, Expected)) {
    /* Never include an AT payload in the diagnostic. */
    fprintf(stderr, "DualCoreTest.c:%u unexpected command on slot %u (AT id %u)\n",
            Line, Slot, Routes.Lines[Slot]->Op.AtId);
    abort();
  }
  Text[0] = 0;
  MbimCoreAtReceive(Routes.Lines[Slot], Reply, strlen(Reply), ++Now);
  MbimLinesUpdate(&Routes, Now);
}
#define Reply(S, Cmd, Text) ReplyAt((S), (Cmd), (Text), __LINE__)

static void Network(unsigned S) {
  Reply(S, "AT+EGREG?", "+EGREG: 3,1,\"01\",\"02\",4096,\"00\",0,0\r\n" OK);
  Reply(S, "AT+EREG?", "+EREG: 3,1,\"01\",\"02\",4096,0,0\r\n" OK);
  Reply(S, "AT+COPS=3,2", OK);
  Reply(S, "AT+COPS?", "+COPS: 0,2,\"00101\",7\r\n" OK);
  Reply(S, "AT+COPS=3,0", OK);
  Reply(S, "AT+COPS?", "+COPS: 0,0,\"Test\",7\r\n" OK);
}

static void Strength(unsigned S) {
  Reply(S, "AT+ECSQ", S ? "+ECSQ: 0,99,-364,1,1,1,1,4096\r\n" OK
                         : "+ECSQ: 0,99,-284,1,1,1,1,4096\r\n" OK);
}

static void Card(unsigned S, unsigned CardId) {
  /* Deliberately short synthetic subscriber data, no physical identifiers. */
  char mock[] = "001010\r\n" OK;
  mock[5] = (char)('0' + CardId);
  Reply(S, "AT+CPIN?", "+CPIN: READY\r\n" OK);
  Reply(S, "AT+CIMI", mock);
  Reply(S, "AT+ICCID?", OK);
  Reply(S, "AT+CNUM", OK);
  Reply(S, "AT+EIAAPN=\"\",0", OK);
  Network(S);
  Reply(S, "AT+CMGF=0", OK);
  Reply(S, "AT+CNMI=1,1,0,0,1", OK);
  Reply(S, "AT+CPMS=\"SM\",\"SM\",\"SM\"", "+CPMS: 1,10,1,10,1,10\r\n" OK);
  Reply(S, "AT+CPMS?", "+CPMS: \"SM\",1,10,\"SM\",1,10,\"SM\",1,10\r\n" OK);
  Reply(S, "AT+CSCA?", OK);
  Reply(S, "AT+CIREG?", "+CIREG: 2,1,1\r\n" OK);
}

static void BootLine(unsigned S, bool Present, unsigned Mask) {
  MBIM_CORE *C = Routes.Lines[S];
  MbimCoreSetModemState(C, MbimModemReady, ++Now);
  Reply(S, "AT", OK);
  Reply(S, "ATE0Q0V1", OK);
  Reply(S, "AT+CMEE=1", OK);
  Reply(S, "AT+CGSN", OK);
  Reply(S, "AT+CGMR", "TEST\r\n" OK);
  Reply(S, "AT+CMER=1,0,0,2,0", OK);
  Reply(S, "AT+ESIMS=1", OK);
  if (!S) {
    Reply(S, "AT+ESADM=3", OK);
    Reply(S, "AT+EBOOT=0", OK);
    Reply(S, "AT+EPOC", OK);
    Reply(S, "AT+EFUN=0", OK);
  }
  Reply(S, "AT+EREG=3", OK);
  Reply(S, "AT+EGREG=3", OK);
  Reply(S, "AT+CGEREP=1,0", OK);
  Reply(S, "AT+EIAREG=1", OK);
  Reply(S, "AT+ECSQ=1", OK);
  if (S == Routes.DataSlot) {
    Reply(S, "AT+EDALLOW=1", OK);
    Reply(S, S ? "AT+EDALLOW=2,2" : "AT+EDALLOW=2,1", OK);
    Reply(S, "AT+ECNCFG=1,1,,0", OK);
  }
  Reply(S, "AT+CLIP=1", OK);
  Reply(S, "AT+CIREG=2", OK);
  if (!S) {
    const char *const Power[] = {"AT+EFUN=0", "AT+EFUN=1", "AT+EFUN=2", "AT+EFUN=3"};
    if (Mask == 2U) {
      /* The accepted SIM2-only intent can predate modem readiness. */
      Reply(S, Power[Mask], "+CME ERROR: 0\r\n");
      assert(!C->SwRadioOn && MbimCoreNextDeadline(C) == Now + 1000U);
      MbimCoreTick(C, Now += 1000U);
    }
    Reply(S, Power[Mask], OK);
    Reply(S, "AT+CFUN?", Mask ? "+CFUN: 1\r\n" OK : "+CFUN: 4\r\n" OK);
  }
  if (Present) Card(S, S + 1U);
  else Reply(S, "AT+CPIN?", "+CME ERROR: 10\r\n");
  Strength(S);
  assert(C->InitDone && C->SwRadioOn == ((Mask & (1U << S)) != 0));
}

static void BootPair(bool FirstCard, bool SecondCard) {
  const MBIM_CORE_IO Io = {.Context = &Other, .AtWrite = WriteOther};
  Initialize();
  memset(&Other, 0, sizeof(Other));
  MbimCoreInitialize(&Second, &Config, &Io);
  MbimCoreSetModemState(&Second, MbimModemBooting, Now);
  MbimLinesInitialize(&Routes, &Core, &Second, UINT64_C(0x12340000abcdef01));
  assert(!Status().Flags);
  Routes.Available = 2;
  BootLine(0, FirstCard, 3);
  BootLine(1, SecondCard, 3);
  Quiescent();
  SIM_STATUS S = Status();
  assert(S.Flags == SIM_DUAL && !S.DataSlot && !S.SwitchError);
  assert(S.Lines[0].State == (FirstCard ? SIM_READY : SIM_EMPTY));
  assert(S.Lines[1].State == (SecondCard ? SIM_READY : SIM_EMPTY));
  assert(S.Lines[0].Registered == FirstCard && S.Lines[1].Registered == SecondCard);
  assert(S.Lines[0].Phone.SmsReady == FirstCard && S.Lines[1].Phone.SmsReady == SecondCard);
  assert(Core.Opened && !Second.Opened && Core.Rssi == 21 && Second.Rssi == 11);
  Discard();
}

static void Event(unsigned S, const char *Text) {
  MbimLineUrc(Routes.Lines[S], (const uint8_t *)Text, strlen(Text), ++Now);
  MbimLinesUpdate(&Routes, Now);
}

static SIM_CALL CallFor(unsigned S, uint32_t Action) {
  SIM_CALL Call = {.Target = Target(S)};
  Call.Request.Version = MDM_PHONE_VERSION;
  Call.Request.Action = Action;
  Call.Request.Sequence = Status().Lines[S].Phone.Sequence;
  if (Action == MDM_PHONE_ACTION_DIAL) memcpy(Call.Request.Number, "555", 4);
  return Call;
}

static bool CallOn(unsigned S, uint32_t Action) {
  SIM_CALL Call = CallFor(S, Action);
  return MbimLineCall(&Routes, &Call, ++Now);
}

static void CheckStandbyEvents(void) {
  BootPair(true, true);
  MbimLinesSetExecutors(&Routes, SIM_COUNT);
  MbimLineDisplayPower(&Core, false);
  MbimLineDisplayPower(&Second, false);
  Event(0, "+EGREG: 1\r\n");
  Event(1, "+EREG: 1\r\n");
  Quiescent();
  Event(0, "+CMTI: \"SM\",1\r\n");
  Event(1, "+CRING: VOICE\r\n");
  assert(Status().Lines[0].SmsIndex == 2 && Status().Lines[1].Phone.State == MDM_PHONE_STATE_RINGING);
  Event(1, "NO CARRIER\r\n");
  Event(1, "+CPIN: REMOVED\r\n");
  Reply(1, "AT+CPIN?", "+CME ERROR: 10\r\n");
  MBIM_CORE_SNAPSHOT Snapshot;
  MbimCoreGetSnapshot(&Core, &Snapshot);
  assert(Snapshot.Standby[0] == (MbimStandbyDisplayOff | MbimStandbyRegisteredAtEntry));
  assert(Snapshot.Standby[1] == (Snapshot.Standby[0] | MbimStandbyRegistrationLost));
  assert(Status().Lines[0].Registered && Status().Lines[1].State == SIM_EMPTY);
  MbimLineDisplayPower(&Second, true);
  MbimCoreTick(&Second, ++Now);
  Quiescent();
}

static void CheckClientRebind(void) {
  BootPair(true, false);
  MbimLinesSetExecutors(&Routes, SIM_COUNT);
  Query(MBIM_CID_SUBSCRIBER_READY_STATUS);
  Reply(0, "AT+CPIN?", "+CME ERROR: 100\r\n");
  const uint8_t *Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info) == MBIM_SUBSCRIBER_READY_FAILURE && Core.SwRadioOn);
  const unsigned PeerWrites = Other.Writes;
  Open();
  Discard();
  Card(0, 1);
  Quiescent();
  assert(Status().Lines[0].State == SIM_READY && Status().Lines[0].Registered);
  assert(Status().Lines[1].State == SIM_EMPTY && Other.Writes == PeerWrites);

  /* The host also sends ON for a line it already believes to be on.
     Confirm the radio before changing a mask shared with its sibling. */
  Query(MBIM_CID_SUBSCRIBER_READY_STATUS);
  Reply(0, "AT+CPIN?", "+CME ERROR: 100\r\n");
  assert(Answer(MBIM_STATUS_SUCCESS));
  const uint32_t On = MBIM_RADIO_ON;
  Set(MBIM_CID_RADIO_STATE, &On, 1);
  Reply(0, "AT+CFUN?", "+CFUN: 1\r\n" OK);
  assert(Answer(MBIM_STATUS_SUCCESS));
  Card(0, 1);
  Quiescent();
  assert(Other.Writes == PeerWrites && Status().Lines[0].Registered);
}

static void CheckSlotTimeout(void) {
  BootPair(true, true);
  MbimLinesSetExecutors(&Routes, SIM_COUNT);
  const unsigned PeerWrites = Other.Writes;
  const uint32_t Generation = Target(1).Generation;
  Query(MBIM_CID_SUBSCRIBER_READY_STATUS);
  for (unsigned I = 0; I < 3; ++I) {
    Reply(0, "AT+CPIN?", "");
    Tick(5000);
    Tick(AT_ENGINE_DRAIN_MS);
    assert(Status().Lines[1].Registered && Target(1).Generation == Generation);
  }
  const uint64_t RetryAt = Core.SubscriberAt;
  assert(RetryAt > Now);
  Event(0, "+CPIN: REMOVED\r\n");
  Reply(0, "AT+CPIN?", "+CME ERROR: 10\r\n");
  Tick(60000);
  Quiescent();
  assert(!Core.SubscriberAt && Status().Lines[0].State == SIM_EMPTY);
  assert(Other.Writes == PeerWrites && Status().Lines[1].Registered && Target(1).Generation == Generation);
}

static void CheckDualCalls(void) {
  BootPair(true, true);
  Event(0, "+ECSQ: 0,99,-276,1,1,1,1,4096\r\n");
  Event(1, "+ECSQ: 0,99,-324,1,1,1,1,4096\r\n");
  assert(Core.Rssi == 22 && Second.Rssi == 16);
  unsigned FirstWrites = Port.Writes;
  Event(1, "+CIREGU: 0\r\n");
  assert(Status().Lines[1].Phone.Ims == MDM_PHONE_IMS_NOT_REGISTERED);
  assert(Status().Lines[0].Phone.Ims == MDM_PHONE_IMS_REGISTERED);
  assert(!CallOn(1, MDM_PHONE_ACTION_DIAL));
  Event(1, "+CIREGU: 1\r\n");
  assert(CallOn(1, MDM_PHONE_ACTION_DIAL));
  assert(Status().Lines[1].Phone.Pending == MDM_PHONE_ACTION_DIAL);
  assert(!CallOn(0, MDM_PHONE_ACTION_DIAL));
  Reply(1, "AT+CLCCS", OK);
  Reply(1, "ATD555;", OK);
  assert(Status().Lines[1].Phone.State == MDM_PHONE_STATE_DIALING);
  Reply(1, "AT+CLCCS", "+CLCCS: 1,0,0,0,0,1,4,0\r\n" OK);
  Event(1, "+ECPI: 1,6,0\r\n");
  assert(Status().Lines[1].Phone.State == MDM_PHONE_STATE_DIALING);
  Reply(1, "AT+CLCCS", "+CLCCS: 1,0,0,0,0,1,6,0\r\n" OK);
  assert(Status().Lines[1].Phone.State == MDM_PHONE_STATE_ACTIVE);
  assert(!CallOn(0, MDM_PHONE_ACTION_DIAL));
  assert(!MbimLinesSelect(&Routes, Target(1), ++Now));
  Event(0, "NO CARRIER\r\n");
  assert(Status().Lines[1].Phone.State == MDM_PHONE_STATE_ACTIVE);
  Event(1, "NO CARRIER\r\n");
  assert(!Status().Lines[1].Phone.State && !Status().Lines[1].Phone.Number[0]);

  Event(1, "RI");
  assert(!Status().Lines[1].Phone.State);
  Event(1, "NG\r\n+CLIP: \"555\",129\r\n");
  assert(Status().Lines[1].Phone.State == MDM_PHONE_STATE_RINGING);
  assert(!strcmp(Status().Lines[1].Phone.Number, "555"));
  assert(!Status().Lines[0].Phone.State && !Status().Lines[0].Phone.Number[0]);
  assert(!CallOn(0, MDM_PHONE_ACTION_ANSWER));
  assert(CallOn(1, MDM_PHONE_ACTION_ANSWER));
  Reply(1, "AT+CLCCS", LIST_RING OK);
  Reply(1, "ATA", OK);
  assert(Status().Lines[1].Phone.State == MDM_PHONE_STATE_RINGING);
  Reply(1, "AT+CLCCS", LIST_ACTIVE OK);
  assert(Status().Lines[1].Phone.State == MDM_PHONE_STATE_ACTIVE);
  assert(CallOn(1, MDM_PHONE_ACTION_HANGUP));
  Reply(1, "AT+CLCCS", LIST_ACTIVE OK);
  Reply(1, "AT+CHLD=13", OK);
  Reply(1, "AT+CLCCS", OK);
  assert(!Status().Lines[1].Phone.State && !Status().Lines[1].Phone.Pending);
  assert(Port.Writes == FirstWrites);
  Quiescent();
}

enum { ReaderA = 71, ReaderB = 72 };

static bool SmsOn(unsigned Slot, unsigned Owner, const SIM_SMS_REQUEST *Request,
                  SIM_SMS_REPLY *Result) {
  return MbimLineSms(Routes.Lines[Slot], Owner, Request, Result, ++Now);
}

static SIM_SMS_REQUEST ReadRequest(unsigned Slot, uint32_t Index) {
  return (SIM_SMS_REQUEST){.Target = Target(Slot), .Action = SIM_SMS_INDEX, .Index = Index};
}

static SIM_SMS_REQUEST BeginRead(unsigned Slot, unsigned Owner, uint32_t Index) {
  SIM_SMS_REQUEST Req = ReadRequest(Slot, Index);
  SIM_SMS_REPLY Out;
  assert(SmsOn(Slot, Owner, &Req, &Out));
  assert(Out.State == SIM_SMS_WAITING && Out.Ticket && !Out.Count && !Out.Bytes);
  return (SIM_SMS_REQUEST){.Target = Req.Target, .Action = SIM_SMS_FETCH, .Ticket = Out.Ticket};
}

/* Synthetic SMS-DELIVER records with different data at the same store index. */
#define DELIVER "000002815500046210100000000001"
#define DELIVERY_A "+CMGR: 0,,15\r\n" DELIVER "41\r\n" OK
#define DELIVERY_B "+CMGR: 0,,15\r\n" DELIVER "42\r\n" OK

static void CheckPdu(const SIM_SMS_REPLY *Out, uint32_t Index, uint8_t Last) {
  const uint8_t Expected[] = {0, 0, 2, 0x81, 0x55, 0, 4, 0x62, 0x10, 0x10,
                              0, 0, 0, 0, 1, Last};
  assert(Out->State == SIM_SMS_DONE && !Out->Error && Out->Index == Index);
  assert(Out->Bytes == sizeof(Expected) && !memcmp(Out->Pdu, Expected, sizeof(Expected)));
}

static void CheckDualSms(void) {
  BootPair(true, true);
  Event(0, "+CMTI: \"SM\",3\r\n");
  Event(1, "+CMTI: \"SM\",3\r\n");
  SIM_STATUS S = Status();
  assert(S.Lines[0].SmsIndex == 4 && S.Lines[1].SmsIndex == 4);
  assert(S.Lines[0].Phone.SmsEvents == 1 && S.Lines[1].Phone.SmsEvents == 1);
  SIM_SMS_REPLY Out;
  SIM_SMS_REQUEST A = BeginRead(0, ReaderA, 4);
  SIM_SMS_REQUEST B = BeginRead(1, ReaderB, 4);
  assert(!MbimLinesSelect(&Routes, Target(1), ++Now));
  assert(!SmsOn(1, ReaderA, &B, &Out) && !SmsOn(0, ReaderB, &B, &Out));
  assert(SmsOn(1, ReaderB, &B, &Out) && Out.State == SIM_SMS_WAITING);
  /* A partial command and separate class-0 notification on one slot. */
  Reply(1, "AT+CMGR=3", "+CMGR: 0,,15\r\n" DELIVER);
  Event(1, "+CMT: ,15\r\n00000281550014");
  Reply(0, "AT+CMGR=3", DELIVERY_A);
  MbimCoreAtReceive(&Second, "42\r\n" OK, 8, ++Now);
  Event(1, "621010000000000143\r\n");
  assert(SmsOn(1, ReaderB, &B, &Out) && Out.Count == 1);
  CheckPdu(&Out, 4, 0x42);
  assert(!SmsOn(1, ReaderA, &B, &Out));
  assert(SmsOn(0, ReaderA, &A, &Out) && Out.Count == 1);
  CheckPdu(&Out, 4, 0x41);
  B.Offset = 1;
  assert(!SmsOn(1, ReaderB, &B, &Out));
  assert(Status().Lines[0].SmsIndex == 4 && Status().Lines[1].SmsIndex == UINT32_MAX);
  assert(Status().Lines[1].Phone.SmsEvents == 2);
  SIM_SMS_REQUEST Flash = ReadRequest(1, UINT32_MAX);
  assert(SmsOn(1, ReaderB, &Flash, &Out) && Out.State == SIM_SMS_DONE && Out.Count == 1);
  assert(Out.Index == UINT32_MAX && Out.Bytes == 16 && Out.Pdu[6] == 0x14 && Out.Pdu[15] == 0x43);
  B.Offset = 0;
  assert(!SmsOn(1, ReaderB, &B, &Out));
  SIM_SMS_REQUEST List = {.Target = Target(1), .Action = SIM_SMS_UNREAD};
  assert(SmsOn(1, ReaderB, &List, &Out) && Out.State == SIM_SMS_WAITING);
  Reply(1, "AT+CMGL=0", "+CMGL: 3,0,,15\r\n" DELIVER "42\r\n"
                       "+CMGL: 6,0,,15\r\n" DELIVER "44\r\n" OK);
  List.Action = SIM_SMS_FETCH;
  List.Ticket = Out.Ticket;
  assert(SmsOn(1, ReaderB, &List, &Out) && Out.Count == 2);
  CheckPdu(&Out, 4, 0x42);
  List.Offset = 1;
  assert(SmsOn(1, ReaderB, &List, &Out));
  CheckPdu(&Out, 7, 0x44);
  List.Offset = 2;
  assert(!SmsOn(1, ReaderB, &List, &Out));
  Quiescent();
}

static void CheckSend(void) {
  BootPair(true, true);
  unsigned FirstWrites = Port.Writes, SecondWrites = Other.Writes;
  SIM_SMS_REQUEST Send = {.Target = Target(1), .Action = SIM_SMS_SEND, .Bytes = 10,
                          .Pdu = {0, 1, 0, 2, 0x81, 0x55, 0, 4, 1, 0x41}};
  SIM_SMS_REPLY Out;
  assert(!SmsOn(0, ReaderB, &Send, &Out) && !SmsOn(1, 0, &Send, &Out));
  Send.Pdu[1] = 0; /* DELIVER cannot be submitted */
  assert(!SmsOn(1, ReaderB, &Send, &Out));
  Send.Pdu[1] = 1;
  assert(SmsOn(1, ReaderB, &Send, &Out) && Out.State == SIM_SMS_WAITING);
  SIM_SMS_REQUEST FetchReq = {.Target = Send.Target, .Action = SIM_SMS_FETCH, .Ticket = Out.Ticket};
  assert(!SmsOn(1, ReaderA, &Send, &Out));
  assert(SmsOn(1, ReaderB, &FetchReq, &Out) && Out.State == SIM_SMS_WAITING);
  Reply(1, "AT+CMGS=9,\"00010002815500040141\"", "+CMGS: 42\r\n" OK);
  assert(SmsOn(1, ReaderB, &FetchReq, &Out) && Out.State == SIM_SMS_DONE);
  assert(!Out.Error && !Out.Count && !Out.Bytes);
  assert(!SmsOn(1, ReaderA, &FetchReq, &Out));
  assert(SmsOn(1, ReaderB, &Send, &Out));
  FetchReq.Ticket = Out.Ticket;
  Reply(1, "AT+CMGS=9,\"00010002815500040141\"", "+CMS ERROR: 332\r\n");
  assert(SmsOn(1, ReaderB, &FetchReq, &Out) && Out.State == SIM_SMS_ERROR);
  assert(Out.Error == MBIM_STATUS_SMS_NETWORK_TIMEOUT);
  MbimCoreTick(&Second, Now += 60000U);
  assert(!SmsOn(1, ReaderB, &FetchReq, &Out));
  assert(Port.Writes == FirstWrites && Other.Writes == SecondWrites + 2);
  Quiescent();

  /* The line is busy querying registration when a change indication
   * arrives. The queued PDU must not reach a card of unknown identity. */
  Event(1, "+EGREG: 1\r\n");
  assert(SmsOn(1, ReaderB, &Send, &Out) && Out.State == SIM_SMS_WAITING);
  FetchReq.Ticket = Out.Ticket;
  Event(1, "+ESIMS: 1\r\n");
  Network(1);
  assert(SmsOn(1, ReaderB, &FetchReq, &Out) && Out.State == SIM_SMS_ERROR);
  assert(Out.Error == MBIM_STATUS_NOT_INITIALIZED);
  assert(!SmsOn(1, ReaderB, &Send, &Out));
  Card(1, 4);
  assert(!SmsOn(1, ReaderB, &Send, &Out) && !SmsOn(1, ReaderB, &FetchReq, &Out));
  assert(Port.Writes == FirstWrites);
  Quiescent();
}

/* A late modem response belongs to the removed card even when the new
 * card reuses the same store index. The other physical inbox survives. */
static void CheckReplacement(void) {
  BootPair(true, true);
  SIM_SMS_REPLY Out;
  SIM_TARGET Original = Target(1);
  SIM_SMS_REQUEST First = BeginRead(0, ReaderA, 4);
  Reply(0, "AT+CMGR=3", DELIVERY_A);
  Event(1, "+CMTI: \"SM\",3\r\n");
  SIM_SMS_REQUEST Old = BeginRead(1, ReaderB, 4);
  Event(1, "+CPIN: REMOVED\r\n");
  SIM_STATUS S = Status();
  assert(S.Lines[1].State == SIM_EMPTY && !S.Lines[1].SmsIndex && !S.Lines[1].Phone.SmsEvents);
  assert(S.Lines[1].Generation != Original.Generation);
  assert(S.Lines[0].Generation == First.Target.Generation);
  Reply(1, "AT+CMGR=3", DELIVERY_B);
  Reply(1, "AT+CPIN?", "+CME ERROR: 10\r\n");
  assert(!SmsOn(1, ReaderB, &Old, &Out));
  assert(!MbimLinesSelect(&Routes, Target(1), ++Now));
  assert(!CallOn(1, MDM_PHONE_ACTION_DIAL));
  Event(1, "+ESIMS: 1\r\n");
  Card(1, 3);
  assert(Status().Lines[1].State == SIM_READY && Status().Lines[1].Registered);
  assert(!SmsOn(1, ReaderB, &Old, &Out));
  SIM_CALL Stale = CallFor(1, MDM_PHONE_ACTION_DIAL);
  Stale.Target = Original; /* even with the current call sequence */
  assert(!MbimLineCall(&Routes, &Stale, ++Now));
  assert(!MbimLinesSelect(&Routes, Original, ++Now));
  SIM_SMS_REQUEST New = BeginRead(1, ReaderB, 4);
  Reply(1, "AT+CMGR=3", "+CMGR: 0,,15\r\n" DELIVER "45\r\n" OK);
  assert(!SmsOn(1, ReaderB, &Old, &Out));
  assert(SmsOn(1, ReaderB, &New, &Out));
  CheckPdu(&Out, 4, 0x45);
  assert(SmsOn(0, ReaderA, &First, &Out));
  CheckPdu(&Out, 4, 0x41);
  Quiescent();
}

static const uint8_t *ExtensionAnswer(uint32_t Cid, uint32_t Expected, uint32_t Size) {
  const uint8_t *P = Answer(Expected);
  assert(P && !memcmp(Message + 20, Extensions, 16) && Get32(Message + 36) == Cid);
  assert(Get32(Message + 44) == Size && Get32(Message + 4) == INFO + Size);
  return P;
}

static void SlotInfo(uint32_t Slot, uint32_t Expected) {
  uint8_t Arg[4];
  Put32(Arg, Slot);
  Command(Extensions, 8, MBIM_COMMAND_TYPE_QUERY, Arg, sizeof(Arg));
  const uint8_t *P = ExtensionAnswer(8, MBIM_STATUS_SUCCESS, 8);
  assert(Get32(P) == Slot && Get32(P + 4) == Expected);
}

static void Mapping(const uint8_t *P, uint32_t Slot) {
  assert(Get32(P) == 1 && Get32(P + 4) == 12 && Get32(P + 8) == 4 && Get32(P + 12) == Slot);
}

static void SetMapping(uint32_t Slot, uint32_t Offset) {
  uint8_t Data[16];
  Put32(Data, 1);
  Put32(Data + 4, Offset);
  Put32(Data + 8, 4);
  Put32(Data + 12, Slot);
  Command(Extensions, 7, MBIM_COMMAND_TYPE_SET, Data, sizeof(Data));
}

/* Windows MB Multi-SIM Operations. Use literal wire CIDs and offsets to
 * catch regressions in both the advertised IDs and the actual replies. */
static void CheckMultiSimCids(void) {
  BootPair(true, false);
  Query(MBIM_CID_DEVICE_SERVICES);
  const uint8_t *P = Answer(MBIM_STATUS_SUCCESS);
  assert(P && Get32(P) == 3);
  uint32_t Bytes = Get32(Message + 44);
  unsigned Mask = 0;
  for (unsigned I = 0; I < Get32(P); ++I) {
    uint32_t At = Get32(P + 8 + 8 * I), Size = Get32(P + 12 + 8 * I);
    assert(At <= Bytes && Size <= Bytes - At && Size >= 28);
    if (memcmp(P + At, Extensions, 16)) continue;
    uint32_t Count = Get32(P + At + 24);
    assert(Count == (Size - 28) / 4);
    for (unsigned J = 0; J < Count; ++J) {
      uint32_t Id = Get32(P + At + 28 + 4 * J);
      if (Id >= 5 && Id <= 8) Mask |= 1U << (Id - 5U);
    }
  }
  assert(Mask == 15);
  QueryExtension(5);
  P = ExtensionAnswer(5, MBIM_STATUS_SUCCESS, 20);
  assert(Get32(P) == 1 && Get32(P + 4) == 2 && Get32(P + 8) == 1);
  assert(Get32(P + 12) == 0xabcdef01U && Get32(P + 16) == 0x12340000U);
  QueryExtension(6);
  P = Answer(MBIM_STATUS_SUCCESS);
  assert(P && !memcmp(Message + 20, Extensions, 16) && Get32(Message + 36) == 6);
  assert(Get32(Message + 44) >= 68 && Get32(P + 64) == 0); /* executor index */
  assert(Get32(P + 12) == MBIM_SIM_CLASS_REMOVABLE && Get32(P + 28) == Config.MaxSessions);
  assert(Get32(P + 48) >= 68 && TextIs(P, 48, "TEST") && TextIs(P, 56, "HW"));
  QueryExtension(7);
  Mapping(ExtensionAnswer(7, MBIM_STATUS_SUCCESS, 16), 0);
  SetMapping(1, 8); /* offset into the reference table */
  Mapping(ExtensionAnswer(7, MBIM_STATUS_INVALID_PARAMETERS, 16), 0);
  SetMapping(2, 12);
  Mapping(ExtensionAnswer(7, MBIM_STATUS_INVALID_PARAMETERS, 16), 0);
  /* Windows host may select an empty slot (e.g. to inspect/unlock it). */
  SetMapping(1, 12);
  MbimLinesUpdate(&Routes, Now);
  Reply(0, "AT+EDALLOW=0", OK);
  Reply(1, "AT+EDALLOW=2,2", OK);
  {
    size_t Length;
    bool More;
    assert(MbimCoreFetchResponse(&Second, Message, sizeof(Message), &Length, &More) == MbimCoreOk);
    assert(Get32(Message) == MBIM_COMMAND_DONE && Get32(Message + 36) == 7 && !Get32(Message + 40));
    Mapping(Message + INFO, 1);
    while (MbimCoreFetchResponse(&Second, Message, sizeof(Message), &Length, &More) == MbimCoreOk) {}
  }
  Reply(1, "AT+CPIN?", "+CME ERROR: 10\r\n");
  Strength(1);
  assert(Status().DataSlot == 1);
  /* Switch back to slot 0 from empty slot 1. */
  {
    uint8_t Data[16];
    Put32(Data, 1); Put32(Data + 4, 12); Put32(Data + 8, 4); Put32(Data + 12, 0);
    uint8_t Msg[48 + sizeof(Data)];
    Put32(Msg, MBIM_COMMAND_MSG); Put32(Msg + 4, sizeof(Msg)); Put32(Msg + 8, ++Tid);
    Put32(Msg + 12, 1); Put32(Msg + 16, 0);
    memcpy(Msg + 20, Extensions, 16);
    Put32(Msg + 36, 7); Put32(Msg + 40, MBIM_COMMAND_TYPE_SET); Put32(Msg + 44, sizeof(Data));
    memcpy(Msg + 48, Data, sizeof(Data));
    assert(MbimCoreSubmitFragment(&Second, Msg, sizeof(Msg), ++Now) == MbimCoreOk);
  }
  MbimLinesUpdate(&Routes, Now);
  Reply(0, "AT+EDALLOW=2,1", OK);
  Reply(0, "AT+EDALLOW=1", OK);
  Reply(0, "AT+ECNCFG=1,1,,0", OK);
  Mapping(ExtensionAnswer(7, MBIM_STATUS_SUCCESS, 16), 0);
  Discard();
  Reply(0, "AT+EIAAPN=\"\",0", OK);
  Network(0);
  Strength(0);
  assert(Status().DataSlot == 0);
  SlotInfo(0, 5);
  SlotInfo(1, 3);
  QueryExtension(8); /* missing slot index */
  ExtensionAnswer(8, MBIM_STATUS_INVALID_PARAMETERS, 0);
  Event(1, "+ESIMS: 1\r\n");
  Card(1, 2);
  P = Indication(8);
  assert(P && !memcmp(Message + 20, Extensions, 16));
  assert(Get32(P) == 1 && Get32(P + 4) == 5);
  SlotInfo(1, 5);
  Quiescent();
}

static void CheckBusyData(void) {
  BootPair(true, true);
  Bearer();
  Discard();
  assert(Status().Flags & SIM_CONNECTED);
  /* Switching while connected tears down active data sessions cleanly. */
  SetMapping(1, 12);
  assert(Status().Flags & SIM_SWITCHING);
  MbimLinesUpdate(&Routes, Now);
  Reply(0, "AT+EAPNACT=0,5,1", "+CGEV: ME PDN DEACT 5\r\n" OK);
  assert(!(Status().Flags & SIM_CONNECTED));
  Reply(0, "AT+EDALLOW=0", OK);
  Reply(1, "AT+EDALLOW=2,2", OK);
  Reply(1, "AT+EDALLOW=1", OK);
  Reply(1, "AT+ECNCFG=1,1,,0", OK);
  assert(Status().DataSlot == 1 && !(Status().Flags & SIM_SWITCHING));
  {
    size_t Length;
    bool More, SawDone = false, SawDeact = false;
    unsigned Seen = 0;
    while (MbimCoreFetchResponse(&Second, Message, sizeof(Message), &Length, &More) == MbimCoreOk) {
      if (Get32(Message) == MBIM_COMMAND_DONE) {
        assert(!SawDone && Get32(Message + 36) == 7 && !Get32(Message + 40));
        Mapping(Message + INFO, 1);
        SawDone = true;
      } else if (Get32(Message) == MBIM_INDICATE_STATUS_MSG) {
        uint32_t Cid = Get32(Message + 36);
        if (!memcmp(Message + 20, Basic, 16)) {
          if (Cid == MBIM_CID_CONNECT) SawDeact = true;
          if (Cid == MBIM_CID_RADIO_STATE) Seen |= 1U;
          if (Cid == MBIM_CID_SUBSCRIBER_READY_STATUS) Seen |= 2U;
          if (Cid == MBIM_CID_REGISTER_STATE) Seen |= 4U;
          if (Cid == MBIM_CID_PACKET_SERVICE) Seen |= 8U;
          if (Cid == MBIM_CID_SIGNAL_STATE) Seen |= 16U;
        }
      }
    }
    assert(SawDone && SawDeact && (Seen & 31U) == 31U);
  }
  Reply(1, "AT+EIAAPN=\"\",0", OK);
  Network(1);
  Strength(1);
  Quiescent();
}

static void CheckRollback(void) {
  BootPair(true, true);
  SetMapping(1, 12);
  assert((Status().Flags & SIM_SWITCHING) && !Fetch());
  MbimLinesUpdate(&Routes, Now);
  Reply(0, "AT+EDALLOW=0", OK);
  Reply(1, "AT+EDALLOW=2,2", OK);
  Reply(1, "AT+EDALLOW=1", OK);
  Reply(1, "AT+ECNCFG=1,1,,0", "ERROR\r\n");
  assert(Status().Flags & SIM_SWITCHING);
  Reply(1, "AT+EDALLOW=0", OK);
  Reply(0, "AT+EDALLOW=2,1", OK);
  assert(!Fetch()); /* restore is still waiting for enable */
  Reply(0, "AT+EDALLOW=1", OK);
  Mapping(ExtensionAnswer(7, MBIM_STATUS_FAILURE, 16), 0);
  assert(Status().SwitchError == MBIM_STATUS_FAILURE && !Routes.Uncertain);
  assert(Status().Flags == SIM_DUAL && !Status().DataSlot && Core.Opened && !Second.Opened);
  Quiescent();

  /* A failed rollback must fence packet activation until the selected
   * executor is known again. */
  assert(MbimLinesSelect(&Routes, Target(1), ++Now));
  MbimLinesUpdate(&Routes, Now);
  Reply(0, "AT+EDALLOW=0", OK);
  Reply(1, "AT+EDALLOW=2,2", "ERROR\r\n");
  Reply(0, "AT+EDALLOW=2,1", "ERROR\r\n");
  assert(Routes.Uncertain && Status().SwitchError && !Status().DataSlot);
  Activate(0);
  assert(Answer(MBIM_STATUS_NOT_INITIALIZED));
  Quiescent();
}

static void CheckSwitch(bool ViaHost) {
  BootPair(ViaHost, true); /* local selection must also work with only SIM2 inserted */
  SIM_TARGET Old = Target(0), Next = Target(1);
  SIM_SMS_REQUEST Saved = BeginRead(1, ReaderB, 4);
  SIM_SMS_REPLY Out;
  Reply(1, "AT+CMGR=3", DELIVERY_B);
  Event(1, "+CMTI: \"SM\",3\r\n");
  Discard();
  uint32_t MappingTid = 0;
  if (ViaHost) {
    SetMapping(1, 12);
    MappingTid = Tid;
    assert(!Fetch()); /* command completion waits for commit */
    QueryExtension(7);
    Mapping(ExtensionAnswer(7, MBIM_STATUS_SUCCESS, 16), 0);
  } else {
    assert(MbimLinesSelect(&Routes, Next, ++Now));
  }
  assert(Status().Flags & SIM_SWITCHING);
  assert(!MbimLinesSelect(&Routes, Next, ++Now));
  assert(!CallOn(1, MDM_PHONE_ACTION_DIAL));
  assert(!SmsOn(1, ReaderB, &Saved, &Out));
  MbimLinesUpdate(&Routes, Now);
  if (ViaHost) Reply(0, "AT+EDALLOW=0", OK);
  else assert(!Port.LastAt[0]); /* empty slot has no data session to release */
  Reply(1, "AT+EDALLOW=2,2", OK);
  Reply(1, "AT+EDALLOW=1", OK);
  assert(Status().DataSlot == 0 && (Status().Flags & SIM_SWITCHING));
  assert(Core.Opened && !Second.Opened && !Fetch());
  Reply(1, "AT+ECNCFG=1,1,,0", OK);
  assert(Status().DataSlot == 1 && Status().Flags == SIM_DUAL && !Status().SwitchError);
  assert(!Core.Opened && Second.Opened && !Fetch());
  if (ViaHost) {
    /* Fetch through the new owner, using the original transaction ID. */
    size_t Length;
    bool More;
    assert(MbimCoreFetchResponse(&Second, Message, sizeof(Message), &Length, &More) == MbimCoreOk);
    assert(Length == INFO + 16 && Get32(Message) == MBIM_COMMAND_DONE);
    assert(Get32(Message + 8) == MappingTid && !memcmp(Message + 20, Extensions, 16));
    assert(Get32(Message + 36) == 7 && !Get32(Message + 40) && Get32(Message + 44) == 16);
    Mapping(Message + INFO, 1);
  }
  Reply(1, "AT+EIAAPN=\"\",0", OK);
  Network(1);
  Strength(1);
  assert(Status().Lines[1].SmsIndex == 4 && !Status().Lines[0].SmsIndex);
  assert(!SmsOn(1, ReaderB, &Saved, &Out));
  assert(Target(0).Generation != Old.Generation && Target(1).Generation != Next.Generation);
  assert(!MbimLinesSelect(&Routes, Old, ++Now));
  assert(!MbimLinesSelect(&Routes, Next, ++Now));
  assert(MbimLinesSelect(&Routes, Target(1), ++Now)); /* idempotent */
  assert(!(Status().Flags & SIM_SWITCHING));
  Quiescent();
}

static void CheckInterruptedSwitch(void) {
  BootPair(true, true);
  assert(MbimLinesSelect(&Routes, Target(1), ++Now));
  MbimLinesUpdate(&Routes, Now);
  Reply(0, "AT+EDALLOW=0", OK);
  Event(1, "RING\r\n");
  Reply(1, "AT+EDALLOW=2,2", OK);
  Reply(0, "AT+EDALLOW=2,1", OK);
  Reply(0, "AT+EDALLOW=1", OK);
  assert(Status().SwitchError == MBIM_STATUS_BUSY && !Status().DataSlot && !Routes.Uncertain);
  assert(Status().Lines[1].Phone.State == MDM_PHONE_STATE_RINGING);
  Quiescent();

  BootPair(true, true);
  assert(MbimLinesSelect(&Routes, Target(1), ++Now));
  MbimLinesUpdate(&Routes, Now);
  Event(1, "+CPIN: REMOVED\r\n");
  Reply(0, "AT+EDALLOW=0", OK);
  assert(!(Status().Flags & SIM_SWITCHING) && Status().SwitchError && Routes.Uncertain);
  assert(!Status().DataSlot && Status().Lines[1].State == SIM_EMPTY);
  MbimCoreTick(&Second, ++Now);
  Reply(1, "AT+CPIN?", "+CME ERROR: 10\r\n");
  Quiescent();
}

static void CheckExpiredSwitchReply(void) {
  BootPair(true, true);
  Bearer();
  Discard();
  SetMapping(1, 12);
  MbimLinesUpdate(&Routes, Now);
  assert(Routes.SwitchStep && Core.Op.InFlight);
  assert(MbimCoreNextDeadline(&Core) == Routes.SwitchDue);
  MbimLinesUpdate(&Routes, Now = Routes.SwitchDue);
  assert(!Routes.SwitchStep && !Routes.Uncertain);
  Mapping(ExtensionAnswer(7, MBIM_STATUS_FAILURE, 16), 0);

  BeginRead(0, ReaderA, 4);
  SetMapping(1, 12);
  MbimLinesUpdate(&Routes, ++Now);
  /* The old DEACT result must not advance the new switch past the
     accepted SMS request or change the modem data assignment. */
  Reply(0, "AT+EAPNACT=0,5,1", OK);
  Reply(0, "AT+CMGR=3", DELIVERY_A);
  Reply(0, "AT+EDALLOW=0", OK);
  Reply(1, "AT+EDALLOW=2,2", OK);
  Reply(1, "AT+EDALLOW=1", OK);
  Reply(1, "AT+ECNCFG=1,1,,0", OK);
  assert(Routes.DataSlot == 1 && !Routes.SwitchStep && !Routes.Uncertain);
}

static void CheckRememberedDataSlot(void) {
  const MBIM_CORE_IO Io = {.Context = &Other, .AtWrite = WriteOther};
  Initialize();
  memset(&Other, 0, sizeof(Other));
  MbimCoreInitialize(&Second, &Config, &Io);
  MbimCoreSetModemState(&Second, MbimModemBooting, Now);
  MbimLinesInitialize(&Routes, &Core, &Second, 9);
  Core.Opened = false;
  Second.Opened = true;
  Routes.DataSlot = 1;
  Routes.Available = 2;
  BootLine(0, true, 3);
  BootLine(1, true, 3);
  Quiescent();
  SIM_STATUS S = Status();
  assert(S.DataSlot == 1 && S.Lines[0].Registered && S.Lines[1].Registered);
  assert(S.Lines[0].Phone.Ims == MDM_PHONE_IMS_REGISTERED && S.Lines[1].Phone.SmsReady);
  Event(0, "RING\r\n");
  assert(Status().Lines[0].Phone.State == MDM_PHONE_STATE_RINGING && !Status().Lines[1].Phone.State);
}

static void CheckOnlySecond(void) {
  BootPair(false, true);
  assert(MbimLinesSelect(&Routes, Target(1), ++Now));
  MbimLinesUpdate(&Routes, Now);
  Reply(1, "AT+EDALLOW=2,2", OK);
  Reply(1, "AT+EDALLOW=1", OK);
  Reply(1, "AT+ECNCFG=1,1,,0", OK);
  assert(Status().DataSlot == 1 && !Status().SwitchError && !Port.LastAt[0]);
  Reply(1, "AT+EIAAPN=\"\",0", OK);
  Network(1);
  Strength(1);
  Quiescent();
}

/* A quick tray change may leave only a new subscriber notification. */
static void CheckLiveReplacement(void) {
  BootPair(true, true);
  MbimLinesSetExecutors(&Routes, SIM_COUNT);
  Bearer();
  Discard();
  SIM_TARGET Old = Target(0), Peer = Target(1);
  unsigned OtherWrites = Other.Writes;
  Event(0, "+ESIMS: 1\r\n");
  Reply(0, "AT+CPIN?", "+CPIN: READY\r\n" OK);
  Reply(0, "AT+CIMI", "001014\r\n" OK);
  Reply(0, "AT+ICCID?", OK);
  Reply(0, "AT+CNUM", OK);
  assert(Port.LinkDown == 1 && !(Status().Flags & SIM_CONNECTED));
  assert(!Status().Lines[0].Registered && Target(0).Generation != Old.Generation);
  assert(Target(1).Generation == Peer.Generation && Status().Lines[1].Registered);
  assert(Other.Writes == OtherWrites);
  const uint8_t *Info = Indication(MBIM_CID_SUBSCRIBER_READY_STATUS);
  assert(Info && Get32(Info) == MBIM_SUBSCRIBER_READY_INITIALIZED && TextIs(Info, 4, "001014"));
  AttachDefault();
  Network(0);
  SmsSetup();
  ImsQuery();
  assert(Status().Lines[0].Registered && Routes.DataSlot == 0);
  Bearer();
  assert(Port.LinkUp == 2 && (Status().Flags & SIM_CONNECTED));
  Quiescent();
}

/* A partial event must not survive a confirmed card replacement. */
static void CheckPartialUrcOnSwap(void) {
  BootPair(true, true);
  SIM_TARGET Original = Target(1);
  Event(1, "+ESIMS: 1\r\n");
  Event(1, "+CMT: ,15\r\n");
  Card(1, 4);
  assert(Target(1).Generation != Original.Generation);
  Event(1, DELIVER "43\r\n"); /* late PDU for the old header */
  assert(!Status().Lines[1].Phone.SmsEvents && !Status().Lines[1].SmsIndex);
  Quiescent();
}

static void SubmitTo(MBIM_CORE *C, const uint8_t *Service, uint32_t Cid,
                     uint32_t Type, const void *Info, uint32_t Len) {
  uint8_t Msg[256];
  assert(48U + Len <= sizeof(Msg));
  Put32(Msg, MBIM_COMMAND_MSG);
  Put32(Msg + 4, 48U + Len);
  Put32(Msg + 8, ++Tid);
  Put32(Msg + 12, 1);
  Put32(Msg + 16, 0);
  memcpy(Msg + 20, Service, 16);
  Put32(Msg + 36, Cid);
  Put32(Msg + 40, Type);
  Put32(Msg + 44, Len);
  if (Len) memcpy(Msg + 48, Info, Len);
  assert(MbimCoreSubmitFragment(C, Msg, 48U + Len, ++Now) == MbimCoreOk);
}

static const uint8_t *FetchFrom(MBIM_CORE *C, uint32_t ExpectedCid, uint32_t ExpectedStatus) {
  size_t Length;
  bool More;
  while (MbimCoreFetchResponse(C, Message, sizeof(Message), &Length, &More) == MbimCoreOk) {
    if (Get32(Message) == MBIM_COMMAND_DONE) {
      assert(Get32(Message + 36) == ExpectedCid && Get32(Message + 40) == ExpectedStatus);
      return Message + INFO;
    }
  }
  abort();
}

static void DiscardFrom(MBIM_CORE *C) {
  size_t Length;
  bool More;
  while (MbimCoreFetchResponse(C, Message, sizeof(Message), &Length, &More) == MbimCoreOk) {}
}

/* Windows 2-Executor DSDS (Option B): both SIM slots exposed as simultaneous
 * executors (NumberOfExecutors=2, NumberOfSlots=2, Concurrency=1), with
 * independent AT+EFUN=<mask> radio control, automatic data handover on
 * Activate, and 2-executor slot mapping swap. */
static void CheckTwoExecutorDsds(void) {
  BootPair(true, true);
  MbimLinesSetExecutors(&Routes, SIM_COUNT);
  /* Open Executor 1's MBIM link as the second Windows MBB device does. */
  {
    uint8_t Open[16];
    Put32(Open, MBIM_OPEN_MSG);
    Put32(Open + 4, sizeof(Open));
    Put32(Open + 8, ++Tid);
    Put32(Open + 12, Config.MaxControlTransfer);
    assert(MbimCoreSubmitFragment(&Second, Open, sizeof(Open), ++Now) == MbimCoreOk);
    DiscardFrom(&Second);
  }
  assert(Core.Opened && Second.Opened);

  /* Both executors advertise 2 executors, 2 slots, concurrency=1, same ModemId. */
  for (unsigned E = 0; E < SIM_COUNT; ++E) {
    MBIM_CORE *Line = MbimLinesExecutor(&Routes, E);
    SubmitTo(Line, Extensions, 5, MBIM_COMMAND_TYPE_QUERY, NULL, 0);
    const uint8_t *P = FetchFrom(Line, 5, MBIM_STATUS_SUCCESS);
    assert(Get32(Message + 44) == 20U);
    assert(Get32(P) == 2U && Get32(P + 4) == 2U && Get32(P + 8) == 1U);
    assert(Get32(P + 12) == 0xabcdef01U && Get32(P + 16) == 0x12340000U);

    SubmitTo(Line, Extensions, 6, MBIM_COMMAND_TYPE_QUERY, NULL, 0);
    P = FetchFrom(Line, 6, MBIM_STATUS_SUCCESS);
    assert(Get32(Message + 44) >= 68U && Get32(P + 64) == E);

    SubmitTo(Line, Extensions, 7, MBIM_COMMAND_TYPE_QUERY, NULL, 0);
    P = FetchFrom(Line, 7, MBIM_STATUS_SUCCESS);
    assert(Get32(Message + 44) == 28U && Get32(P) == 2U);
    assert(Get32(P + 4) == 20U && Get32(P + 8) == 4U);
    assert(Get32(P + 12) == 24U && Get32(P + 16) == 4U);
    assert(Get32(P + 20) == 0U && Get32(P + 24) == 1U);
  }

  /* Reject duplicate/out-of-range 2-executor slot mappings. */
  {
    uint8_t Bad[28];
    Put32(Bad, 2); Put32(Bad + 4, 20); Put32(Bad + 8, 4); Put32(Bad + 12, 24); Put32(Bad + 16, 4);
    Put32(Bad + 20, 0); Put32(Bad + 24, 0);
    SubmitTo(&Core, Extensions, 7, MBIM_COMMAND_TYPE_SET, Bad, sizeof(Bad));
    FetchFrom(&Core, 7, MBIM_STATUS_INVALID_PARAMETERS);
  }

  /* Independent radio toggle on Executor 1 uses AT+EFUN=1 then AT+EFUN=3. */
  {
    uint8_t Off[4];
    Put32(Off, MBIM_RADIO_OFF);
    SubmitTo(&Second, Basic, MBIM_CID_RADIO_STATE, MBIM_COMMAND_TYPE_SET, Off, sizeof(Off));
    Reply(1, "AT+EFUN=1", OK);
    const uint8_t *P = FetchFrom(&Second, MBIM_CID_RADIO_STATE, MBIM_STATUS_SUCCESS);
    assert(Get32(P) == MBIM_RADIO_ON && Get32(P + 4) == MBIM_RADIO_OFF);
    assert(Core.SwRadioOn && !Second.SwRadioOn);
    Network(1);
    DiscardFrom(&Second);

    uint8_t On[4];
    Put32(On, MBIM_RADIO_ON);
    SubmitTo(&Second, Basic, MBIM_CID_RADIO_STATE, MBIM_COMMAND_TYPE_SET, On, sizeof(On));
    Reply(1, "AT+EFUN=3", OK);
    P = FetchFrom(&Second, MBIM_CID_RADIO_STATE, MBIM_STATUS_SUCCESS);
    assert(Get32(P) == MBIM_RADIO_ON && Get32(P + 4) == MBIM_RADIO_ON);
    assert(Core.SwRadioOn && Second.SwRadioOn);
    Network(1);
    Reply(1, "AT+CIREG?", "+CIREG: 2,1,1\r\n" OK);
    DiscardFrom(&Second);
  }

  /* Activate data on Executor 0, then activate data on Executor 1:
   * Concurrency=1 automatically tears down Executor 0's session, hands
   * AT+EDALLOW over to Slot 1, and activates Executor 1's session. */
  Bearer();
  assert(Routes.DataSlot == 0U && Core.Sessions[0].State == MBIM_ACTIVATION_STATE_ACTIVATED);
  {
    uint8_t Req[76] = {0};
    static const char Apn[] = "internet";
    Put32(Req + 0, 0);
    Put32(Req + 4, MBIM_ACTIVATION_COMMAND_ACTIVATE);
    Put32(Req + 8, 60); Put32(Req + 12, 16);
    Put32(Req + 16, 0); Put32(Req + 20, 0);
    Put32(Req + 24, 0); Put32(Req + 28, 0);
    Put32(Req + 32, MBIM_COMPRESSION_NONE);
    Put32(Req + 36, MBIM_AUTH_PROTOCOL_NONE);
    Put32(Req + 40, MBIM_CONTEXT_IP_TYPE_DEFAULT);
    memcpy(Req + 44, Internet, 16);
    for (unsigned K = 0; K < 8U; ++K) {
      Req[60U + 2U * K] = (uint8_t)Apn[K];
      Req[60U + 2U * K + 1U] = 0;
    }
    Query(MBIM_CID_SIGNAL_STATE);
    BeginRead(0, ReaderA, 4);
    Event(0, "+CGEV: NW PDN ACT 9\r\n");
    SubmitTo(&Second, Basic, MBIM_CID_CONNECT, MBIM_COMMAND_TYPE_SET, Req, sizeof(Req));
    MbimLinesUpdate(&Routes, ++Now);
    Reply(0, "AT+ECSQ", OK);
    Reply(0, "AT+EAPNACT=2,9", OK);
    Reply(0, "AT+CMGR=3", DELIVERY_A);
    assert(Core.Inbox.State == SIM_SMS_DONE);
    Reply(0, "AT+EAPNACT=0,5,1", "+CGEV: ME PDN DEACT 5\r\n" OK);
    Reply(0, "AT+EDALLOW=0", OK);
    Reply(1, "AT+EDALLOW=2,2", OK);
    Reply(1, "AT+EDALLOW=1", OK);
    Reply(1, "AT+ECNCFG=1,1,,0", OK);
    assert(Routes.DataSlot == 1U && !Routes.SwitchStep);
    /* Handover automatically kicked RtConnect on Slot 1. */
    Reply(1, "AT+EAPNLOCK=1", OK);
    Reply(1, "AT+EAPNSET", OK);
    Reply(1, "AT+EAPNSET=\"internet\",1,\"\",\"\"", OK);
    Reply(1, PARAMETERS("internet", "2", "default", "IPV4V6", "0"), OK);
    Reply(1, "AT+EAPNLOCK=0", OK);
    Reply(1, "AT+EAPNACT=1,\"internet\",\"default\",0",
          "+EIF: 204,ifup,1,10.2.3.4,1450\r\n+CGEV: ME PDN ACT 6\r\n" OK);
    Reply(1, "AT+EIF=204, \"ifst\", \"up\", 1", OK);
    Reply(1, "AT+EPDN=6,\"ifst\",20", "+EPDN: 6, \"new\", 7, 204, 1450, 1, \"10.2.3.4\"\r\n" OK);
    Reply(1, "AT+CGCONTRDP=6",
          "+CGCONTRDP: 6,5,\"internet\",\"10.2.3.4.255.0.0.0\",\"\",\"10.0.0.53\",\"10.0.0.54\"\r\n" OK);
    const uint8_t *P = FetchFrom(&Second, MBIM_CID_CONNECT, MBIM_STATUS_SUCCESS);
    assert(Get32(P) == 0U && Get32(P + 4) == MBIM_ACTIVATION_STATE_ACTIVATED);
    assert(Core.Sessions[0].State == MBIM_ACTIVATION_STATE_DEACTIVATED);
    assert(Second.Sessions[0].State == MBIM_ACTIVATION_STATE_ACTIVATED);
    DiscardFrom(&Core);
    DiscardFrom(&Second);
  }

  /* Swap executor mapping [0,1] -> [1,0] via Executor 0. */
  {
    uint8_t Swap[28];
    Put32(Swap, 2); Put32(Swap + 4, 20); Put32(Swap + 8, 4); Put32(Swap + 12, 24); Put32(Swap + 16, 4);
    Put32(Swap + 20, 1); Put32(Swap + 24, 0);
    SubmitTo(&Core, Extensions, 7, MBIM_COMMAND_TYPE_SET, Swap, sizeof(Swap));
    MbimLinesUpdate(&Routes, ++Now);
    Reply(1, "AT+EAPNACT=0,6,1", "+CGEV: ME PDN DEACT 6\r\n" OK);
    assert(Routes.ExecSlot[0] == 1U && Routes.ExecSlot[1] == 0U);
    assert(MbimLinesExecutor(&Routes, 0) == &Second && MbimLinesExecutor(&Routes, 1) == &Core);
    assert(MbimLinesSlotExecutor(&Routes, 0) == 1U && MbimLinesSlotExecutor(&Routes, 1) == 0U);
    assert(Second.ExecutorIndex == 0U && Core.ExecutorIndex == 1U);
    const uint8_t *P = FetchFrom(&Second, 7, MBIM_STATUS_SUCCESS);
    assert(Get32(Message + 44) == 28U && Get32(P) == 2U);
    assert(Get32(P + 20) == 1U && Get32(P + 24) == 0U);
    DiscardFrom(&Core);
    DiscardFrom(&Second);
  }
  Quiescent();
}

static void CheckDualProvisioned(void) {
  BootPair(true, true);
  MbimLinesSetExecutors(&Routes, SIM_COUNT);
  {
    uint8_t Open[16];
    Put32(Open, MBIM_OPEN_MSG);
    Put32(Open + 4, sizeof(Open));
    Put32(Open + 8, ++Tid);
    Put32(Open + 12, Config.MaxControlTransfer);
    assert(MbimCoreSubmitFragment(&Second, Open, sizeof(Open), ++Now) == MbimCoreOk);
    DiscardFrom(&Second);
  }
  /* Insert SKT on Slot 0 and KT on Slot 1: each executor keeps its own SIM APN. */
  Event(0, "+ESIMS: 1\r\n");
  Reply(0, "AT+CPIN?", "+CPIN: READY\r\n" OK);
  Reply(0, "AT+CIMI", "450050000000001\r\n" OK);
  Reply(0, "AT+ICCID?", OK);
  Reply(0, "AT+CNUM", OK);
  Reply(0, "AT+EIAAPN=\"\",0", OK);
  Network(0);
  Reply(0, "AT+CMGF=0", OK);
  Reply(0, "AT+CNMI=1,1,0,0,1", OK);
  Reply(0, "AT+CPMS=\"SM\",\"SM\",\"SM\"", "+CPMS: 1,10,1,10,1,10\r\n" OK);
  Reply(0, "AT+CPMS?", "+CPMS: \"SM\",1,10,\"SM\",1,10,\"SM\",1,10\r\n" OK);
  Reply(0, "AT+CSCA?", OK);
  Reply(0, "AT+CIREG?", "+CIREG: 2,1,1\r\n" OK);
  Event(1, "+ESIMS: 1\r\n");
  Reply(1, "AT+CPIN?", "+CPIN: READY\r\n" OK);
  Reply(1, "AT+CIMI", "450080000000002\r\n" OK);
  Reply(1, "AT+ICCID?", OK);
  Reply(1, "AT+CNUM", OK);
  Reply(1, "AT+EIAAPN=\"\",0", OK);
  Network(1);
  Reply(1, "AT+CMGF=0", OK);
  Reply(1, "AT+CNMI=1,1,0,0,1", OK);
  Reply(1, "AT+CPMS=\"SM\",\"SM\",\"SM\"", "+CPMS: 1,10,1,10,1,10\r\n" OK);
  Reply(1, "AT+CPMS?", "+CPMS: \"SM\",1,10,\"SM\",1,10,\"SM\",1,10\r\n" OK);
  Reply(1, "AT+CSCA?", OK);
  Reply(1, "AT+CIREG?", "+CIREG: 2,1,1\r\n" OK);
  DiscardFrom(&Core);
  DiscardFrom(&Second);

  SubmitTo(&Core, Basic, MBIM_CID_PROVISIONED_CONTEXTS, MBIM_COMMAND_TYPE_QUERY, NULL, 0);
  const uint8_t *P = FetchFrom(&Core, MBIM_CID_PROVISIONED_CONTEXTS, MBIM_STATUS_SUCCESS);
  assert(Get32(P) == 1);
  ProvisionedAt(P, 0, 1, Internet, "lte.sktelecom.com", "", "", MBIM_AUTH_PROTOCOL_NONE);

  SubmitTo(&Second, Basic, MBIM_CID_PROVISIONED_CONTEXTS, MBIM_COMMAND_TYPE_QUERY, NULL, 0);
  P = FetchFrom(&Second, MBIM_CID_PROVISIONED_CONTEXTS, MBIM_STATUS_SUCCESS);
  assert(Get32(P) == 1);
  ProvisionedAt(P, 0, 1, Internet, "lte.ktfwing.com", "", "", MBIM_AUTH_PROTOCOL_NONE);

  /* Updating Slot 1's APN does not affect Slot 0. */
  {
    uint8_t Req[128] = {0};
    size_t End = PutText(Req, 20, MBIM_SET_PROVISIONED_CONTEXT_FIXED_SIZE, "kt.mvno.apn");
    Put32(Req, 1);
    memcpy(Req + 4, Internet, 16);
    SubmitTo(&Second, Basic, MBIM_CID_PROVISIONED_CONTEXTS, MBIM_COMMAND_TYPE_SET, Req, (uint32_t)End);
    FetchFrom(&Second, MBIM_CID_PROVISIONED_CONTEXTS, MBIM_STATUS_SUCCESS);
  }
  SubmitTo(&Second, Basic, MBIM_CID_PROVISIONED_CONTEXTS, MBIM_COMMAND_TYPE_QUERY, NULL, 0);
  P = FetchFrom(&Second, MBIM_CID_PROVISIONED_CONTEXTS, MBIM_STATUS_SUCCESS);
  assert(Get32(P) == 1);
  ProvisionedAt(P, 0, 1, Internet, "kt.mvno.apn", "", "", MBIM_AUTH_PROTOCOL_NONE);

  SubmitTo(&Core, Basic, MBIM_CID_PROVISIONED_CONTEXTS, MBIM_COMMAND_TYPE_QUERY, NULL, 0);
  P = FetchFrom(&Core, MBIM_CID_PROVISIONED_CONTEXTS, MBIM_STATUS_SUCCESS);
  assert(Get32(P) == 1);
  ProvisionedAt(P, 0, 1, Internet, "lte.sktelecom.com", "", "", MBIM_AUTH_PROTOCOL_NONE);
  Quiescent();
}

/* An old final is not a reply to the follow-up query. In particular,
 * an EGREG readback starts with reporting mode 3, not registration denial. */
static void CheckLateFinal(void) {
  BootPair(true, false);
  MbimLinesSetExecutors(&Routes, SIM_COUNT);
  const unsigned OtherBefore = Other.Writes;
  const unsigned Before = Port.Writes;
  Query(MBIM_CID_REGISTER_STATE);
  Reply(0, "AT+EGREG?", OK);
  assert(!Port.LastAt[0] && Core.Op.InFlight);
  assert(MbimCoreNextDeadline(&Core) == Now + AT_ENGINE_DRAIN_MS);
  Modem("001011\r\n");
  assert(Status().Lines[0].Registered);
  Tick(40);
  Modem("+EGREG: 3,1,\"01\",\"02\",4096,\"00\",0,0\r\n" OK);
  Reply(0, "AT+EREG?", "+EREG: 3,1,\"01\",\"02\",4096,0,0\r\n" OK);
  Operator();
  const uint8_t *Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info + 4) == MBIM_REGISTER_STATE_HOME);
  /* This stale readback must not feed the query back into itself. */
  Event(0, "+EGREG: 3,1,\"01\",\"02\",4096,\"00\",0,0\r\n");
  Event(0, "+EREG: 3,1\r\n");
  assert(Port.Writes == Before + 6);
  Quiescent();
  Query(MBIM_CID_SUBSCRIBER_READY_STATUS);
  Reply(0, "AT+CPIN?", OK);
  Modem("+CPIN: READY\r\n");
  assert(!Port.LastAt[0]);
  Modem(OK);
  Reply(0, "AT+CIMI", OK);
  assert(!Port.LastAt[0]);
  Modem("001011\r\n");
  Tick(600);
  assert(Core.Op.InFlight && !Port.LastAt[0]);
  Modem(OK);
  Reply(0, "AT+ICCID?", OK);
  Reply(0, "AT+CNUM", OK);
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info) == MBIM_SUBSCRIBER_READY_INITIALIZED);
  assert(Core.Stats.EmptySubscriber == 0 && Other.Writes == OtherBefore);
  MBIM_CORE_SNAPSHOT Diag;
  MbimCoreGetSnapshot(&Core, &Diag);
  assert(Diag.EarlyOk == 3 && Diag.Realigned == 3 && Diag.RegistrationReadbacks == 2);
  Quiescent();
  /* A true denial is still delivered and cannot trigger endless reads. */
  Event(0, "+EGREG: 3\r\n");
  Reply(0, "AT+EGREG?", "+EGREG: 3,3\r\n" OK);
  Reply(0, "AT+EREG?", "+EREG: 3,3\r\n" OK);
  Reply(0, "AT+COPS?", "+COPS: 0\r\n" OK);
  Info = Indication(MBIM_CID_REGISTER_STATE);
  assert(Info && Get32(Info + 4) == MBIM_REGISTER_STATE_DENIED);
  Quiescent();
  /* The duplicate denial inside an existing query must not enqueue a
     second refresh. A real change of registration is still processed. */
  Query(MBIM_CID_REGISTER_STATE);
  Event(0, "+EGREG: 3\r\n");
  Reply(0, "AT+EGREG?", "+EGREG: 3,3\r\n" OK);
  Reply(0, "AT+EREG?", "+EREG: 3,3\r\n" OK);
  Reply(0, "AT+COPS?", "+COPS: 0\r\n" OK);
  assert(Answer(MBIM_STATUS_SUCCESS));
  Quiescent();

  Query(MBIM_CID_SUBSCRIBER_READY_STATUS);
  Reply(0, "AT+CPIN?", OK);
  Event(0, "+CPIN: REMOVED\r\n");
  Tick(AT_ENGINE_DRAIN_MS);
  Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info) == MBIM_SUBSCRIBER_READY_SIM_NOT_INSERTED);
  Reply(0, "AT+CPIN?", "+CME ERROR: 10\r\n");
  Quiescent();
}

/* Data and notifications use separate CMUX pipes. Either can be
 * delivered first. A PIN indication is only usable on its physical line
 * and the response must still complete with OK and a fresh subscriber. */
static void CheckSplitSimStatus(void) {
  BootPair(true, false);
  MbimLinesSetExecutors(&Routes, SIM_COUNT);
  for (unsigned Late = 0; Late < 3; Late++) {
    Query(MBIM_CID_SUBSCRIBER_READY_STATUS);
    if (Late == 2) {
      Reply(0, "AT+CPIN?", OK "+CPIN: READY\r\n");
    } else {
      if (Late) {
        Reply(0, "AT+CPIN?", OK);
        assert(!Answer(MBIM_STATUS_SUCCESS));
        Tick(30);
      }
      Event(0, "+CPIN: READY\r\n");
      if (!Late) Reply(0, "AT+CPIN?", OK);
    }
    Tick(AT_ENGINE_DRAIN_MS);
    Reply(0, "AT+CIMI", "001011\r\n" OK);
    Reply(0, "AT+ICCID?", OK);
    Reply(0, "AT+CNUM", OK);
    const uint8_t *Info = Answer(MBIM_STATUS_SUCCESS);
    assert(Info && Get32(Info) == MBIM_SUBSCRIBER_READY_INITIALIZED);
    Quiescent();
  }
  Query(MBIM_CID_SUBSCRIBER_READY_STATUS);
  Event(0, "+CPIN: READY\r\n");
  Reply(0, "AT+CPIN?", "+CME ERROR: 10\r\n");
  const uint8_t *Info = Answer(MBIM_STATUS_SUCCESS);
  assert(Info && Get32(Info) == MBIM_SUBSCRIBER_READY_SIM_NOT_INSERTED);
  Quiescent();
}

/* A notification repeated by every probe must not count as a new
 * insertion or create a second chain of immediate probes. */
static void CheckRepeatedSimEvents(void) {
  BootPair(true, false);
  const unsigned Before = Port.Writes;
  Query(MBIM_CID_SUBSCRIBER_READY_STATUS);
  for (unsigned I = 0; I < 6; ++I) {
    Event(0, "+ESIMS: 1\r\n");
    Reply(0, "AT+CPIN?", OK);
    Tick(500);
    if (!I) assert(Answer(MBIM_STATUS_SUCCESS));
    if (I == 5) break;
    uint64_t Due = MbimCoreNextDeadline(&Core);
    assert(Due > Now && Due <= Now + 15000);
    for (int J = 0; J < 10; J++) Event(0, "+ESIMS: 1\r\n");
    assert(MbimCoreNextDeadline(&Core) == Due);
    Tick((uint32_t)(Due - Now));
  }
  assert(Core.ReadyState == MBIM_SUBSCRIBER_READY_FAILURE);
  assert(Port.Writes == Before + 6 && MbimCoreNextDeadline(&Core) == UINT64_MAX);
  Quiescent();
  Event(0, "+CPIN: REMOVED\r\n");
  Reply(0, "AT+CPIN?", "+CME ERROR: 10\r\n");
  assert(Status().Lines[0].State == SIM_EMPTY);
  Event(0, "+ESIMS: 1\r\n");
  Card(0, 4);
  assert(Status().Lines[0].State == SIM_READY);
  Quiescent();
}

static uint32_t ConnectDuringStandbyOff(uint32_t DelayMs) {
  BootPair(true, false);
  MbimLinesSetExecutors(&Routes, SIM_COUNT);
  Bearer();
  Discard();

  const uint32_t Off = MBIM_RADIO_OFF;
  MbimLineDisplayPower(&Core, false);
  Set(MBIM_CID_RADIO_STATE, &Off, 1);
  Reply(0, "AT+EAPNACT=0,5,1", OK);
  Reply(0, "AT+EFUN=2", "");
  Tick(DelayMs);
  Activate(0);
  assert(Core.PendingCount == 1U && !Core.Sessions[0].AidCount);
  assert(Core.Stats.ActivationDeferred == 1U && !Core.Stats.DeferredActivationStarted);
  return Tid;
}

static void FinishResumedBearer(bool RefreshData) {
  if (RefreshData) {
    Reply(0, "AT+EDALLOW=2,1", OK);
    Reply(0, "AT+EDALLOW=1", OK);
    Reply(0, "AT+ECNCFG=1,1,,0", OK);
  }
  AccessPoints();
  Reply(0, "AT+EAPNACT=1,\"internet\",\"default\",0",
        "+EIF: 203,ifup,1,10.1.2.3,1450\r\n+CGEV: ME PDN ACT 5\r\n" OK);
  Reply(0, "AT+EIF=203, \"ifst\", \"up\", 1", OK);
  Reply(0, "AT+EPDN=5,\"ifst\",20", "+EPDN: 5, \"new\", 7, 203, 1450, 1, \"10.1.2.3\"\r\n" OK);
  Reply(0, "AT+CGCONTRDP=5", OK);
}

/* Windows can submit only one CONNECT just before radio-off completes
 * on resume. Keep that transaction until RF and packet registration
 * are confirmed. The host never reopens the MBIM device or retries. */
static void CheckStandbyRadioRace(bool Timeout, bool PoweredDown) {
  const uint32_t ConnectTid = ConnectDuringStandbyOff(Timeout ? 29700U : 1459U);
  const unsigned PeerWrites = Other.Writes;
  if (Timeout) Tick(600U);
  else Modem("ERROR\r\n");
  assert(Core.DesiredRadioOn && Core.AcceptedRadioOn && Port.LinkDown == 1);

  MbimLineDisplayPower(&Core, true);
  Tick(AT_ENGINE_DRAIN_MS);
  assert(Core.PendingCount == 1U);
  Reply(0, "AT+CFUN?", PoweredDown ? "+CFUN: 4\r\n" OK : "+CFUN: 1\r\n" OK);
  if (PoweredDown) Reply(0, "AT+EFUN=3", OK);
  assert(Core.PendingCount == 1U && !Core.Stats.DeferredActivationStarted);
  Network(0);
  assert(!Core.PendingCount && Core.Opened && Core.Stats.DeferredActivationStarted == 1U);
  FinishResumedBearer(PoweredDown);
  if (PoweredDown) Reply(0, "AT+CIREG?", "+CIREG: 2,1,1\r\n" OK);
  assert(AnswerTransaction(ConnectTid, MBIM_STATUS_SUCCESS) && Port.LinkUp == 2);
  assert(Other.Writes == PeerWrites && Status().Lines[1].State == SIM_EMPTY);
  Quiescent();
}

/* A wake with no previous bearer still has to complete the original
 * Windows auto-connect when the already-enabled radio becomes usable. */
static void CheckAutoConnectAfterRadioRefusal(void) {
  BootPair(true, false);
  MbimLinesSetExecutors(&Routes, SIM_COUNT);
  const unsigned PeerWrites = Other.Writes;
  MbimLineDisplayPower(&Core, false);
  MbimLineDisplayPower(&Core, true);
  Tick(1);
  Reply(0, "AT+CFUN?", "+CFUN: 4\r\n" OK);
  assert(!Core.SwRadioOn && Core.AcceptedRadioOn);

  Activate(0);
  const uint32_t ConnectTid = Tid;
  assert(Core.PendingCount == 1 && Core.Stats.ActivationDeferred == 1);
  for (unsigned Attempt = 0; Attempt < 3; ++Attempt) {
    Reply(0, "AT+EFUN=3", "+CME ERROR: 0\r\n");
    if (Attempt < 2) Tick(1000U);
  }
  assert(!Core.SwRadioOn && !Port.LinkUp && Core.RecoveryAt == Now + 1000U);
  Quiescent();
  Tick(1000U);

  /* A shared CFUN already on (for the other slot) does not confirm SIM1. */
  Reply(0, "AT+CFUN?", "+CFUN: 1\r\n" OK);
  assert(!Core.SwRadioOn && !Port.LinkUp);
  Reply(0, "AT+EFUN=3", OK);
  assert(Core.PendingCount == 1 && !Port.LinkUp);
  Network(0);
  FinishResumedBearer(true);
  Reply(0, "AT+CIREG?", "+CIREG: 2,1,1\r\n" OK);
  assert(AnswerTransaction(ConnectTid, MBIM_STATUS_SUCCESS) && Port.LinkUp == 1);
  assert(Core.Stats.DeferredActivationStarted == 1 && Other.Writes == PeerWrites);
  Quiescent();
}

static void CompleteStandbyRadioOff(void) {
  Modem(OK);
  Reply(0, "AT+EGREG?", "+EGREG: 3,0\r\n" OK);
  Reply(0, "AT+EREG?", "+EREG: 3,0\r\n" OK);
  Reply(0, "AT+COPS?", "+COPS: 0\r\n" OK);
  assert(!Core.SwRadioOn && !Core.AcceptedRadioOn);
  Quiescent();
}

static void CheckStandbyActivationAfterRadioOn(bool DisplayOn) {
  const uint32_t ConnectTid = ConnectDuringStandbyOff(100U);
  CompleteStandbyRadioOff();
  if (DisplayOn) MbimLineDisplayPower(&Core, true);
  Tick(8500U);
  assert(Core.PendingCount == 1U && !Port.LastAt[0]);

  const uint32_t On = MBIM_RADIO_ON;
  Set(MBIM_CID_RADIO_STATE, &On, 1);
  Reply(0, "AT+EFUN=3", OK);
  assert(Answer(MBIM_STATUS_SUCCESS));
  Reply(0, "AT+EGREG?", "+EGREG: 3,2\r\n" OK);
  Reply(0, "AT+EREG?", "+EREG: 3,1,\"01\",\"02\",4096,0,0\r\n" OK);
  Reply(0, "AT+COPS=3,2", OK);
  Reply(0, "AT+COPS?", "+COPS: 0,2,\"00101\",7\r\n" OK);
  Reply(0, "AT+COPS=3,0", OK);
  Reply(0, "AT+COPS?", "+COPS: 0,0,\"Test\",7\r\n" OK);
  Reply(0, "AT+CIREG?", "+CIREG: 2,1,1\r\n" OK);
  assert(Core.PendingCount == 1U && Port.LinkUp == 1 && !Core.Stats.DeferredActivationStarted);
  Quiescent(); /* A circuit-switched registration did not start the PDN. */

  /* With the display off, an explicit Windows query can verify PS. */
  if (DisplayOn) Tick(1000U);
  else Query(MBIM_CID_REGISTER_STATE);
  Network(0);
  if (!DisplayOn) assert(Answer(MBIM_STATUS_SUCCESS));
  FinishResumedBearer(true);
  assert(AnswerTransaction(ConnectTid, MBIM_STATUS_SUCCESS) && Port.LinkUp == 2);
  assert(Core.Stats.DeferredActivationStarted == 1U);
  Quiescent();
}

static void CheckStandbyActivationExpires(void) {
  const uint32_t ConnectTid = ConnectDuringStandbyOff(100U);
  CompleteStandbyRadioOff();
  const uint64_t Due = MbimCoreNextDeadline(&Core);
  assert(Due == Core.Pending[0].DueMs && Due > Now);
  Tick((uint32_t)(Due - Now) - 1U);
  assert(Core.PendingCount == 1U);
  Tick(1U);
  assert(AnswerTransaction(ConnectTid, MBIM_STATUS_RADIO_POWER_OFF));
  assert(!Core.PendingCount);
  assert(MbimCoreNextDeadline(&Core) == UINT64_MAX && !Core.Stats.DeferredActivationStarted);
  Quiescent();
}

static void CheckStandbyActivationCancelled(void) {
  uint32_t ConnectTid = ConnectDuringStandbyOff(100U);
  MbimLineDisplayPower(&Core, true);
  const uint32_t Off = MBIM_RADIO_OFF;
  Set(MBIM_CID_RADIO_STATE, &Off, 1);
  assert(AnswerTransaction(ConnectTid, MBIM_STATUS_RADIO_POWER_OFF));
  assert(Core.PendingCount == 1U && !Core.Stats.DeferredActivationStarted);

  ConnectTid = ConnectDuringStandbyOff(100U);
  Deactivate(0);
  assert(AnswerTransaction(ConnectTid, MBIM_STATUS_CONTEXT_NOT_ACTIVATED));
  CompleteStandbyRadioOff();
  assert(Answer(MBIM_STATUS_CONTEXT_NOT_ACTIVATED));
  assert(!Core.PendingCount && !Core.Stats.DeferredActivationStarted);

  ConnectTid = ConnectDuringStandbyOff(100U);
  Event(0, "+CPIN: REMOVED\r\n");
  assert(AnswerTransaction(ConnectTid, MBIM_STATUS_SIM_NOT_INSERTED));
  assert(!Core.PendingCount && !Core.Stats.DeferredActivationStarted);

  ConnectTid = ConnectDuringStandbyOff(100U);
  uint8_t Close[MBIM_MESSAGE_HEADER_SIZE] = {0};
  Submit(MBIM_CLOSE_MSG, Close, sizeof(Close));
  assert(Fetch() && Get32(Message) == MBIM_CLOSE_DONE);
  assert(!AnswerTransaction(ConnectTid, MBIM_STATUS_SUCCESS));
  assert(!Core.Opened && !Core.PendingCount && !Core.Stats.DeferredActivationStarted);
}

/* MD1 recovered with both Windows endpoints still alive. A solicited
 * response cannot stand in for the change after a timed-out Windows query. */
static void CheckRuntimeRecovery(void) {
  BootPair(true, false);
  MbimLinesSetExecutors(&Routes, SIM_COUNT);
  MbimCoreSetModemState(&Second, MbimModemBooting, ++Now);
  MbimCoreSetModemState(&Core, MbimModemBooting, ++Now);
  const uint8_t *Info = Indication(MBIM_CID_SUBSCRIBER_READY_STATUS);
  assert(Info && Get32(Info) == MBIM_SUBSCRIBER_READY_NOT_INITIALIZED);
  Tick(15500);
  BootLine(0, true, 3);
  BootLine(1, false, 3);
  Info = Indication(MBIM_CID_SUBSCRIBER_READY_STATUS);
  assert(Info && Get32(Info) == MBIM_SUBSCRIBER_READY_INITIALIZED);
  Info = Indication(MBIM_CID_REGISTER_STATE);
  assert(Info && Get32(Info + 4) == MBIM_REGISTER_STATE_HOME);
  assert(Status().Lines[0].Registered && Status().Lines[1].State == SIM_EMPTY);
  Discard();

  Query(MBIM_CID_SUBSCRIBER_READY_STATUS);
  Reply(0, "AT+CPIN?", "+CME ERROR: 100\r\n");
  assert(Answer(MBIM_STATUS_SUCCESS));
  Query(MBIM_CID_SUBSCRIBER_READY_STATUS);
  Card(0, 1);
  assert(Answer(MBIM_STATUS_SUCCESS));
  Info = Indication(MBIM_CID_SUBSCRIBER_READY_STATUS);
  assert(Info && Get32(Info) == MBIM_SUBSCRIBER_READY_INITIALIZED);
  assert(!Indication(MBIM_CID_SUBSCRIBER_READY_STATUS));
  Quiescent();
}

/* An unclassified activation rejection is returned to the caller as-is.
 * Only the next host request may refresh data setup on the same slot. */
static void CheckDataSetupAfterRefusal(void) {
  BootPair(true, false);
  MbimLinesSetExecutors(&Routes, SIM_COUNT);
  Activate(0);
  AccessPoints();
  Expect("AT+EAPNACT=1,\"internet\",\"default\",0", "+CME ERROR: 5847\r\n");
  assert(Answer(MBIM_STATUS_FAILURE) && Core.Stats.ConnectError == 5847);
  Idle();
  assert(!Port.LinkUp && !Routes.DataSlot && !Routes.SwitchStep);

  Activate(0);
  Reply(0, "AT+EDALLOW=2,1", OK);
  Reply(0, "AT+EDALLOW=1", "ERROR\r\n");
  assert(Answer(MBIM_STATUS_FAILURE) && !Port.LinkUp);
  Idle();
  Activate(0);
  Reply(0, "AT+EDALLOW=2,1", OK);
  Reply(0, "AT+EDALLOW=1", OK);
  Reply(0, "AT+ECNCFG=1,1,,0", OK);
  AccessPoints();
  Expect("AT+EAPNACT=1,\"internet\",\"default\",0", "+CME ERROR: 3355\r\n");
  assert(Answer(MBIM_STATUS_INVALID_ACCESS_STRING));
  Idle();
  /* A classified APN error does not invalidate the data assignment. */
  Bearer();
  assert(Answer(MBIM_STATUS_SUCCESS) && Port.LinkUp == 1);
  assert(!Routes.SwitchStep && !Routes.DataSlot);
  Quiescent();
}

/* Power requests can arrive independently on the two Windows executors
   before CMUX is up. A global CFUN=1 does not enable the other slot. */
static void CheckBootRadioMask(void) {
  for (unsigned Mask = 0; Mask < 4; ++Mask) {
    const MBIM_CORE_IO Io = {.Context = &Other, .AtWrite = WriteOther};
    Initialize();
    memset(&Other, 0, sizeof(Other));
    MbimCoreInitialize(&Second, &Config, &Io);
    MbimCoreSetModemState(&Second, MbimModemBooting, Now);
    MbimLinesInitialize(&Routes, &Core, &Second, 17);
    MbimLinesSetExecutors(&Routes, SIM_COUNT);
    uint8_t Request[16];
    Put32(Request, MBIM_OPEN_MSG);
    Put32(Request + 4, sizeof(Request));
    Put32(Request + 8, ++Tid);
    Put32(Request + 12, Config.MaxControlTransfer);
    assert(MbimCoreSubmitFragment(&Second, Request, sizeof(Request), ++Now) == MbimCoreOk);
    DiscardFrom(&Second);
    for (unsigned Slot = 0; Slot < SIM_COUNT; ++Slot) {
      uint8_t State[4];
      Put32(State, (Mask >> Slot) & 1U);
      MBIM_CORE *Line = Routes.Lines[Slot];
      SubmitTo(Line, Basic, MBIM_CID_RADIO_STATE, MBIM_COMMAND_TYPE_SET, State, sizeof(State));
      const uint8_t *Info = FetchFrom(Line, MBIM_CID_RADIO_STATE, MBIM_STATUS_SUCCESS);
      assert(Get32(Info + 4) == Get32(State));
    }
    Routes.Available = 2;
    BootLine(0, false, Mask);
    BootLine(1, false, Mask);
    Quiescent();
    MBIM_CORE_SNAPSHOT Snapshot;
    MbimCoreGetSnapshot(&Core, &Snapshot);
    assert(Snapshot.RadioWanted == (Mask != 0));
  }
}

int main(void) {
  CheckLateFinal();
  CheckSplitSimStatus();
  CheckRepeatedSimEvents();
  CheckStandbyRadioRace(true, false);
  CheckStandbyRadioRace(false, true);
  CheckAutoConnectAfterRadioRefusal();
  CheckStandbyActivationAfterRadioOn(true);
  CheckStandbyActivationAfterRadioOn(false);
  CheckStandbyActivationExpires();
  CheckStandbyActivationCancelled();
  CheckRuntimeRecovery();
  CheckDataSetupAfterRefusal();
  CheckBootRadioMask();
  CheckStandbyEvents();
  CheckClientRebind();
  CheckSlotTimeout();
  CheckDualCalls();
  CheckDualSms();
  CheckSend();
  CheckReplacement();
  CheckMultiSimCids();
  CheckBusyData();
  CheckRollback();
  CheckSwitch(true);
  CheckSwitch(false);
  CheckInterruptedSwitch();
  CheckExpiredSwitchReply();
  CheckRememberedDataSlot();
  CheckOnlySecond();
  CheckLiveReplacement();
  CheckPartialUrcOnSwap();
  CheckTwoExecutorDsds();
  CheckDualProvisioned();
  /* Test waiting for an in-flight background job instead of failing BUSY,
   * plus AT+EFUN=3 transient error retry on boot. */
  BootPair(true, true);
  Event(0, "+EGREG: 1\r\n"); /* triggers background network query on slot 0 */
  SetMapping(1, 12);
  assert(Status().Flags & SIM_SWITCHING);
  MbimLinesUpdate(&Routes, Now);
  Network(0);
  Reply(0, "AT+EDALLOW=0", OK);
  Reply(1, "AT+EDALLOW=2,2", OK);
  Reply(1, "AT+EDALLOW=1", OK);
  Reply(1, "AT+ECNCFG=1,1,,0", OK);
  assert(Status().DataSlot == 1 && !(Status().Flags & SIM_SWITCHING));
  Reply(1, "AT+EIAAPN=\"\",0", OK);
  Network(1);
  Strength(1);
  Quiescent();
  puts("DSDS: slots, radio, calls, messages, generations, data mapping, rollback and CIDs 5-8 passed");
  return 0;
}
