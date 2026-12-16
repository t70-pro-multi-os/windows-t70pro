/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "../MbimCore.h"
#include "../MbimProtocol.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static MBIM_CORE Core;
static struct {
  unsigned Writes, Urcs, Completions, LinkDown;
  AT_RESULT Result;
  char LastAt[128];
} Port;

static bool Write(void *Context, const uint8_t *Data, size_t Bytes) {
  assert(Context == &Port && Bytes > 1 && Bytes < sizeof(Port.LastAt) && Data[Bytes - 1] == '\r');
  memcpy(Port.LastAt, Data, Bytes - 1);
  Port.LastAt[Bytes - 1] = 0;
  ++Port.Writes;
  return true;
}

static void Session(void *Context, uint32_t Id, bool Up, const MBIM_CORE_IP_INFO *Ip) {
  (void)Ip;
  assert(Context == &Port && Id == 0 && !Up);
  ++Port.LinkDown;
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
  const MBIM_CORE_IO Io = {.Context = &Port, .AtWrite = Write};
  MbimCoreInitialize(&Core, NULL, &Io);
  MbimCoreSetModemState(&Core, MbimModemReady, 1);
  assert(Port.Writes == 1);
  MbimCoreAtReceive(&Core, "OK\r\n", 4, 2);
  assert(Port.Writes >= 2);

  AT_ENGINE Engine;
  const AT_ENGINE_IO At = {.Context = &Port, .Write = Write, .Urc = Urc, .Complete = Complete};
  AtEngineInitialize(&Engine, &At);
  assert(AtEngineSubmit(&Engine, "AT+CEREG?", "+CEREG", NULL, 1000, 17, 3) == AtSubmitOk);
  const uint8_t Lost[] = "NO CARRIER\r\n";
  AtEngineFeed(&Engine, Lost, sizeof(Lost) - 1, 4);
  assert(Engine.Active && Port.Urcs == 1 && Port.Completions == 0);
  AtEngineFeed(&Engine, (const uint8_t *)"OK\r\n", 4, 5);
  assert(Port.Completions == 1 && Port.Result == AtResultOk && AtEngineIdle(&Engine));
  assert(AtEngineSubmit(&Engine, "ata", NULL, NULL, 1000, 17, 6) == AtSubmitOk);
  AtEngineFeed(&Engine, Lost, sizeof(Lost) - 1, 7);
  assert(Port.Completions == 2 && Port.Result == AtResultNoCarrier && Port.Urcs == 1);
}

static void Put32(uint8_t *P, uint32_t V) {
  for (unsigned I = 0; I < 4; ++I) P[I] = (uint8_t)(V >> (8U * I));
}

static uint32_t Get32(const uint8_t *P) {
  return P[0] | (uint32_t)P[1] << 8 | (uint32_t)P[2] << 16 | (uint32_t)P[3] << 24;
}

static void QueueServices(void) {
  uint8_t Request[MBIM_COMMAND_MSG_HEADER_SIZE] = {0}, Reply[64];
  const uint8_t Service[] = MBIM_UUID_BASIC_CONNECT_BYTES;
  bool More;
  size_t Bytes;
  MbimCoreInitialize(&Core, NULL, NULL);
  Put32(Request, MBIM_OPEN_MSG);
  Put32(Request + 4, MBIM_OPEN_MSG_SIZE);
  Put32(Request + 8, 1);
  Put32(Request + 12, 1024);
  assert(MbimCoreSubmitFragment(&Core, Request, MBIM_OPEN_MSG_SIZE, 0) == MbimCoreOk);
  assert(MbimCoreFetchResponse(&Core, Reply, sizeof(Reply), &Bytes, &More) == MbimCoreOk &&
         Bytes == MBIM_STATUS_MSG_SIZE && Get32(Reply) == MBIM_OPEN_DONE && !More);
  Put32(Request, MBIM_COMMAND_MSG);
  Put32(Request + 4, sizeof(Request));
  Put32(Request + 8, 2);
  Put32(Request + 12, 1);
  memcpy(Request + 20, Service, sizeof(Service));
  Put32(Request + 36, MBIM_CID_DEVICE_SERVICES);
  assert(MbimCoreSubmitFragment(&Core, Request, sizeof(Request), 1) == MbimCoreOk);
}

static void CheckFragments(void) {
  uint8_t Reference[1024], Part[1024];
  size_t Full, Bytes, Offset = MBIM_FRAGMENTED_HEADER_SIZE;
  bool More;
  QueueServices();
  assert(MbimCoreFetchResponse(&Core, Reference, sizeof(Reference), &Full, &More) == MbimCoreOk);
  assert(!More && Get32(Reference) == MBIM_COMMAND_DONE && Get32(Reference + 40) == MBIM_STATUS_SUCCESS);
  assert(Full > 100 && Get32(Reference + 12) == 1);
  QueueServices();
  uint32_t Total = 0, Index = 0;
  do {
    const size_t Capacity = Index ? sizeof(Part) : 64U;
    assert(MbimCoreFetchResponse(&Core, Part, Capacity, &Bytes, &More) == MbimCoreOk);
    assert(Get32(Part) == MBIM_COMMAND_DONE && Get32(Part + 4) == Bytes && Get32(Part + 8) == 2);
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

static void CheckPacketDetach(void) {
  static const uint8_t Service[] = MBIM_UUID_BASIC_CONNECT_BYTES;
  const MBIM_CORE_IO Io = {.Context = &Port, .AtWrite = Write, .DataSessionChanged = Session};
  uint8_t Request[MBIM_COMMAND_MSG_HEADER_SIZE + 4] = {0};
  uint8_t Reply[256];
  size_t Bytes;
  bool More;

  memset(&Port, 0, sizeof(Port));
  MbimCoreInitialize(&Core, NULL, &Io);
  Core.Opened = Core.InitDone = Core.SwRadioOn = true;
  Core.ModemState = MbimModemReady;
  Core.AttachState = 1;
  Core.Sessions[0].State = MBIM_ACTIVATION_STATE_ACTIVATED;
  Core.Sessions[0].Ip.V4.Present = true;

  Put32(Request, MBIM_COMMAND_MSG);
  Put32(Request + 4, sizeof(Request));
  Put32(Request + 8, 3);
  Put32(Request + 12, 1);
  memcpy(Request + 20, Service, sizeof(Service));
  Put32(Request + 36, MBIM_CID_PACKET_SERVICE);
  Put32(Request + 40, MBIM_COMMAND_TYPE_SET);
  Put32(Request + 44, 4);
  Put32(Request + MBIM_COMMAND_MSG_HEADER_SIZE, MBIM_PACKET_SERVICE_ACTION_DETACH);
  assert(MbimCoreSubmitFragment(&Core, Request, sizeof(Request), 10) == MbimCoreOk);
  assert(strcmp(Port.LastAt, "AT+CGATT=0") == 0);
  MbimCoreAtReceive(&Core, "OK\r\n", 4, 11);
  assert(Core.AttachState == 0 && Core.Sessions[0].State == MBIM_ACTIVATION_STATE_DEACTIVATED);
  assert(!Core.Sessions[0].Ip.V4.Present && Port.LinkDown == 1);

  const char Query[] = "+CGATT: 0\r\nOK\r\n";
  MbimCoreAtReceive(&Core, Query, sizeof(Query) - 1, 12);
  MbimCoreAtReceive(&Core, "OK\r\n", 4, 13);
  MbimCoreAtReceive(&Core, "OK\r\n", 4, 14);
  bool Done = false;
  for (unsigned Index = 0; Index < 4; ++Index) {
    assert(MbimCoreFetchResponse(&Core, Reply, sizeof(Reply), &Bytes, &More) == MbimCoreOk);
    if (Get32(Reply) == MBIM_COMMAND_DONE) {
      assert(Get32(Reply + 40) == MBIM_STATUS_SUCCESS);
      Done = true;
      break;
    }
  }
  assert(Done);

  uint8_t Connect[MBIM_COMMAND_MSG_HEADER_SIZE + MBIM_SET_CONNECT_FIXED_SIZE] = {0};
  Put32(Connect, MBIM_COMMAND_MSG);
  Put32(Connect + 4, sizeof(Connect));
  Put32(Connect + 8, 4);
  Put32(Connect + 12, 1);
  memcpy(Connect + 20, Service, sizeof(Service));
  Put32(Connect + 36, MBIM_CID_CONNECT);
  Put32(Connect + 40, MBIM_COMMAND_TYPE_SET);
  Put32(Connect + 44, MBIM_SET_CONNECT_FIXED_SIZE);
  Put32(Connect + MBIM_COMMAND_MSG_HEADER_SIZE + 4, MBIM_ACTIVATION_COMMAND_ACTIVATE);
  unsigned Before = Port.Writes;
  assert(MbimCoreSubmitFragment(&Core, Connect, sizeof(Connect), 15) == MbimCoreOk);
  assert(Core.Sessions[0].State == MBIM_ACTIVATION_STATE_ACTIVATING && Port.Writes > Before);
}

static void SubmitSimTestCommand(uint8_t *Request, size_t Bytes, uint32_t Tid,
                                 uint32_t Cid, uint32_t Type) {
  static const uint8_t Service[] = MBIM_UUID_BASIC_CONNECT_BYTES;
  Put32(Request, MBIM_COMMAND_MSG);
  Put32(Request + 4, (uint32_t)Bytes);
  Put32(Request + 8, Tid);
  Put32(Request + 12, 1);
  memcpy(Request + 20, Service, sizeof(Service));
  Put32(Request + 36, Cid);
  Put32(Request + 40, Type);
  Put32(Request + 44, (uint32_t)Bytes - MBIM_COMMAND_MSG_HEADER_SIZE);
  assert(MbimCoreSubmitFragment(&Core, Request, Bytes, 10) == MbimCoreOk);
}

static void SimTestReceive(const char *Text) {
  MbimCoreAtReceive(&Core, Text, strlen(Text), Core.Now + 1);
}

static void StartSimTest(void) {
  const MBIM_CORE_IO Io = {.Context = &Port, .AtWrite = Write, .DataSessionChanged = Session};
  memset(&Port, 0, sizeof(Port));
  MbimCoreInitialize(&Core, NULL, &Io);
  Core.Opened = Core.InitDone = Core.SwRadioOn = true;
  Core.ModemState = MbimModemReady;
  Core.ReadyState = Core.IndicatedReadyState = MBIM_SUBSCRIBER_READY_INITIALIZED;
  strcpy(Core.Imsi, "001010000000001");
  strcpy(Core.Iccid, "8901000000000000001");
}

static void CheckSimRemoval(void) {
  uint8_t Query[MBIM_COMMAND_MSG_HEADER_SIZE] = {0};
  uint8_t Reply[512];
  size_t Bytes;
  bool More;
  unsigned Removed = 0, Ready = 0, Done = 0;

  StartSimTest();
  Core.AttachState = 1;
  Core.Sessions[0].State = MBIM_ACTIVATION_STATE_ACTIVATED;
  Core.Sessions[0].Ip.V4.Present = true;
  Core.SmsStorageKnown = true;
  Core.MncLength = 3;
  strcpy(Core.Spn, "Test Network");
  SubmitSimTestCommand(Query, sizeof(Query), 5, MBIM_CID_SUBSCRIBER_READY_STATUS,
                       MBIM_COMMAND_TYPE_QUERY);
  assert(!strcmp(Port.LastAt, "AT+CPIN?"));
  SimTestReceive("+CPIN: READY\r\nOK\r\n");
  assert(!strcmp(Port.LastAt, "AT+CIMI"));
  SimTestReceive("+CPIN: REMOVED\r\n");
  assert(Core.ReadyState == MBIM_SUBSCRIBER_READY_SIM_NOT_INSERTED);
  assert(Core.Sessions[0].State == MBIM_ACTIVATION_STATE_DEACTIVATED);
  assert(!Core.Sessions[0].Ip.V4.Present && Port.LinkDown == 1);
  assert(Core.AttachState == 0 && !Core.SmsStorageKnown &&
         Core.MncLength == 0 && Core.Spn[0] == '\0');

  SimTestReceive("001010000000001\r\nOK\r\n");
  assert(Core.Imsi[0] == '\0' && Core.Iccid[0] == '\0');
  assert(!strcmp(Port.LastAt, "AT+CPIN?"));
  SimTestReceive("+CME ERROR: 10\r\n");
  assert(Core.ReadyState == MBIM_SUBSCRIBER_READY_SIM_NOT_INSERTED);
  assert(Port.LinkDown == 1);

  SimTestReceive("+ESIMS: 1\r\n");
  assert(!strcmp(Port.LastAt, "AT+CPIN?"));
  SimTestReceive("+CPIN: READY\r\nOK\r\n");
  SimTestReceive("001010000000002\r\nOK\r\n");
  assert(!strcmp(Port.LastAt, "AT+ICCID?"));
  SimTestReceive("+ICCID: 8901000000000000002\r\nOK\r\n");
  assert(!strcmp(Port.LastAt, "AT+CNUM"));
  SimTestReceive("OK\r\n");
  assert(Core.ReadyState == MBIM_SUBSCRIBER_READY_INITIALIZED);
  assert(!strcmp(Core.Imsi, "001010000000002"));

  while (MbimCoreFetchResponse(&Core, Reply, sizeof(Reply), &Bytes, &More) ==
         MbimCoreOk) {
    if (Get32(Reply + 36) != MBIM_CID_SUBSCRIBER_READY_STATUS) continue;
    if (Get32(Reply) == MBIM_COMMAND_DONE) {
      assert(Get32(Reply + 8) == 5 && Get32(Reply + 40) == MBIM_STATUS_SUCCESS);
      assert(Get32(Reply + 48) == MBIM_SUBSCRIBER_READY_SIM_NOT_INSERTED);
      ++Done;
    } else {
      assert(Get32(Reply) == MBIM_INDICATE_STATUS_MSG);
      if (Get32(Reply + 44) == MBIM_SUBSCRIBER_READY_SIM_NOT_INSERTED) {
        ++Removed;
      } else {
        assert(Get32(Reply + 44) == MBIM_SUBSCRIBER_READY_INITIALIZED);
        ++Ready;
      }
    }
  }
  assert(Removed == 1 && Ready == 1 && Done == 1);
}

static void CheckSimRemovalDuringConnect(void) {
  uint8_t Connect[MBIM_COMMAND_MSG_HEADER_SIZE + MBIM_SET_CONNECT_FIXED_SIZE] = {0};
  uint8_t Reply[256];
  size_t Bytes;
  bool More;
  unsigned Done = 0;

  StartSimTest();
  Put32(Connect + MBIM_COMMAND_MSG_HEADER_SIZE + 4, MBIM_ACTIVATION_COMMAND_ACTIVATE);
  SubmitSimTestCommand(Connect, sizeof(Connect), 6, MBIM_CID_CONNECT, MBIM_COMMAND_TYPE_SET);
  assert(Core.Sessions[0].State == MBIM_ACTIVATION_STATE_ACTIVATING);
  SubmitSimTestCommand(Connect, sizeof(Connect), 7, MBIM_CID_CONNECT, MBIM_COMMAND_TYPE_SET);
  SimTestReceive("+CPIN: REMOVED\r\nOK\r\n");
  assert(Core.Sessions[0].State == MBIM_ACTIVATION_STATE_DEACTIVATED);
  assert(!strcmp(Port.LastAt, "AT+CPIN?"));
  SimTestReceive("+CPIN: NOT INSERTED\r\n+CPIN: READY\r\nOK\r\n");
  assert(Core.ReadyState == MBIM_SUBSCRIBER_READY_SIM_NOT_INSERTED);
  unsigned Before = Port.Writes;
  SubmitSimTestCommand(Connect, sizeof(Connect), 8, MBIM_CID_CONNECT, MBIM_COMMAND_TYPE_SET);
  assert(Port.Writes == Before);
  while (MbimCoreFetchResponse(&Core, Reply, sizeof(Reply), &Bytes, &More) ==
         MbimCoreOk) {
    if (Get32(Reply) == MBIM_COMMAND_DONE) {
      assert(Get32(Reply + 8) == 6 + Done);
      assert(Get32(Reply + 40) == MBIM_STATUS_SIM_NOT_INSERTED);
      ++Done;
    }
  }
  assert(Done == 3);
}

int main(void) {
  CheckAt();
  CheckFragments();
  CheckPacketDetach();
  CheckSimRemoval();
  CheckSimRemovalDuringConnect();
  puts("MBIM: AT transport, packet detach, SIM removal/insertion and fragmented replies passed");
  return 0;
}
