/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "../MbimCore.h"
#include "../MbimProtocol.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static MBIM_CORE Core;
static struct { unsigned Writes, Urcs, Completions; AT_RESULT Result; } Port;

static bool Write(void *Context, const uint8_t *Data, size_t Bytes) {
  assert(Context == &Port && Bytes > 1 && Data[Bytes - 1] == '\r');
  ++Port.Writes;
  return true;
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

int main(void) {
  CheckAt();
  CheckFragments();
  puts("MBIM: AT transport context, asynchronous call end and lossless multi-buffer responses passed");
  return 0;
}
