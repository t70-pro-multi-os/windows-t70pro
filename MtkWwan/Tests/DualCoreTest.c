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
  if (S == Routes.DataSlot) Reply(S, "AT+EIAAPN=\"\",0", OK);
  Reply(S, "AT+CMGF=0", OK);
  Reply(S, "AT+CNMI=1,1,0,0,1", OK);
  Reply(S, "AT+CPMS=\"SM\",\"SM\",\"SM\"", "+CPMS: 1,10,1,10,1,10\r\n" OK);
  Reply(S, "AT+CPMS?", "+CPMS: \"SM\",1,10,\"SM\",1,10,\"SM\",1,10\r\n" OK);
  Reply(S, "AT+CSCA?", OK);
  Reply(S, "AT+CIREG?", "+CIREG: 2,1,1\r\n" OK);
  Network(S);
}

static void BootLine(unsigned S, bool Present) {
  MBIM_CORE *C = Routes.Lines[S];
  MbimCoreSetModemState(C, MbimModemReady, ++Now);
  Reply(S, "AT", OK);
  Reply(S, "ATE0Q0V1", OK);
  Reply(S, "AT+CMEE=1", OK);
  Reply(S, "AT+CGSN", OK);
  if (!S) Reply(S, "AT+CGMR", "TEST\r\n" OK);
  Reply(S, "AT+CMER=1,0,0,2,0", OK);
  Reply(S, "AT+ESIMS=1", OK);
  if (!S) {
    Reply(S, "AT+ESADM=3", OK);
    Reply(S, "AT+EBOOT=0", OK);
    Reply(S, "AT+EFUN=0", OK);
  }
  Reply(S, "AT+EREG=3", OK);
  Reply(S, "AT+EGREG=3", OK);
  Reply(S, "AT+CGEREP=1,0", OK);
  if (S == Routes.DataSlot) Reply(S, "AT+EIAREG=1", OK);
  Reply(S, "AT+ECSQ=1", OK);
  if (S == Routes.DataSlot) {
    Reply(S, "AT+EDALLOW=1", OK);
    Reply(S, S ? "AT+EDALLOW=2,2" : "AT+EDALLOW=2,1", OK);
    Reply(S, "AT+ECNCFG=1,1,,0", OK);
  }
  Reply(S, "AT+CLIP=1", OK);
  Reply(S, "AT+CIREG=2", OK);
  if (!S) {
    Reply(S, "AT+EFUN=3", OK);
    Reply(S, "AT+CFUN?", "+CFUN: 1\r\n" OK);
  }
  if (Present) Card(S, S + 1U);
  else Reply(S, "AT+CPIN?", "+CME ERROR: 10\r\n");
  Strength(S);
  assert(C->InitDone && C->SwRadioOn);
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
  BootLine(0, FirstCard);
  BootLine(1, SecondCard);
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
  SetMapping(1, 12); /* no SIM2 */
  Mapping(ExtensionAnswer(7, MBIM_STATUS_BUSY, 16), 0);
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
  assert(Status().Flags & SIM_CONNECTED);
  assert(!MbimLinesSelect(&Routes, Target(1), ++Now));
  SetMapping(1, 12);
  Mapping(ExtensionAnswer(7, MBIM_STATUS_BUSY, 16), 0);
  assert(!Status().DataSlot && !(Status().Flags & SIM_SWITCHING));
  Deactivate(0);
  Reply(0, "AT+EAPNACT=0,5,1", "+CGEV: ME PDN DEACT 5\r\n" OK);
  assert(Answer(MBIM_STATUS_SUCCESS));
  assert(!(Status().Flags & SIM_CONNECTED));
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
  BootLine(0, true);
  BootLine(1, true);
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

int main(void) {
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
  CheckRememberedDataSlot();
  CheckOnlySecond();
  CheckPartialUrcOnSwap();
  puts("DSDS: slots, radio, calls, messages, generations, data mapping, rollback and CIDs 5-8 passed");
  return 0;
}
