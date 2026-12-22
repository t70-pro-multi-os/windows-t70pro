/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "FunctionCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
  Address = 0x00, Power = 0x01, IntrTx = 0x02, IntrRx = 0x04,
  TxEnable = 0x06, RxEnable = 0x08, IntrUsb = 0x0a, UsbEnable = 0x0b,
  Index = 0x0e, TxMaxp = 0x10, TxCsr = 0x12, RxMaxp = 0x14,
  RxCsr = 0x16, RxCount = 0x18, Config = 0x1f, Fifo0 = 0x20, Fifo1 = 0x24,
  Fifo2 = 0x28, Devctl = 0x60, TxFifoSz = 0x62, RxFifoSz = 0x63,
  TxFifoAdd = 0x64, RxFifoAdd = 0x66
};

typedef struct {
  uint8_t Registers[0x68], Indexed8[3][0x68];
  uint16_t Words[0x34], Indexed16[3][0x34];
  uint8_t Transmit[3][512], Receive[2][512];
  uint16_t TransmitLength[3], ReceiveLength[2], ReceiveOffset[2];
  unsigned TxToggle[3], RxToggle, LastTxEndpoint;
  unsigned Reads, Writes, Pullups, AddressWrites, PayloadReads;
  uint16_t LastEp0, LastTx, LastRx, TxInjectOnWrite, RxInjectOnWrite;
  uint8_t ResetWhileReadingTx;
  unsigned TxFlushes[3], RxFlushes;
  uint16_t TxEnabledAtFlush, RxEnabledAtFlush;
  bool FailPullupAfterWrite, StuckTxFlush;
} MOCK;

typedef struct {
  MTK_MUSB_FUNCTION Core;
  MOCK Hw;
  MTK_MUSB_FUNCTION_EVENTS Events;
} FIXTURE;

static unsigned Checks;
#define CHECK(Expression) do {   ++Checks;   if (!(Expression)) {     fprintf(stderr, "%s:%d: %s\n", __func__, __LINE__, #Expression);     exit(1);   } } while (0)

static bool
Read8(void *Context, uint32_t Offset, uint8_t *Value)
{
  MOCK *Hw = Context;
  unsigned Endpoint = Hw->Registers[Index];
  ++Hw->Reads;
  CHECK(Offset < sizeof(Hw->Registers) && Endpoint < 3);
  if (Offset == Fifo0 || Offset == Fifo1) {
    Endpoint = Offset == Fifo1;
    CHECK(Hw->ReceiveOffset[Endpoint] < Hw->ReceiveLength[Endpoint]);
    *Value = Hw->Receive[Endpoint][Hw->ReceiveOffset[Endpoint]++];
    ++Hw->PayloadReads;
  } else if (Offset == RxCount) {
    CHECK(Endpoint == 0);
    *Value = (uint8_t)Hw->ReceiveLength[0];
  } else if (Offset == TxFifoSz || Offset == RxFifoSz) {
    *Value = Hw->Indexed8[Endpoint][Offset];
  } else if (Offset == Config) {
    CHECK(Endpoint == 0);
    *Value = Hw->Registers[Offset];
  } else {
    *Value = Hw->Registers[Offset];
  }
  return true;
}

static bool
Read16(void *Context, uint32_t Offset, uint16_t *Value)
{
  MOCK *Hw = Context;
  unsigned Endpoint = Hw->Registers[Index];
  ++Hw->Reads;
  CHECK(Offset < sizeof(Hw->Registers) && !(Offset & 1) && Endpoint < 3);
  if (Offset == RxCount) {
    CHECK(Endpoint == 1);
    *Value = Hw->ReceiveLength[1];
  } else if (Offset == TxCsr || Offset == RxCsr || Offset == TxFifoAdd || Offset == RxFifoAdd ||
             Offset == TxMaxp || Offset == RxMaxp) {
    *Value = Hw->Indexed16[Endpoint][Offset / 2];
  } else {
    *Value = Hw->Words[Offset / 2];
    if (Offset == IntrTx && Hw->ResetWhileReadingTx) {
      Hw->Registers[IntrUsb] |= Hw->ResetWhileReadingTx;
      Hw->ResetWhileReadingTx = 0;
    }
  }
  return true;
}

static bool
Write8(void *Context, uint32_t Offset, uint8_t Value)
{
  MOCK *Hw = Context;
  unsigned Endpoint = Hw->Registers[Index];
  ++Hw->Writes;
  CHECK(Offset < sizeof(Hw->Registers) && Offset != Devctl && Endpoint < 3);
  if (Offset == IntrUsb) {
    Hw->Registers[Offset] &= (uint8_t)~Value;
  } else if (Offset == TxFifoSz || Offset == RxFifoSz) {
    CHECK(Endpoint == 1 || (Endpoint == 2 && Offset == TxFifoSz));
    Hw->Indexed8[Endpoint][Offset] = Value;
  } else if (Offset == Fifo0 || Offset == Fifo1 || Offset == Fifo2) {
    Endpoint = (Offset - Fifo0) / 4;
    CHECK(Hw->TransmitLength[Endpoint] < sizeof(Hw->Transmit[Endpoint]));
    Hw->Transmit[Endpoint][Hw->TransmitLength[Endpoint]++] = Value;
  } else {
    if (Offset == Power && (Value & 0x40) && !(Hw->Registers[Power] & 0x40))
      ++Hw->Pullups;
    if (Offset == Address) ++Hw->AddressWrites;
    Hw->Registers[Offset] = Value;
    if (Offset == Power && (Value & 0x40) && Hw->FailPullupAfterWrite) {
      Hw->FailPullupAfterWrite = false;
      return false;
    }
  }
  return true;
}

static void
ReleaseRx(MOCK *Hw, unsigned Endpoint)
{
  Hw->ReceiveLength[Endpoint] = Hw->ReceiveOffset[Endpoint] = 0;
}

/* Peripheral CSR writes are not normal register stores. Hardware changes
 * ready bits as USB packets complete. WZC errors survive writes of one. */
static bool
Write16(void *Context, uint32_t Offset, uint16_t Value)
{
  MOCK *Hw = Context;
  unsigned Endpoint = Hw->Registers[Index];
  uint16_t *Csr;
  ++Hw->Writes;
  CHECK(Offset < sizeof(Hw->Registers) && !(Offset & 1) && Endpoint < 3);
  Csr = &Hw->Indexed16[Endpoint][Offset / 2];
  if (Offset == IntrTx || Offset == IntrRx) {
    Hw->Words[Offset / 2] &= (uint16_t)~Value;
  } else if (Offset == TxCsr && Endpoint == 0) {
    Hw->LastEp0 = Value;
    if (!(Value & 0x0004)) *Csr &= (uint16_t)~0x0004;
    if (Value & 0x0080) *Csr &= (uint16_t)~0x0010;
    if (Value & (0x0040 | 0x0100)) {
      *Csr &= (uint16_t)~0x0001;
      ReleaseRx(Hw, 0);
    }
    if (Value & 0x0100) {
      *Csr &= (uint16_t)~0x000a;
      Hw->TransmitLength[0] = 0;
    }
    *Csr = (uint16_t)((*Csr & ~0x0020U) | (Value & 0x002a));
  } else if (Offset == TxCsr) {
    uint16_t Before = *Csr;
    Hw->LastTx = Value;
    Hw->LastTxEndpoint = Endpoint;
    *Csr |= Hw->TxInjectOnWrite;
    Hw->TxInjectOnWrite = 0;
    /* TXPKTRDY is read/set: only transmission or a flush clears it. */
    *Csr = (uint16_t)((*Csr & Value & 0x00a6) | (*Csr & 1) | (Value & 0x2011));
    if (Value & 0x0040) Hw->TxToggle[Endpoint] = 0;
    if (Value & 0x0008) {
      ++Hw->TxFlushes[Endpoint];
      Hw->TxEnabledAtFlush = Hw->Words[TxEnable / 2];
      if (Hw->StuckTxFlush) *Csr |= Before & 3U;
      else {
        *Csr &= (uint16_t)~3U;
        Hw->TransmitLength[Endpoint] = 0;
      }
    } else if ((Value & 1) && Hw->TransmitLength[Endpoint]) {
      *Csr |= 2;
    }
  } else if (Offset == RxCsr) {
    CHECK(Endpoint == 1);
    Hw->LastRx = Value;
    *Csr |= Hw->RxInjectOnWrite;
    if (Hw->RxInjectOnWrite & 1) {
      Hw->ReceiveLength[1] = 3;
      Hw->RxToggle ^= 1U;
    }
    Hw->RxInjectOnWrite = 0;
    *Csr = (uint16_t)((*Csr & Value & 0x0045) | (Value & 0x0020));
    if (Value & 0x0080) Hw->RxToggle = 0;
    if (Value & 0x0010) {
      ++Hw->RxFlushes;
      Hw->RxEnabledAtFlush = Hw->Words[RxEnable / 2];
    }
    if ((Value & 0x0010) || !(*Csr & 1)) {
      *Csr &= (uint16_t)~3U;
      ReleaseRx(Hw, 1);
    }
  } else if (Offset == TxFifoAdd || Offset == RxFifoAdd ||
             Offset == TxMaxp || Offset == RxMaxp) {
    CHECK(Endpoint == 1 || (Endpoint == 2 && (Offset == TxFifoAdd || Offset == TxMaxp)));
    *Csr = Value;
  } else {
    Hw->Words[Offset / 2] = Value;
  }
  return true;
}

static void
Initialize(FIXTURE *F)
{
  *F = (FIXTURE){0};
  const MTK_MUSB_FUNCTION_IO Io = { &F->Hw, Read8, Read16, Write8, Write16 };
  F->Hw.Registers[Devctl] = 0x98;
  F->Hw.Registers[Config] = 0x06;
  CHECK(MtkMusbFunctionInitialize(&F->Core, &Io) == MtkMusbFunctionOk);
  CHECK(F->Hw.Reads == 0 && F->Hw.Writes == 0);
}

static uint32_t
Service(FIXTURE *F, bool CableValid)
{
  CHECK(MtkMusbFunctionService(&F->Core, CableValid, &F->Events) == MtkMusbFunctionOk);
  return F->Events.Flags;
}

static void
ConnectAndReset(FIXTURE *F, bool HighSpeed)
{
  Initialize(F);
  CHECK(MtkMusbFunctionConnect(&F->Core, MtkMusbFunctionConnectReady) == MtkMusbFunctionOk);
  F->Hw.Registers[Power] |= HighSpeed ? 0x10 : 0;
  F->Hw.Registers[IntrUsb] = 0x04;
  CHECK(Service(F, true) == MtkMusbFunctionEventReset);
  CHECK(F->Events.Speed == (HighSpeed ? MtkMusbFunctionHighSpeed : MtkMusbFunctionFullSpeed));
  CHECK(F->Events.BusToken == 1 && F->Hw.Registers[Address] == 0);
}

static void
Receive(MOCK *Hw, unsigned Endpoint, const uint8_t *Data, uint16_t Length)
{
  CHECK(Length <= sizeof(Hw->Receive[Endpoint]));
  if (Length) memcpy(Hw->Receive[Endpoint], Data, Length);
  Hw->ReceiveLength[Endpoint] = Length;
  Hw->ReceiveOffset[Endpoint] = 0;
  if (!Endpoint) {
    Hw->Indexed16[0][TxCsr / 2] |= 1;
    Hw->Words[IntrTx / 2] |= 1;
  } else {
    Hw->Indexed16[1][RxCsr / 2] |= 1;
    Hw->RxToggle ^= 1U;
    Hw->Words[IntrRx / 2] |= 2;
  }
}

static uint64_t
Setup(FIXTURE *F, const uint8_t *Data)
{
  Receive(&F->Hw, 0, Data, 8);
  CHECK(Service(F, true) == MtkMusbFunctionEventSetup);
  CHECK(memcmp(F->Events.Setup, Data, 8) == 0 && F->Events.SetupToken != 0);
  return F->Events.SetupToken;
}

static void
CompleteIn(MOCK *Hw, unsigned Endpoint)
{
  Hw->TransmitLength[Endpoint] = 0;
  if (Endpoint && (Hw->Indexed16[Endpoint][TxCsr / 2] & 1)) Hw->TxToggle[Endpoint] ^= 1U;
  Hw->Indexed16[Endpoint][TxCsr / 2] &= (uint16_t)~(Endpoint ? 3U : 2U);
  Hw->Words[IntrTx / 2] |= (uint16_t)(1U << Endpoint);
}

static void
CompleteStatus(MOCK *Hw)
{
  Hw->Indexed16[0][TxCsr / 2] &= (uint16_t)~0x000aU;
  Hw->Words[IntrTx / 2] |= 1;
}

static const uint8_t SetAddress[8] = {0x00, 5, 37, 0, 0, 0, 0, 0};
static const uint8_t ControlIn[8] = {0x80, 6, 0, 1, 0, 0, 128, 0};
static const uint8_t ControlOut[8] = {0x40, 0x52, 0, 0, 0, 0, 100, 0};

static void
TestConnect(void)
{
  FIXTURE F;
  Initialize(&F);
  for (uint32_t Mask = 0; Mask < MtkMusbFunctionConnectReady; ++Mask)
    CHECK(MtkMusbFunctionConnect(&F.Core, Mask) == MtkMusbFunctionNotReady);
  CHECK(F.Hw.Reads == 0 && F.Hw.Writes == 0);
  F.Hw.Registers[Devctl] = 0x1d;
  CHECK(MtkMusbFunctionConnect(&F.Core, MtkMusbFunctionConnectReady) == MtkMusbFunctionNotReady);
  F.Hw.Registers[Devctl] = 0x98;
  F.Hw.Registers[Config] = 0x02;
  CHECK(MtkMusbFunctionConnect(&F.Core, MtkMusbFunctionConnectReady) == MtkMusbFunctionUnsupported);
  F.Hw.Registers[Config] = 0x06;
  CHECK(MtkMusbFunctionConnect(&F.Core, MtkMusbFunctionConnectReady) == MtkMusbFunctionOk);
  CHECK(F.Hw.Pullups == 1 && F.Hw.Registers[Power] == 0x61);
  CHECK(F.Hw.Words[TxEnable / 2] == 1 && F.Hw.Words[RxEnable / 2] == 0);
  CHECK(F.Hw.Indexed8[1][TxFifoSz] == 6 && F.Hw.Indexed8[1][RxFifoSz] == 6);
  CHECK(F.Hw.Indexed16[1][TxFifoAdd / 2] == 64 && F.Hw.Indexed16[1][RxFifoAdd / 2] == 128);
  CHECK(F.Hw.Indexed16[1][TxMaxp / 2] == 0 && F.Hw.Indexed16[1][RxMaxp / 2] == 0);
  CHECK(Service(&F, false) == MtkMusbFunctionEventDetach);
  CHECK(!(F.Hw.Registers[Power] & 0x40) && !F.Hw.Registers[UsbEnable]);
  CHECK(F.Hw.Words[TxEnable / 2] == 0 && F.Hw.Words[RxEnable / 2] == 0);

  Initialize(&F);
  F.Hw.FailPullupAfterWrite = true;
  CHECK(MtkMusbFunctionConnect(&F.Core, MtkMusbFunctionConnectReady) == MtkMusbFunctionIoError);
  CHECK(F.Hw.Pullups == 1 && !(F.Hw.Registers[Power] & 0x40));
  CHECK(MtkMusbFunctionConnect(&F.Core, MtkMusbFunctionConnectReady) == MtkMusbFunctionIoError);
  CHECK(MtkMusbFunctionDisconnect(&F.Core) == MtkMusbFunctionOk);
}

static void
TestStatusAndAddress(void)
{
  FIXTURE F;
  bool HasAddress;
  ConnectAndReset(&F, false);
  uint64_t Token = Setup(&F, SetAddress);
  unsigned AddressWrites = F.Hw.AddressWrites;
  CHECK(F.Hw.Indexed16[0][TxCsr / 2] == 1 && F.Hw.ReceiveOffset[0] == 8);
  CHECK(MtkMusbFunctionArmStatusIn(&F.Core, Token, 36) == MtkMusbFunctionInvalid);
  CHECK(MtkMusbFunctionArmStatusIn(&F.Core, Token, 37) == MtkMusbFunctionOk);
  CHECK((F.Hw.LastEp0 & 0x4a) == 0x48 && !F.Hw.TransmitLength[0]);
  CHECK(F.Hw.AddressWrites == AddressWrites && F.Hw.Registers[Address] == 0);
  F.Hw.Words[IntrTx / 2] |= 1;
  CHECK(Service(&F, true) == 0 && F.Hw.Registers[Address] == 0);

  CompleteStatus(&F.Hw);
  Receive(&F.Hw, 0, ControlIn, 8);
  CHECK(Service(&F, true) == (MtkMusbFunctionEventControlStatus | MtkMusbFunctionEventSetup));
  HasAddress = F.Hw.Registers[Address] == 37 && F.Hw.AddressWrites == AddressWrites + 1;
  CHECK(HasAddress && F.Events.ControlToken == Token && F.Events.SetupToken != Token);
  CHECK(MtkMusbFunctionArmStatusIn(&F.Core, Token, 37) == MtkMusbFunctionStale);
}

static void
TestControlIn(void)
{
  FIXTURE F;
  uint8_t Bytes[64];
  memset(Bytes, 0x91, sizeof(Bytes));
  ConnectAndReset(&F, true);
  uint64_t Token = Setup(&F, ControlIn);
  CHECK(MtkMusbFunctionWriteControlIn(&F.Core, Token, Bytes, 64, true) == MtkMusbFunctionInvalid);
  CHECK(MtkMusbFunctionWriteControlIn(&F.Core, Token, Bytes, 64, false) == MtkMusbFunctionOk);
  CHECK((F.Hw.LastEp0 & 0x0a) == 2 && memcmp(F.Hw.Transmit[0], Bytes, 64) == 0);
  CHECK(MtkMusbFunctionWriteControlIn(&F.Core, Token, NULL, 0, true) == MtkMusbFunctionBusy);
  CompleteIn(&F.Hw, 0);
  CHECK(Service(&F, true) == MtkMusbFunctionEventControlIn && F.Events.ControlToken == Token);

  CHECK(MtkMusbFunctionWriteControlIn(&F.Core, Token, NULL, 0, true) == MtkMusbFunctionOk);
  CHECK((F.Hw.LastEp0 & 0x0a) == 0x0a && !F.Hw.TransmitLength[0]);
  CompleteIn(&F.Hw, 0);
  CHECK(Service(&F, true) == MtkMusbFunctionEventControlIn);
  CHECK(Service(&F, true) == 0);
  CompleteStatus(&F.Hw);
  CHECK(Service(&F, true) == MtkMusbFunctionEventControlStatus && F.Events.ControlToken == Token);
}

static void
TestControlOut(void)
{
  FIXTURE F;
  uint8_t Data[64], Packet[64];
  uint16_t Length;
  memset(Data, 0x62, sizeof(Data));
  ConnectAndReset(&F, false);
  uint64_t Token = Setup(&F, ControlOut);
  CHECK(F.Hw.ReceiveOffset[0] == 8 && F.Hw.ReceiveLength[0] == 8);
  CHECK(MtkMusbFunctionAcceptControlOut(&F.Core, Token) == MtkMusbFunctionOk);
  CHECK(!F.Hw.ReceiveLength[0]);
  Receive(&F.Hw, 0, Data, 64);
  CHECK(Service(&F, true) == MtkMusbFunctionEventControlOutReady);
  CHECK(MtkMusbFunctionReadControlOut(&F.Core, Token, Packet, 63, &Length) ==
        MtkMusbFunctionBufferTooSmall && Length == 64 && F.Hw.ReceiveOffset[0] == 0);
  CHECK(MtkMusbFunctionReadControlOut(&F.Core, Token, Packet, 64, &Length) ==
        MtkMusbFunctionOk && Length == 64 && memcmp(Packet, Data, 64) == 0);
  CHECK(!F.Hw.ReceiveLength[0]);

  Receive(&F.Hw, 0, Data, 36);
  CHECK(MtkMusbFunctionReadControlOut(&F.Core, Token, Packet, 64, &Length) ==
        MtkMusbFunctionOk && Length == 36 && (F.Hw.Indexed16[0][TxCsr / 2] & 1));
  CHECK(Service(&F, true) == 0);
  CHECK(MtkMusbFunctionArmStatusIn(&F.Core, Token, MTK_MUSB_FUNCTION_NO_ADDRESS) ==
        MtkMusbFunctionOk && !F.Hw.ReceiveLength[0] && (F.Hw.LastEp0 & 0x4a) == 0x48);
  CompleteStatus(&F.Hw);
  CHECK(Service(&F, true) == MtkMusbFunctionEventControlStatus);
}

static void
TestAbortAndResetPrecedence(void)
{
  FIXTURE F;
  ConnectAndReset(&F, false);
  uint64_t OldBus = F.Events.BusToken;
  uint64_t Token = Setup(&F, SetAddress);
  CHECK(MtkMusbFunctionArmStatusIn(&F.Core, Token, 37) == MtkMusbFunctionOk);
  CompleteStatus(&F.Hw);
  F.Hw.Indexed16[0][TxCsr / 2] |= 0x10;
  Receive(&F.Hw, 0, SetAddress, 8);
  CHECK(Service(&F, true) == (MtkMusbFunctionEventControlAborted | MtkMusbFunctionEventSetup));
  CHECK(F.Events.ControlToken == Token && !F.Hw.Registers[Address]);
  Token = F.Events.SetupToken;
  CHECK(MtkMusbFunctionStallControl(&F.Core, Token) == MtkMusbFunctionOk);
  F.Hw.Indexed16[0][TxCsr / 2] |= 0x04;
  Token = Setup(&F, SetAddress);
  CHECK(MtkMusbFunctionArmStatusIn(&F.Core, Token, 37) == MtkMusbFunctionOk);
  CompleteStatus(&F.Hw);

  CHECK(Service(&F, true) == MtkMusbFunctionEventControlStatus);

  /* A packet that is no SETUP is dropped and stalled; the link stays up. */
  Receive(&F.Hw, 0, SetAddress, 0);
  CHECK(Service(&F, true) == 0 && !(F.Hw.Indexed16[0][TxCsr / 2] & 1) && (F.Hw.LastEp0 & 0x60) == 0x60);
  CHECK(F.Core.Connected && !F.Core.Faulted);
  F.Hw.Indexed16[0][TxCsr / 2] |= 0x04;
  Token = Setup(&F, SetAddress);
  CHECK(MtkMusbFunctionArmStatusIn(&F.Core, Token, 37) == MtkMusbFunctionOk);
  CompleteStatus(&F.Hw);

  /* Reset arrives between common and endpoint reads. Simulate a new SETUP
   * buffered before service finishes, with the old status IRQ coalesced. */
  F.Hw.ResetWhileReadingTx = 0x04;
  Receive(&F.Hw, 0, SetAddress, 8);
  CHECK(Service(&F, true) == MtkMusbFunctionEventReset);
  CHECK(F.Events.BusToken != OldBus && !F.Hw.Registers[Address]);
  CHECK(Service(&F, true) == MtkMusbFunctionEventSetup && F.Events.SetupToken != Token);
  Token = F.Events.SetupToken;
  CHECK(MtkMusbFunctionArmStatusIn(&F.Core, Token, 37) == MtkMusbFunctionOk);
  CompleteStatus(&F.Hw);
  F.Hw.Registers[IntrUsb] = 0x24;
  CHECK(Service(&F, true) == MtkMusbFunctionEventDetach);
  CHECK(!F.Hw.Registers[Address] && !(F.Hw.Registers[Power] & 0x40));
}

static void
TestBulk(void)
{
  FIXTURE F;
  uint16_t Length;
  uint8_t Bytes[512], Packet[512];
  for (unsigned I = 0; I < sizeof(Bytes); ++I) Bytes[I] = (uint8_t)I;
  ConnectAndReset(&F, false);
  uint64_t Bus = F.Events.BusToken;
  CHECK(MtkMusbFunctionConfigureBulk(&F.Core, Bus, true) == MtkMusbFunctionOk);
  CHECK(F.Hw.Indexed16[1][TxMaxp / 2] == 64 && F.Hw.Indexed16[1][RxMaxp / 2] == 64);
  CHECK(MtkMusbFunctionWriteBulkIn(&F.Core, Bus, Bytes, 65) == MtkMusbFunctionInvalid);
  Receive(&F.Hw, 1, Bytes, 65);
  CHECK(MtkMusbFunctionReadBulkOut(&F.Core, Bus, Packet, 512, &Length) ==
        MtkMusbFunctionProtocolError && Length == 0 && F.Hw.ReceiveOffset[1] == 0);
  F.Hw.Registers[Power] |= 0x10;
  F.Hw.Registers[IntrUsb] = 0x04;
  CHECK(Service(&F, true) == MtkMusbFunctionEventReset);
  CHECK(MtkMusbFunctionWriteBulkIn(&F.Core, Bus, Bytes, 64) == MtkMusbFunctionStale);
  Bus = F.Events.BusToken;
  CHECK(MtkMusbFunctionConfigureBulk(&F.Core, Bus, true) == MtkMusbFunctionOk);
  CHECK(F.Hw.Indexed16[1][TxMaxp / 2] == 512 && F.Hw.Indexed16[1][RxMaxp / 2] == 512);

  CHECK(MtkMusbFunctionWriteBulkIn(&F.Core, Bus, Bytes, 512) == MtkMusbFunctionOk);
  CHECK(memcmp(F.Hw.Transmit[1], Bytes, sizeof(Bytes)) == 0 && (F.Hw.LastTx & 0x20a7) == 0x20a3);
  CHECK(MtkMusbFunctionWriteBulkIn(&F.Core, Bus, NULL, 0) == MtkMusbFunctionBusy);
  CHECK(Service(&F, true) == 0);
  CompleteIn(&F.Hw, 1);
  CHECK(Service(&F, true) == MtkMusbFunctionEventBulkIn && Service(&F, true) == 0);
  CHECK(MtkMusbFunctionWriteBulkIn(&F.Core, Bus, NULL, 0) == MtkMusbFunctionOk);
  CHECK((F.Hw.Indexed16[1][TxCsr / 2] & 1) && !F.Hw.TransmitLength[1]);
  CompleteIn(&F.Hw, 1);
  CHECK(Service(&F, true) == MtkMusbFunctionEventBulkIn);

  Receive(&F.Hw, 1, Bytes, 511);
  CHECK(Service(&F, true) == MtkMusbFunctionEventBulkOutReady);
  CHECK(MtkMusbFunctionReadBulkOut(&F.Core, Bus, Packet, 510, &Length) ==
        MtkMusbFunctionBufferTooSmall && Length == 511 && !F.Hw.ReceiveOffset[1]);
  CHECK(MtkMusbFunctionReadBulkOut(&F.Core, Bus, Packet, 512, &Length) ==
        MtkMusbFunctionOk && Length == 511 && memcmp(Packet, Bytes, 511) == 0);
  CHECK(F.Hw.LastRx == 0x44 && !F.Hw.ReceiveLength[1]);
  Receive(&F.Hw, 1, NULL, 0);
  CHECK(MtkMusbFunctionReadBulkOut(&F.Core, Bus, NULL, 0, &Length) ==
        MtkMusbFunctionOk && Length == 0 && !(F.Hw.Indexed16[1][RxCsr / 2] & 1));

  /* Model status arriving between read and write. WZC writes preserve it. */
  F.Hw.TxInjectOnWrite = 0x20;
  CHECK(MtkMusbFunctionWriteBulkIn(&F.Core, Bus, Bytes, 4) == MtkMusbFunctionOk);
  CHECK(F.Hw.Indexed16[1][TxCsr / 2] & 0x20);
  /* A late stall handshake is acknowledged; the loaded packet stays. */
  CHECK(MtkMusbFunctionWriteBulkIn(&F.Core, Bus, Bytes, 4) == MtkMusbFunctionBusy);
  CHECK(Service(&F, true) == 0 && (F.Hw.Indexed16[1][TxCsr / 2] & 0x23) == 0x03);
  CompleteIn(&F.Hw, 1);
  CHECK(Service(&F, true) == MtkMusbFunctionEventBulkIn);
  CHECK(MtkMusbFunctionConfigureBulk(&F.Core, Bus, false) == MtkMusbFunctionOk);
  CHECK(MtkMusbFunctionConfigureBulk(&F.Core, Bus, true) == MtkMusbFunctionOk);
  Receive(&F.Hw, 1, Bytes, 8);
  F.Hw.RxInjectOnWrite = 0x40;
  CHECK(MtkMusbFunctionReadBulkOut(&F.Core, Bus, Packet, 512, &Length) ==
        MtkMusbFunctionOk && Length == 8);
  CHECK(F.Hw.Indexed16[1][RxCsr / 2] == 0x40);
  Receive(&F.Hw, 1, Bytes, 8);
  CHECK(MtkMusbFunctionReadBulkOut(&F.Core, Bus, Packet, 512, &Length) == MtkMusbFunctionBusy);
  CHECK(Service(&F, true) == MtkMusbFunctionEventBulkOutReady && !(F.Hw.Indexed16[1][RxCsr / 2] & 0x40));
  CHECK(MtkMusbFunctionReadBulkOut(&F.Core, Bus, Packet, 512, &Length) ==
        MtkMusbFunctionOk && Length == 8 && !memcmp(Packet, Bytes, 8));

  F.Hw.Registers[IntrUsb] = 0x04;
  F.Hw.Words[IntrTx / 2] = 2;
  CHECK(Service(&F, true) == MtkMusbFunctionEventReset);
  CHECK(F.Hw.Words[TxEnable / 2] == 1 && F.Hw.Words[RxEnable / 2] == 0);
}

static void
TestInterruptIn(void)
{
  FIXTURE F;
  uint8_t Data[64], Out[8];
  uint16_t Length;
  memset(Data, 0xa7, sizeof(Data));

  for (unsigned HighSpeed = 0; HighSpeed < 2; ++HighSpeed) {
    ConnectAndReset(&F, HighSpeed != 0);
    uint64_t Bus = F.Events.BusToken;
    unsigned Writes = F.Hw.Writes;
    CHECK(MtkMusbFunctionConfigureInterruptIn(&F.Core, Bus, 65) == MtkMusbFunctionInvalid);
    CHECK(MtkMusbFunctionConfigureInterruptIn(&F.Core, Bus, 28 | 0x0800) == MtkMusbFunctionInvalid);
    CHECK(MtkMusbFunctionConfigureInterruptIn(&F.Core, Bus, 28 | 0x8000) == MtkMusbFunctionInvalid);
    CHECK(F.Hw.Writes == Writes);
    CHECK(MtkMusbFunctionWriteInterruptIn(&F.Core, Bus, Data, 8) == MtkMusbFunctionNotReady);

    /* RNDIS notifications fit 8 bytes; the MTP descriptor permits 28. */
    CHECK(MtkMusbFunctionConfigureInterruptIn(&F.Core, Bus, 8) == MtkMusbFunctionOk);
    CHECK(F.Hw.Indexed16[2][TxMaxp / 2] == 8 && F.Hw.Indexed16[2][RxMaxp / 2] == 0);
    CHECK(F.Hw.Indexed8[2][TxFifoSz] == 3 && F.Hw.Indexed16[2][TxFifoAdd / 2] == 192);
    CHECK(F.Hw.Words[TxEnable / 2] == 5 && !F.Hw.Words[RxEnable / 2]);
    CHECK(MtkMusbFunctionWriteInterruptIn(&F.Core, Bus, Data, 9) == MtkMusbFunctionInvalid);
    CHECK(!F.Hw.TransmitLength[2]);
    CHECK(MtkMusbFunctionWriteInterruptIn(&F.Core, Bus, Data, 8) == MtkMusbFunctionOk);
    CHECK(F.Hw.TransmitLength[2] == 8 && !memcmp(Data, F.Hw.Transmit[2], 8) && !F.Hw.TransmitLength[1]);
    CHECK(MtkMusbFunctionConfigureInterruptIn(&F.Core, Bus, 28) == MtkMusbFunctionBusy);
    CHECK(MtkMusbFunctionWriteInterruptIn(&F.Core, Bus, NULL, 0) == MtkMusbFunctionBusy);
    CHECK(Service(&F, true) == 0);
    CompleteIn(&F.Hw, 2);
    CHECK(Service(&F, true) == MtkMusbFunctionEventInterruptIn && Service(&F, true) == 0);

    CHECK(MtkMusbFunctionConfigureBulk(&F.Core, Bus, true) == MtkMusbFunctionOk);
    CHECK(F.Hw.Indexed16[2][TxMaxp / 2] == 8 && F.Hw.Words[TxEnable / 2] == 7 &&
          F.Hw.Words[RxEnable / 2] == 2);
    CHECK(MtkMusbFunctionConfigureInterruptIn(&F.Core, Bus, 0) == MtkMusbFunctionOk);
    CHECK(F.Hw.Words[TxEnable / 2] == 3 && F.Hw.Words[RxEnable / 2] == 2);
    CHECK(MtkMusbFunctionConfigureInterruptIn(&F.Core, Bus, 28) == MtkMusbFunctionOk);
    CHECK(MtkMusbFunctionWriteInterruptIn(&F.Core, Bus, Data, 28) == MtkMusbFunctionOk);
    CHECK(MtkMusbFunctionWriteBulkIn(&F.Core, Bus, Data, 64) == MtkMusbFunctionOk);
    Receive(&F.Hw, 1, Data, 8);
    CompleteIn(&F.Hw, 1);
    CompleteIn(&F.Hw, 2);
    CHECK(Service(&F, true) == (MtkMusbFunctionEventBulkIn | MtkMusbFunctionEventBulkOutReady |
                               MtkMusbFunctionEventInterruptIn));
    CHECK(MtkMusbFunctionReadBulkOut(&F.Core, Bus, Out, sizeof(Out), &Length) ==
          MtkMusbFunctionOk && Length == 8 && !memcmp(Out, Data, 8));

    /* Reset dominates a stale TX2 completion and invalidates its bus token. */
    CHECK(MtkMusbFunctionWriteInterruptIn(&F.Core, Bus, NULL, 0) == MtkMusbFunctionOk);
    F.Hw.Words[IntrTx / 2] |= 4;
    F.Hw.Registers[IntrUsb] = 0x04;
    CHECK(Service(&F, true) == MtkMusbFunctionEventReset && F.Events.BusToken != Bus);
    CHECK(F.Hw.Words[TxEnable / 2] == 1 && !F.Hw.Words[RxEnable / 2] &&
          F.Hw.Indexed16[2][TxMaxp / 2] == 0 && !F.Core.InterruptInPending);
    CHECK(Service(&F, true) == 0 &&
          MtkMusbFunctionWriteInterruptIn(&F.Core, Bus, Data, 8) == MtkMusbFunctionStale);

    Bus = F.Events.BusToken;
    CHECK(MtkMusbFunctionConfigureInterruptIn(&F.Core, Bus, 64) == MtkMusbFunctionOk);
    CHECK(MtkMusbFunctionWriteInterruptIn(&F.Core, Bus, Data, 64) == MtkMusbFunctionOk);
    F.Hw.Registers[IntrUsb] = 0x24;
    F.Hw.Words[IntrTx / 2] |= 4;
    CHECK(Service(&F, true) == MtkMusbFunctionEventDetach);
    CHECK(!(F.Hw.Registers[Power] & 0x40) && !F.Hw.Indexed16[2][TxMaxp / 2] && !F.Core.InterruptInPending);
    CHECK(MtkMusbFunctionWriteInterruptIn(&F.Core, Bus, Data, 8) == MtkMusbFunctionNotReady);
    CHECK(MtkMusbFunctionConnect(&F.Core, MtkMusbFunctionConnectReady) == MtkMusbFunctionOk);
    F.Hw.Registers[IntrUsb] = 0x04;
    CHECK(Service(&F, true) == MtkMusbFunctionEventReset && F.Events.BusToken != Bus);
    CHECK(MtkMusbFunctionConfigureInterruptIn(&F.Core, Bus, 28) == MtkMusbFunctionStale);
    CHECK(MtkMusbFunctionConfigureInterruptIn(&F.Core, F.Events.BusToken, 1) == MtkMusbFunctionOk);
    CHECK(MtkMusbFunctionWriteInterruptIn(&F.Core, F.Events.BusToken, Data, 2) == MtkMusbFunctionInvalid);
  }
}

static void
TestHalt(void)
{
  FIXTURE F;
  uint8_t Data[8] = {1,2,3,4,5,6,7,8}, Out[8];
  uint16_t Length;
  bool Halted;

  ConnectAndReset(&F, true);
  uint64_t Bus = F.Events.BusToken;
  CHECK(MtkMusbFunctionGetHalt(&F.Core, Bus, 0x80, &Halted) == MtkMusbFunctionInvalid);
  CHECK(MtkMusbFunctionGetHalt(&F.Core, Bus, 0x02, &Halted) == MtkMusbFunctionInvalid);
  CHECK(MtkMusbFunctionGetHalt(&F.Core, Bus, MTK_MUSB_FUNCTION_INTERRUPT_IN, &Halted) ==
        MtkMusbFunctionNotReady);
  CHECK(MtkMusbFunctionConfigureBulk(&F.Core, Bus, true) == MtkMusbFunctionOk);
  CHECK(MtkMusbFunctionConfigureInterruptIn(&F.Core, Bus, 28) == MtkMusbFunctionOk);

  /* A ready ZLP and a software-owned packet with a latched completion both
   * block halt. No staging write may cancel or re-arm that packet. */
  CHECK(MtkMusbFunctionWriteBulkIn(&F.Core, Bus, NULL, 0) == MtkMusbFunctionOk);
  CHECK(MtkMusbFunctionSetHalt(&F.Core, Bus, 0x81, true) == MtkMusbFunctionBusy);
  /* CLEAR_FEATURE without a halt restarts at DATA0 and keeps the packet. */
  F.Hw.TxToggle[1] = 1;
  CHECK(MtkMusbFunctionSetHalt(&F.Core, Bus, 0x81, false) == MtkMusbFunctionOk);
  CHECK(!F.Hw.TxToggle[1] && F.Core.BulkInPending && (F.Hw.Indexed16[1][TxCsr / 2] & 1));
  CompleteIn(&F.Hw, 1);
  CHECK(MtkMusbFunctionSetHalt(&F.Core, Bus, 0x81, true) == MtkMusbFunctionBusy);
  CHECK(Service(&F, true) == MtkMusbFunctionEventBulkIn && F.Hw.TxToggle[1] == 1);
  CHECK(MtkMusbFunctionSetHalt(&F.Core, Bus, 0x81, true) == MtkMusbFunctionOk);
  CHECK(F.Hw.TxToggle[1] == 1 && F.Hw.LastTxEndpoint == 1 && !(F.Hw.LastTx & 0x40));
  CHECK(MtkMusbFunctionWriteBulkIn(&F.Core, Bus, Data, 8) == MtkMusbFunctionHalted);
  CHECK(MtkMusbFunctionGetHalt(&F.Core, Bus, 0x81, &Halted) == MtkMusbFunctionOk && Halted);
  unsigned Writes = F.Hw.Writes;
  CHECK(MtkMusbFunctionSetHalt(&F.Core, Bus, 0x81, true) == MtkMusbFunctionOk);
  CHECK(F.Hw.Writes == Writes + 1 && F.Hw.TxToggle[1] == 1); /* INDEX only */

  CHECK(MtkMusbFunctionWriteInterruptIn(&F.Core, Bus, Data, 8) == MtkMusbFunctionOk);
  CompleteIn(&F.Hw, 2);
  F.Hw.Indexed16[1][TxCsr / 2] |= 0x24; /* SENTSTALL and unrelated UNDERRUN. */
  F.Hw.Words[IntrTx / 2] |= 2;
  CHECK(Service(&F, true) == MtkMusbFunctionEventInterruptIn);
  CHECK((F.Hw.Indexed16[1][TxCsr / 2] & 0x34) == 0x14 && F.Hw.TxToggle[1] == 1);
  CHECK(MtkMusbFunctionSetHalt(&F.Core, Bus, 0x81, false) == MtkMusbFunctionOk);
  CHECK(F.Hw.LastTxEndpoint == 1 && (F.Hw.LastTx & 0x40) && !F.Hw.TxToggle[1] && F.Hw.TxToggle[2]);
  CHECK(MtkMusbFunctionGetHalt(&F.Core, Bus, 0x81, &Halted) == MtkMusbFunctionOk && !Halted);

  CHECK(MtkMusbFunctionSetHalt(&F.Core, Bus, 0x82, true) == MtkMusbFunctionOk);
  CHECK(F.Hw.TxToggle[2] == 1 && F.Hw.LastTxEndpoint == 2 && !(F.Hw.LastTx & 0x40));
  CHECK(MtkMusbFunctionWriteInterruptIn(&F.Core, Bus, NULL, 0) == MtkMusbFunctionHalted);
  F.Hw.Indexed16[2][TxCsr / 2] |= 0x20;
  F.Hw.Words[IntrTx / 2] |= 4;
  CHECK(Service(&F, true) == 0 && (F.Hw.Indexed16[2][TxCsr / 2] & 0x30) == 0x10);
  CHECK(MtkMusbFunctionSetHalt(&F.Core, Bus, 0x82, false) == MtkMusbFunctionOk && !F.Hw.TxToggle[2]);
  CHECK(MtkMusbFunctionWriteInterruptIn(&F.Core, Bus, Data, 8) == MtkMusbFunctionOk);

  Receive(&F.Hw, 1, Data, 8);
  CHECK(MtkMusbFunctionSetHalt(&F.Core, Bus, 0x01, true) == MtkMusbFunctionBusy);
  CHECK(F.Hw.ReceiveLength[1] == 8 && F.Hw.RxToggle == 1);
  CHECK(MtkMusbFunctionSetHalt(&F.Core, Bus, 0x01, false) == MtkMusbFunctionOk);
  CHECK(F.Hw.ReceiveLength[1] == 8 && !F.Hw.RxToggle);
  CHECK(MtkMusbFunctionReadBulkOut(&F.Core, Bus, Out, sizeof(Out), &Length) == MtkMusbFunctionOk &&
        Length == 8 && !memcmp(Out, Data, 8));

  F.Hw.RxInjectOnWrite = 1; /* An OUT packet races SENDSTALL. */
  CHECK(MtkMusbFunctionSetHalt(&F.Core, Bus, 0x01, true) == MtkMusbFunctionOk);
  CHECK(!(F.Hw.LastRx & 0x80) && F.Hw.ReceiveLength[1] == 3 && F.Hw.RxToggle);
  CHECK(MtkMusbFunctionReadBulkOut(&F.Core, Bus, Out, sizeof(Out), &Length) == MtkMusbFunctionHalted);
  F.Hw.Indexed16[1][RxCsr / 2] |= 0x40;
  F.Hw.Words[IntrRx / 2] |= 2;
  CompleteIn(&F.Hw, 2);
  CHECK(Service(&F, true) == MtkMusbFunctionEventInterruptIn);
  CHECK((F.Hw.Indexed16[1][RxCsr / 2] & 0x61) == 0x21 && F.Hw.ReceiveLength[1] == 3);
  CHECK(MtkMusbFunctionSetHalt(&F.Core, Bus, 0x01, false) == MtkMusbFunctionOk);
  CHECK((F.Hw.LastRx & 0xF0) == 0x90 && !F.Hw.ReceiveLength[1] && !F.Hw.RxToggle);
  CHECK(MtkMusbFunctionGetHalt(&F.Core, Bus, 0x01, &Halted) == MtkMusbFunctionOk && !Halted);

  CHECK(MtkMusbFunctionSetHalt(&F.Core, Bus, 0x82, true) == MtkMusbFunctionOk);
  F.Hw.Registers[IntrUsb] = 0x04;
  CHECK(Service(&F, true) == MtkMusbFunctionEventReset);
  CHECK(MtkMusbFunctionGetHalt(&F.Core, Bus, 0x82, &Halted) == MtkMusbFunctionStale);
  Bus = F.Events.BusToken;
  CHECK(MtkMusbFunctionConfigureInterruptIn(&F.Core, Bus, 28) == MtkMusbFunctionOk);
  CHECK(MtkMusbFunctionGetHalt(&F.Core, Bus, 0x82, &Halted) == MtkMusbFunctionOk && !Halted);
}

static void
TestEndpointAbort(void)
{
  FIXTURE F;
  const uint8_t Old[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  const uint8_t New[8] = {8, 7, 6, 5, 4, 3, 2, 1};
  uint8_t Out[8];
  uint16_t Length;
  bool Halted;
  ConnectAndReset(&F, true);
  uint64_t Bus = F.Events.BusToken;
  CHECK(MtkMusbFunctionConfigureBulk(&F.Core, Bus, true) == MtkMusbFunctionOk);
  CHECK(MtkMusbFunctionConfigureInterruptIn(&F.Core, Bus, 28) == MtkMusbFunctionOk);
  unsigned Writes = F.Hw.Writes;
  CHECK(MtkMusbFunctionAbortEndpoint(&F.Core, Bus + 1, 0x01) == MtkMusbFunctionStale);
  CHECK(MtkMusbFunctionAbortEndpoint(&F.Core, Bus, 0x00) == MtkMusbFunctionInvalid);
  CHECK(F.Hw.Writes == Writes);

  uint64_t Control = Setup(&F, SetAddress);
  CHECK(MtkMusbFunctionArmStatusIn(&F.Core, Control, 37) == MtkMusbFunctionOk);
  const uint16_t ControlCsr = F.Hw.Indexed16[0][TxCsr / 2];
  F.Hw.Words[IntrRx / 2] = 0x12;
  F.Hw.Words[IntrTx / 2] = 0x17;
  F.Hw.Words[RxEnable / 2] |= 0x10;
  F.Hw.Words[TxEnable / 2] |= 0x10;
  CHECK(MtkMusbFunctionAbortEndpoint(&F.Core, Bus, 0x01) == MtkMusbFunctionOk);
  CHECK(F.Hw.RxFlushes == 0 && F.Hw.Words[IntrRx / 2] == 0x10 && F.Hw.Words[IntrTx / 2] == 0x17);
  CHECK(F.Hw.Words[RxEnable / 2] == 0x12 && F.Hw.Words[TxEnable / 2] == 0x17);
  CHECK(F.Hw.Indexed16[0][TxCsr / 2] == ControlCsr && F.Core.SetupToken == Control);

  CHECK(MtkMusbFunctionWriteBulkIn(&F.Core, Bus, Old, sizeof(Old)) == MtkMusbFunctionOk);
  CHECK(MtkMusbFunctionWriteInterruptIn(&F.Core, Bus, Old, sizeof(Old)) == MtkMusbFunctionOk);
  Receive(&F.Hw, 1, Old, sizeof(Old));
  CHECK(MtkMusbFunctionAbortEndpoint(&F.Core, Bus, 0x01) == MtkMusbFunctionOk);
  CHECK(F.Hw.RxFlushes == 2 && F.Hw.RxEnabledAtFlush == 0x10 && F.Hw.RxToggle == 1);
  CHECK(F.Core.BulkInPending && F.Core.InterruptInPending && !F.Hw.ReceiveLength[1]);
  CHECK(F.Hw.LastRx == 0x55 && F.Hw.Words[IntrTx / 2] == 0x17 && F.Hw.Words[IntrRx / 2] == 0x10);
  Receive(&F.Hw, 1, New, sizeof(New));

  F.Hw.TxToggle[1] = 1;
  CHECK(MtkMusbFunctionAbortEndpoint(&F.Core, Bus, 0x81) == MtkMusbFunctionOk);
  CHECK(F.Hw.TxFlushes[1] == 2 && F.Hw.TxEnabledAtFlush == 0x15 && F.Hw.TxToggle[1] == 1);
  CHECK(F.Hw.LastTx == 0x20ae && F.Hw.LastTxEndpoint == 1 && F.Hw.Words[IntrTx / 2] == 0x15);
  CHECK(!F.Core.BulkInPending && !F.Hw.TransmitLength[1] && F.Core.InterruptInPending);
  CHECK(F.Hw.ReceiveLength[1] == sizeof(New) && F.Hw.Words[IntrRx / 2] == 0x12);
  CHECK(MtkMusbFunctionWriteBulkIn(&F.Core, Bus, New, sizeof(New)) == MtkMusbFunctionOk);

  F.Hw.TxToggle[2] = 1;
  CHECK(MtkMusbFunctionAbortEndpoint(&F.Core, Bus, 0x82) == MtkMusbFunctionOk);
  CHECK(F.Hw.TxFlushes[2] == 2 && F.Hw.TxEnabledAtFlush == 0x13 && F.Hw.TxToggle[2] == 1);
  CHECK(F.Hw.Words[IntrTx / 2] == 0x11 && F.Hw.Words[TxEnable / 2] == 0x17);
  CHECK(!F.Core.InterruptInPending && F.Core.BulkInPending);
  CHECK(F.Hw.TransmitLength[1] == sizeof(New) && !memcmp(F.Hw.Transmit[1], New, sizeof(New)));
  CHECK(MtkMusbFunctionWriteInterruptIn(&F.Core, Bus, NULL, 0) == MtkMusbFunctionOk);
  CHECK(MtkMusbFunctionAbortEndpoint(&F.Core, Bus, 0x82) == MtkMusbFunctionOk);
  CHECK(F.Hw.TxFlushes[2] == 4 && !(F.Hw.Indexed16[2][TxCsr / 2] & 3U));
  CHECK(MtkMusbFunctionWriteInterruptIn(&F.Core, Bus, New, sizeof(New)) == MtkMusbFunctionOk);

  /* An IRQ can be delivered late. The new packets are still in their FIFOs. */
  F.Hw.Words[IntrTx / 2] |= 6;
  CompleteStatus(&F.Hw);
  CHECK(Service(&F, true) == (MtkMusbFunctionEventControlStatus | MtkMusbFunctionEventBulkOutReady));
  CHECK(F.Events.ControlToken == Control && F.Hw.Registers[Address] == 37);
  CHECK(F.Core.BulkInPending && F.Core.InterruptInPending);
  CHECK(MtkMusbFunctionReadBulkOut(&F.Core, Bus, Out, sizeof(Out), &Length) == MtkMusbFunctionOk &&
        Length == sizeof(New) && !memcmp(Out, New, Length));
  CompleteIn(&F.Hw, 1);
  CompleteIn(&F.Hw, 2);
  CHECK(Service(&F, true) == (MtkMusbFunctionEventBulkIn | MtkMusbFunctionEventInterruptIn));

  /* Suspend owns the same FIFO and lease. Cancel retains the halt state. */
  CHECK(MtkMusbFunctionSetHalt(&F.Core, Bus, 0x01, true) == MtkMusbFunctionOk);
  Receive(&F.Hw, 1, Old, sizeof(Old)); /* OUT races the halt. */
  F.Hw.Registers[IntrUsb] = 1;
  CHECK(Service(&F, true) == MtkMusbFunctionEventSuspend);
  CHECK(MtkMusbFunctionAbortEndpoint(&F.Core, Bus, 0x01) == MtkMusbFunctionOk);
  CHECK(F.Core.Suspended && !F.Hw.ReceiveLength[1] && (F.Hw.LastRx & 0xa0) == 0x20);
  CHECK(F.Core.Connected && !F.Core.Faulted && F.Core.BusToken == Bus &&
        F.Hw.Pullups == 1 && (F.Hw.Registers[Power] & 0x40));
  F.Hw.Registers[IntrUsb] = 2;
  CHECK(Service(&F, true) == MtkMusbFunctionEventResume);
  CHECK(MtkMusbFunctionGetHalt(&F.Core, Bus, 0x01, &Halted) == MtkMusbFunctionOk && Halted);

  /* A real reset remains pending for the normal service. */
  F.Hw.Registers[IntrUsb] = 4;
  Writes = F.Hw.Writes;
  CHECK(MtkMusbFunctionAbortEndpoint(&F.Core, Bus, 0x81) == MtkMusbFunctionBusy);
  CHECK(F.Hw.Writes == Writes && F.Hw.Registers[IntrUsb] == 4);
  CHECK(Service(&F, true) == MtkMusbFunctionEventReset);
}

static void
TestEndpointAbortFault(void)
{
  FIXTURE F;
  const uint8_t Data[] = {1, 2, 3, 4};
  ConnectAndReset(&F, true);
  uint64_t Bus = F.Events.BusToken;
  CHECK(MtkMusbFunctionConfigureBulk(&F.Core, Bus, true) == MtkMusbFunctionOk);
  CHECK(MtkMusbFunctionWriteBulkIn(&F.Core, Bus, Data, sizeof(Data)) == MtkMusbFunctionOk);
  F.Hw.StuckTxFlush = true;
  CHECK(MtkMusbFunctionAbortEndpoint(&F.Core, Bus, 0x81) == MtkMusbFunctionIoError);
  CHECK(F.Hw.TxFlushes[1] == 4 && F.Core.Faulted && !F.Core.Connected &&
        !(F.Hw.Registers[Power] & 0x40));
}

int
main(void)
{
  TestConnect();
  TestStatusAndAddress();
  TestControlIn();
  TestControlOut();
  TestAbortAndResetPrecedence();
  TestBulk();
  TestInterruptIn();
  TestHalt();
  TestEndpointAbort();
  TestEndpointAbortFault();
  printf("MUSB function core: ten native scenarios, %u checks passed\n", Checks);
  return 0;
}
