/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "FunctionCore.h"

#include <stddef.h>

/* MT6789 indexed endpoint window and W1C interrupts. See the stock
 * mtk_musb_reg.h and generic_interrupt in musb_core.c. */
enum {
  RegAddress = 0x00, RegPower = 0x01,
  RegIntrTx = 0x02, RegIntrRx = 0x04,
  RegIntrTxEnable = 0x06, RegIntrRxEnable = 0x08,
  RegIntrUsb = 0x0a, RegIntrUsbEnable = 0x0b,
  RegIndex = 0x0e, RegTxMaxp = 0x10, RegTxCsr = 0x12,
  RegRxMaxp = 0x14, RegRxCsr = 0x16, RegRxCount = 0x18,
  RegConfigData = 0x1f, RegFifo0 = 0x20, RegFifo1 = 0x24, RegFifo2 = 0x28,
  RegDevctl = 0x60, RegTxFifoSz = 0x62, RegRxFifoSz = 0x63,
  RegTxFifoAdd = 0x64, RegRxFifoAdd = 0x66
};

enum {
  PowerEnableSuspend = 0x01, PowerSuspended = 0x02, PowerResume = 0x04,
  PowerReset = 0x08, PowerHighSpeed = 0x10, PowerHighSpeedEnable = 0x20,
  PowerSoftConnect = 0x40,
  DevctlSession = 0x01, DevctlHostRequest = 0x02, DevctlHostMode = 0x04,
  DevctlVbusValid = 0x18, DevctlBDevice = 0x80,
  ConfigSoftConnect = 0x02, ConfigDynamicFifo = 0x04,
  IntrSuspend = 0x01, IntrResume = 0x02, IntrReset = 0x04,
  IntrDisconnect = 0x20, IntrVbusError = 0x80,
  IntrDetach = IntrDisconnect | IntrVbusError,
  IntrBus = IntrDetach | IntrReset | IntrSuspend | IntrResume,
  IntrEp0 = 1U << 0, IntrBulk = 1U << 1, IntrInterrupt = 1U << 2
};

enum {
  Csr0RxReady = 0x0001, Csr0TxReady = 0x0002, Csr0SentStall = 0x0004,
  Csr0DataEnd = 0x0008, Csr0SetupEnd = 0x0010, Csr0SendStall = 0x0020,
  Csr0ServiceRx = 0x0040, Csr0ServiceSetup = 0x0080, Csr0Flush = 0x0100,
  Csr0Aborted = Csr0SentStall | Csr0SetupEnd,
  TxReady = 0x0001, TxNotEmpty = 0x0002, TxUnderrun = 0x0004, TxFlush = 0x0008,
  TxSendStall = 0x0010, TxSentStall = 0x0020, TxClearToggle = 0x0040,
  TxIncomplete = 0x0080, TxDmaMode = 0x0400, TxForceToggle = 0x0800,
  TxDmaEnable = 0x1000, TxMode = 0x2000, TxIso = 0x4000, TxAutoSet = 0x8000,
  TxWzc = TxIncomplete | TxSentStall | TxUnderrun | TxNotEmpty,
  TxForeign = TxDmaMode | TxForceToggle | TxDmaEnable | TxIso | TxAutoSet,
  RxReady = 0x0001, RxFull = 0x0002, RxOverrun = 0x0004, RxDataError = 0x0008,
  RxFlush = 0x0010, RxSendStall = 0x0020, RxSentStall = 0x0040,
  RxClearToggle = 0x0080, RxIncomplete = 0x0100, RxDmaMode = 0x0800,
  RxDisableNyet = 0x1000, RxDmaEnable = 0x2000, RxIso = 0x4000, RxAutoClear = 0x8000,
  RxWzc = RxSentStall | RxOverrun | RxReady,
  RxForeign = RxDmaMode | RxDisableNyet | RxDmaEnable | RxIso | RxAutoClear
};

enum {
  SetupLength = 8, InvalidAddress = 0xfe,
  BulkFifoSizeCode = 6, BulkFifoBytes = 512, FifoAddressUnit = 8,
  /* Stock musb_g_reset resets its gadget FIFO allocator to 512. */
  BulkTxStart = 512,
  BulkRxStart = BulkTxStart + BulkFifoBytes,
  InterruptFifoStart = BulkRxStart + BulkFifoBytes,
  InterruptFifoSizeCode = 3,
  T70FifoBytes = 8192
};

_Static_assert(BulkTxStart >= MTK_MUSB_FUNCTION_EP0_PACKET &&
               InterruptFifoStart + MTK_MUSB_FUNCTION_INTERRUPT_MAX_PACKET <= T70FifoBytes,
               "T70 endpoint SRAM");
_Static_assert((FifoAddressUnit << BulkFifoSizeCode) == BulkFifoBytes, "bulk FIFOSZ encoding");
_Static_assert((FifoAddressUnit << InterruptFifoSizeCode) == MTK_MUSB_FUNCTION_INTERRUPT_MAX_PACKET,
               "interrupt FIFOSZ encoding");

static bool
Read8(MTK_MUSB_FUNCTION *Core, uint32_t Offset, uint8_t *Value)
{
  return Core->Io.Read8(Core->Io.Context, Offset, Value);
}

static bool
Read16(MTK_MUSB_FUNCTION *Core, uint32_t Offset, uint16_t *Value)
{
  return Core->Io.Read16(Core->Io.Context, Offset, Value);
}

static bool
Write8(MTK_MUSB_FUNCTION *Core, uint32_t Offset, uint8_t Value)
{
  return Core->Io.Write8(Core->Io.Context, Offset, Value);
}

static bool
Write16(MTK_MUSB_FUNCTION *Core, uint32_t Offset, uint16_t Value)
{
  return Core->Io.Write16(Core->Io.Context, Offset, Value);
}

static bool
ReadCsr(MTK_MUSB_FUNCTION *Core, uint32_t Offset, uint16_t *Value)
{
  return Read16(Core, Offset, Value) && *Value != UINT16_MAX;
}

static bool
ReadFifo(MTK_MUSB_FUNCTION *Core, uint32_t Fifo, uint8_t *Data, uint16_t Length)
{
  for (uint16_t Index = 0; Index < Length; ++Index) {
    if (!Read8(Core, Fifo, &Data[Index])) return false;
  }
  return true;
}

static bool
WriteFifo(MTK_MUSB_FUNCTION *Core, uint32_t Fifo, const uint8_t *Data, uint16_t Length)
{
  for (uint16_t Index = 0; Index < Length; ++Index) {
    if (!Write8(Core, Fifo, Data[Index])) return false;
  }
  return true;
}

static void
ClearControl(MTK_MUSB_FUNCTION *Core)
{
  Core->ControlPhase = MtkMusbFunctionAwaitSetup;
  Core->ControlRemaining = 0;
  Core->SetupAddress = MTK_MUSB_FUNCTION_NO_ADDRESS;
  Core->PendingAddress = MTK_MUSB_FUNCTION_NO_ADDRESS;
  Core->SetupNoDataIn = false;
  Core->ControlInPending = false;
  Core->ControlStatusIrq = false;
}

static bool
MaskInterrupts(MTK_MUSB_FUNCTION *Core)
{
  bool Common = Write8(Core, RegIntrUsbEnable, 0);
  bool Tx = Write16(Core, RegIntrTxEnable, 0);
  bool Rx = Write16(Core, RegIntrRxEnable, 0);
  return Common && Tx && Rx;
}

static bool
PullupOff(MTK_MUSB_FUNCTION *Core)
{
  uint8_t Power;
  if (!Read8(Core, RegPower, &Power) || Power == UINT8_MAX) return false;
  if (!(Power & PowerSoftConnect)) return true;
  return Write8(Core, RegPower,
                (uint8_t)(Power & ~(PowerSoftConnect | PowerReset | PowerResume))) &&
         Read8(Core, RegPower, &Power) && !(Power & PowerSoftConnect);
}

static MTK_MUSB_FUNCTION_RESULT
IoError(MTK_MUSB_FUNCTION *Core)
{
  if (Core->Claimed && !Core->Faulted) {
    /* Failed accesses may have taken effect. Try once to park the pull-up
     * and interrupt sources while the caller still owns the clocked core. */
    (void)PullupOff(Core);
    (void)MaskInterrupts(Core);
  }
  Core->Faulted = true;
  Core->Connected = false;
  ClearControl(Core);
  Core->BulkPacket = 0;
  Core->InterruptPacket = 0;
  Core->BulkInPending = false;
  Core->InterruptInPending = false;
  return MtkMusbFunctionIoError;
}

static bool
AckPending(MTK_MUSB_FUNCTION *Core, uint8_t Usb, uint16_t Tx, uint16_t Rx)
{
  return (!Rx || Write16(Core, RegIntrRx, Rx)) &&
         (!Tx || Write16(Core, RegIntrTx, Tx)) &&
         (!Usb || Write8(Core, RegIntrUsb, Usb));
}

static bool
DiscardPending(MTK_MUSB_FUNCTION *Core)
{
  uint8_t Usb;
  uint16_t Tx, Rx;
  return Read8(Core, RegIntrUsb, &Usb) && Usb != UINT8_MAX &&
         ReadCsr(Core, RegIntrTx, &Tx) && ReadCsr(Core, RegIntrRx, &Rx) &&
         AckPending(Core, Usb & IntrBus, Tx & (IntrEp0 | IntrBulk | IntrInterrupt), Rx & IntrBulk);
}

static bool
BulkIdleOrOwned(MTK_MUSB_FUNCTION *Core, bool OwnPackets, uint16_t *Tx, uint16_t *Rx)
{
  return Write8(Core, RegIndex, 1) &&
         ReadCsr(Core, RegTxCsr, Tx) && ReadCsr(Core, RegRxCsr, Rx) &&
         !(*Tx & TxForeign) && !(*Rx & RxForeign) &&
         (OwnPackets || (!(*Tx & (TxReady | TxNotEmpty)) && !(*Rx & (RxReady | RxFull))));
}

static bool
ProgramBulkFifos(MTK_MUSB_FUNCTION *Core)
{
  uint8_t TxSize, RxSize;
  uint16_t TxAddress, RxAddress;
  return Write8(Core, RegTxFifoSz, BulkFifoSizeCode) &&
         Write8(Core, RegRxFifoSz, BulkFifoSizeCode) &&
         Write16(Core, RegTxFifoAdd, BulkTxStart / FifoAddressUnit) &&
         Write16(Core, RegRxFifoAdd, BulkRxStart / FifoAddressUnit) &&
         Read8(Core, RegTxFifoSz, &TxSize) && TxSize == BulkFifoSizeCode &&
         Read8(Core, RegRxFifoSz, &RxSize) && RxSize == BulkFifoSizeCode &&
         Read16(Core, RegTxFifoAdd, &TxAddress) && TxAddress == BulkTxStart / FifoAddressUnit &&
         Read16(Core, RegRxFifoAdd, &RxAddress) && RxAddress == BulkRxStart / FifoAddressUnit;
}

static bool
ResetBulk(MTK_MUSB_FUNCTION *Core, uint16_t MaxPacket, bool KeepOthers)
{
  uint16_t Tx, Rx, TxCommand, RxCommand;
  uint16_t OtherTx = KeepOthers ? IntrEp0 | (Core->InterruptPacket ? IntrInterrupt : 0) : 0;
  if (!Write16(Core, RegIntrTxEnable, OtherTx) || !Write16(Core, RegIntrRxEnable, 0) ||
      !BulkIdleOrOwned(Core, true, &Tx, &Rx)) return false;

  /* Flush only this client's single buffers. Reset deliberately retires
   * their old WZC errors and resets their toggles. */
  TxCommand = TxMode | TxClearToggle;
  if (Tx & (TxReady | TxNotEmpty)) TxCommand |= TxFlush;
  RxCommand = RxClearToggle;
  if (Rx & (RxReady | RxFull)) RxCommand |= RxFlush | (Rx & RxReady);
  if (!Write16(Core, RegTxCsr, TxCommand) || !Write16(Core, RegRxCsr, RxCommand) ||
      !ReadCsr(Core, RegTxCsr, &Tx) || (Tx & (TxReady | TxNotEmpty)) ||
      !ReadCsr(Core, RegRxCsr, &Rx) || (Rx & (RxReady | RxFull)) ||
      !Write16(Core, RegTxMaxp, 0) || !Write16(Core, RegRxMaxp, 0) ||
      !ReadCsr(Core, RegIntrTx, &Tx) || !ReadCsr(Core, RegIntrRx, &Rx) ||
      !AckPending(Core, 0, Tx & IntrBulk, Rx & IntrBulk)) return false;
  if (MaxPacket &&
      (!ProgramBulkFifos(Core) ||
       !Write16(Core, RegTxMaxp, MaxPacket) || !Write16(Core, RegRxMaxp, MaxPacket) ||
       !Write16(Core, RegIntrRxEnable, IntrBulk) ||
       !Write16(Core, RegIntrTxEnable, OtherTx | IntrBulk))) return false;
  Core->BulkPacket = MaxPacket;
  Core->BulkInPending = false;
  return true;
}

static bool
ResetInterruptIn(MTK_MUSB_FUNCTION *Core, uint16_t MaxPacket, bool KeepOthers)
{
  uint16_t Tx, Address, Readback, Command;
  uint8_t Size;
  uint16_t OtherTx = KeepOthers ? IntrEp0 | (Core->BulkPacket ? IntrBulk : 0) : 0;

  if (!Write16(Core, RegIntrTxEnable, OtherTx) || !Write8(Core, RegIndex, 2) ||
      !ReadCsr(Core, RegTxCsr, &Tx) || (Tx & TxForeign)) return false;

  Command = TxMode | TxClearToggle;
  if (Tx & (TxReady | TxNotEmpty)) Command |= TxFlush;
  if (!Write16(Core, RegTxCsr, Command) ||
      !ReadCsr(Core, RegTxCsr, &Tx) || (Tx & (TxReady | TxNotEmpty)) ||
      !Write16(Core, RegTxMaxp, 0) || !ReadCsr(Core, RegIntrTx, &Tx) ||
      !AckPending(Core, 0, Tx & IntrInterrupt, 0)) return false;

  if (MaxPacket &&
      (!Write8(Core, RegTxFifoSz, InterruptFifoSizeCode) ||
       !Write16(Core, RegTxFifoAdd, InterruptFifoStart / FifoAddressUnit) ||
       !Read8(Core, RegTxFifoSz, &Size) || Size != InterruptFifoSizeCode ||
       !Read16(Core, RegTxFifoAdd, &Address) || Address != InterruptFifoStart / FifoAddressUnit ||
       !Write16(Core, RegTxMaxp, MaxPacket) ||
       !Read16(Core, RegTxMaxp, &Readback) || Readback != MaxPacket ||
       !Write16(Core, RegIntrTxEnable, OtherTx | IntrInterrupt))) return false;
  Core->InterruptPacket = MaxPacket;
  Core->InterruptInPending = false;
  return true;
}

static bool
BDeviceWithVbus(uint8_t Devctl)
{
  return (Devctl & (DevctlBDevice | DevctlVbusValid | DevctlHostMode | DevctlHostRequest)) ==
         (DevctlBDevice | DevctlVbusValid);
}

MTK_MUSB_FUNCTION_RESULT
MtkMusbFunctionInitialize(MTK_MUSB_FUNCTION *Core, const MTK_MUSB_FUNCTION_IO *Io)
{
  if (!Core || !Io || !Io->Read8 || !Io->Read16 || !Io->Write8 || !Io->Write16)
    return MtkMusbFunctionInvalid;
  *Core = (MTK_MUSB_FUNCTION){ .Io = *Io };
  ClearControl(Core);
  return MtkMusbFunctionOk;
}

MTK_MUSB_FUNCTION_RESULT
MtkMusbFunctionConnect(MTK_MUSB_FUNCTION *Core, uint32_t Prerequisites)
{
  uint8_t Devctl, Power, Config;
  uint16_t Csr, Tx, Rx;
  if (!Core || !Core->Io.Read8) return MtkMusbFunctionInvalid;
  if (Prerequisites != MtkMusbFunctionConnectReady) return MtkMusbFunctionNotReady;
  if (Core->Claimed) return Core->Faulted ? MtkMusbFunctionIoError : MtkMusbFunctionBusy;
  if (!Read8(Core, RegDevctl, &Devctl) || !Read8(Core, RegPower, &Power) ||
      Devctl == UINT8_MAX || Power == UINT8_MAX) return MtkMusbFunctionIoError;
  if (!BDeviceWithVbus(Devctl) || (Devctl & DevctlSession) ||
      (Power & (PowerSoftConnect | PowerReset | PowerResume | PowerSuspended)))
    return MtkMusbFunctionNotReady;
  if (!Write8(Core, RegIndex, 0) || !Read8(Core, RegConfigData, &Config) ||
      Config == UINT8_MAX || !ReadCsr(Core, RegTxCsr, &Csr)) return MtkMusbFunctionIoError;
  if ((Config & (ConfigDynamicFifo | ConfigSoftConnect)) !=
      (ConfigDynamicFifo | ConfigSoftConnect)) return MtkMusbFunctionUnsupported;
  if ((Csr & (Csr0RxReady | Csr0TxReady | Csr0DataEnd | Csr0Aborted | Csr0SendStall)) ||
      !BulkIdleOrOwned(Core, false, &Tx, &Rx) ||
      !Write8(Core, RegIndex, 2) || !ReadCsr(Core, RegTxCsr, &Tx) ||
      (Tx & (TxForeign | TxReady | TxNotEmpty))) return MtkMusbFunctionNotReady;

  Core->Claimed = true;
  Core->Speed = MtkMusbFunctionSpeedUnknown;
  ClearControl(Core);
  if (!MaskInterrupts(Core) || !Write8(Core, RegAddress, 0) ||
      !ResetInterruptIn(Core, 0, false) || !ResetBulk(Core, 0, false) ||
      !ProgramBulkFifos(Core) || !DiscardPending(Core) ||
      !Write16(Core, RegIntrTxEnable, IntrEp0) || !Write8(Core, RegIntrUsbEnable, IntrBus) ||
      !Read8(Core, RegDevctl, &Devctl) || !BDeviceWithVbus(Devctl) || (Devctl & DevctlSession) ||
      !Write8(Core, RegPower, PowerHighSpeedEnable | PowerEnableSuspend | PowerSoftConnect) ||
      !Read8(Core, RegPower, &Power) || Power == UINT8_MAX || !(Power & PowerSoftConnect))
    return IoError(Core);

  Core->Connected = true;
  return MtkMusbFunctionOk;
}

MTK_MUSB_FUNCTION_RESULT
MtkMusbFunctionDisconnect(MTK_MUSB_FUNCTION *Core)
{
  uint8_t Devctl;
  uint16_t Csr;
  bool Disconnected, Masked;
  if (!Core || !Core->Io.Read8) return MtkMusbFunctionInvalid;
  if (!Core->Claimed) return MtkMusbFunctionOk;

  Disconnected = PullupOff(Core);
  Masked = MaskInterrupts(Core);
  if (!Disconnected || !Masked || !Read8(Core, RegDevctl, &Devctl) ||
      (Devctl & (DevctlHostMode | DevctlHostRequest)) ||
      !Write8(Core, RegIndex, 0) || !ReadCsr(Core, RegTxCsr, &Csr) ||
      ((Csr & (Csr0RxReady | Csr0TxReady)) && !Write16(Core, RegTxCsr, Csr0Flush)) ||
      !Write16(Core, RegTxCsr, (Csr & Csr0SetupEnd) ? Csr0ServiceSetup : 0) ||
      !Write8(Core, RegAddress, 0) || !ResetBulk(Core, 0, false) ||
      !ResetInterruptIn(Core, 0, false) || !DiscardPending(Core)) return IoError(Core);

  Core->Claimed = false;
  Core->Connected = false;
  Core->Faulted = false;
  Core->Suspended = false;
  Core->Speed = MtkMusbFunctionSpeedUnknown;
  ClearControl(Core);
  return MtkMusbFunctionOk;
}

static MTK_MUSB_FUNCTION_RESULT
CheckTransfer(MTK_MUSB_FUNCTION *Core, bool Aborting)
{
  uint8_t Usb, Devctl;
  if (!Core || !Core->Connected || (!Aborting && Core->Suspended) ||
      Core->Speed == MtkMusbFunctionSpeedUnknown) return MtkMusbFunctionNotReady;
  if (!Read8(Core, RegIntrUsb, &Usb) || Usb == UINT8_MAX ||
      !Read8(Core, RegDevctl, &Devctl) || Devctl == UINT8_MAX) return IoError(Core);
  uint8_t Stop = IntrDetach | IntrReset | (Aborting ? 0 : IntrSuspend);
  if ((Usb & Stop) || !BDeviceWithVbus(Devctl)) return MtkMusbFunctionBusy;
  return MtkMusbFunctionOk;
}

static MTK_MUSB_FUNCTION_RESULT
ReadSetup(MTK_MUSB_FUNCTION *Core, MTK_MUSB_FUNCTION_EVENTS *Events)
{
  uint8_t Count;
  if (!Read8(Core, RegRxCount, &Count)) return IoError(Core);
  if (Count != SetupLength) {
    /* A premature OUT status can leave a zero-length packet after SETUPEND. */
    if (!Count && (Events->Flags & MtkMusbFunctionEventControlAborted))
      return Write16(Core, RegTxCsr, Csr0ServiceRx | Csr0SentStall) ?
             MtkMusbFunctionOk : IoError(Core);
    /* Not a SETUP: stock reports it and goes on (musb_g_ep0_irq). A protocol
     * stall lasts until the next SETUP (USB 2.0 8.5.3.4). */
    return Write16(Core, RegTxCsr, Csr0ServiceRx | Csr0SendStall | Csr0SentStall) ?
           MtkMusbFunctionOk : IoError(Core);
  }
  if (!ReadFifo(Core, RegFifo0, Events->Setup, Count) || Core->SetupToken == UINT64_MAX)
    return IoError(Core);

  ++Core->SetupToken;
  Core->ControlRemaining = (uint16_t)(Events->Setup[6] | ((uint16_t)Events->Setup[7] << 8));
  if ((Events->Setup[0] & 0x60U) == 0 && Events->Setup[1] == 5) {
    Core->SetupAddress = InvalidAddress;
    if (Events->Setup[0] == 0 && Events->Setup[2] <= 127 && !Events->Setup[3] &&
        !Events->Setup[4] && !Events->Setup[5] && !Core->ControlRemaining)
      Core->SetupAddress = Events->Setup[2];
  }
  if (!Core->ControlRemaining) {
    Core->SetupNoDataIn = (Events->Setup[0] & 0x80U) != 0;
    Core->ControlPhase = MtkMusbFunctionControlNeedsStatusIn;
  } else if (Events->Setup[0] & 0x80U) {
    if (!Write16(Core, RegTxCsr, Csr0ServiceRx | Csr0SentStall)) return IoError(Core);
    Core->ControlPhase = MtkMusbFunctionControlDataIn;
  } else {
    Core->ControlPhase = MtkMusbFunctionControlOutUnarmed;
  }

  Events->SetupToken = Core->SetupToken;
  Events->Flags |= MtkMusbFunctionEventSetup;
  return MtkMusbFunctionOk;
}

static MTK_MUSB_FUNCTION_RESULT
ServiceControl(MTK_MUSB_FUNCTION *Core, bool Ep0Irq, MTK_MUSB_FUNCTION_EVENTS *Events)
{
  uint16_t Csr;
  if (!Write8(Core, RegIndex, 0) || !ReadCsr(Core, RegTxCsr, &Csr)) return IoError(Core);
  if (Csr & Csr0Aborted) {
    uint16_t Command = (Csr & Csr0SetupEnd) ? Csr0ServiceSetup : 0;
    if (!(Csr & Csr0SentStall)) Command |= Csr0SentStall;
    if (Core->ControlPhase != MtkMusbFunctionAwaitSetup) {
      Events->Flags |= MtkMusbFunctionEventControlAborted;
      Events->ControlToken = Core->SetupToken;
    }
    ClearControl(Core);
    if (!Write16(Core, RegTxCsr, Command) || !ReadCsr(Core, RegTxCsr, &Csr))
      return IoError(Core);
    if (Csr & Csr0Aborted) return MtkMusbFunctionOk;
  }
  if (Core->ControlInPending && !(Csr & Csr0TxReady)) {
    Core->ControlInPending = false;
    Events->Flags |= MtkMusbFunctionEventControlIn;
    Events->ControlToken = Core->SetupToken;
  }
  if (Core->ControlPhase == MtkMusbFunctionControlStatus) {
    Core->ControlStatusIrq |= Ep0Irq;
    /* DATAEND stays set across the automatic status ZLP. TXPKTRDY
     * falling is only completion of the IN data packet. */
    if (Core->ControlStatusIrq && !(Csr & (Csr0DataEnd | Csr0TxReady))) {
      if (Core->PendingAddress != MTK_MUSB_FUNCTION_NO_ADDRESS) {
        uint8_t Usb;
        if (!Read8(Core, RegIntrUsb, &Usb) || Usb == UINT8_MAX) return IoError(Core);
        if (Usb & (IntrReset | IntrDetach)) return MtkMusbFunctionOk;
        if (!Write8(Core, RegAddress, Core->PendingAddress)) return IoError(Core);
      }
      Events->Flags |= MtkMusbFunctionEventControlStatus;
      Events->ControlToken = Core->SetupToken;
      ClearControl(Core);
    }
  }
  if ((Csr & (Csr0RxReady | Csr0DataEnd | Csr0TxReady)) == Csr0RxReady &&
      Core->ControlPhase == MtkMusbFunctionAwaitSetup)
    return ReadSetup(Core, Events);
  if ((Csr & Csr0RxReady) && Core->ControlPhase == MtkMusbFunctionControlDataOut) {
    Events->Flags |= MtkMusbFunctionEventControlOutReady;
    Events->ControlToken = Core->SetupToken;
  }
  return MtkMusbFunctionOk;
}

static MTK_MUSB_FUNCTION_RESULT
BusReset(MTK_MUSB_FUNCTION *Core, MTK_MUSB_FUNCTION_EVENTS *Events)
{
  uint8_t Power;
  /* Hardware resets EP0. Leave its FIFO and TX IRQ available for a new
   * SETUP that raced the reset interrupt. All old software state is gone. */
  if (!Read8(Core, RegPower, &Power) || Power == UINT8_MAX ||
      !Write8(Core, RegAddress, 0) || !ResetBulk(Core, 0, false) ||
      !ResetInterruptIn(Core, 0, true) ||
      !Write8(Core, RegIntrUsbEnable, IntrBus) || Core->BusToken == UINT64_MAX)
    return IoError(Core);
  ClearControl(Core);
  Core->Suspended = false;
  Core->Speed = (Power & PowerHighSpeed) ? MtkMusbFunctionHighSpeed : MtkMusbFunctionFullSpeed;
  Events->BusToken = ++Core->BusToken;
  Events->Speed = Core->Speed;
  Events->Flags = MtkMusbFunctionEventReset;
  return MtkMusbFunctionOk;
}

static bool
TxPioMode(uint16_t Csr)
{
  return (Csr & (TxMode | TxForeign)) == TxMode;
}

static MTK_MUSB_FUNCTION_RESULT
ServiceIn(MTK_MUSB_FUNCTION *Core, uint8_t Ep, bool *Pending, uint32_t Event,
          MTK_MUSB_FUNCTION_EVENTS *Events)
{
  uint16_t Csr;
  if (!Write8(Core, RegIndex, Ep) || !ReadCsr(Core, RegTxCsr, &Csr)) return IoError(Core);
  if (!TxPioMode(Csr)) return MtkMusbFunctionProtocolError;
  if (Csr & TxSendStall) {
    if ((Csr & TxSentStall) &&
        !Write16(Core, RegTxCsr, TxMode | TxSendStall | (TxWzc & ~TxSentStall)))
      return IoError(Core);
    return MtkMusbFunctionOk;
  }
  if (Csr & TxIncomplete) return MtkMusbFunctionProtocolError;
  /* A handshake that raced clearing the halt (stock musb_g_tx). */
  if ((Csr & TxSentStall) &&
      !Write16(Core, RegTxCsr, TxMode | (TxWzc & ~TxSentStall))) return IoError(Core);
  if (!(Csr & (TxReady | TxNotEmpty))) {
    /* A host IN while unarmed NAKs. Retire only UNDERRUN, preserving
     * other WZC bits and leaving the toggle alone. */
    if ((Csr & TxUnderrun) &&
        !Write16(Core, RegTxCsr, TxMode | (TxWzc & ~TxUnderrun))) return IoError(Core);
    if (*Pending) {
      *Pending = false;
      Events->Flags |= Event;
    }
  }
  return MtkMusbFunctionOk;
}

static MTK_MUSB_FUNCTION_RESULT
ServiceBulkOut(MTK_MUSB_FUNCTION *Core, MTK_MUSB_FUNCTION_EVENTS *Events)
{
  uint16_t Csr;
  if (!Write8(Core, RegIndex, 1) || !ReadCsr(Core, RegRxCsr, &Csr)) return IoError(Core);
  if (Csr & RxForeign) return MtkMusbFunctionProtocolError;
  if (Csr & RxSendStall) {
    if ((Csr & RxSentStall) &&
        !Write16(Core, RegRxCsr, RxSendStall | (RxWzc & ~RxSentStall)))
      return IoError(Core);
    return MtkMusbFunctionOk;
  }
  if (Csr & (RxOverrun | RxDataError | RxIncomplete)) return MtkMusbFunctionProtocolError;
  if ((Csr & RxSentStall) && !Write16(Core, RegRxCsr, RxWzc & ~RxSentStall)) return IoError(Core);
  if (Csr & RxReady) Events->Flags |= MtkMusbFunctionEventBulkOutReady;
  return MtkMusbFunctionOk;
}

static MTK_MUSB_FUNCTION_RESULT
ServiceData(MTK_MUSB_FUNCTION *Core, MTK_MUSB_FUNCTION_EVENTS *Events)
{
  MTK_MUSB_FUNCTION_RESULT Result = MtkMusbFunctionOk, Next;
  if (Core->BulkPacket) {
    Result = ServiceIn(Core, 1, &Core->BulkInPending, MtkMusbFunctionEventBulkIn, Events);
    if (Result == MtkMusbFunctionIoError) return Result;
    Next = ServiceBulkOut(Core, Events);
    if (Next == MtkMusbFunctionIoError || Result == MtkMusbFunctionOk) Result = Next;
  }
  if (Result != MtkMusbFunctionIoError && Core->InterruptPacket) {
    Next = ServiceIn(Core, 2, &Core->InterruptInPending, MtkMusbFunctionEventInterruptIn, Events);
    if (Next == MtkMusbFunctionIoError || Result == MtkMusbFunctionOk) Result = Next;
  }
  return Result;
}

MTK_MUSB_FUNCTION_RESULT
MtkMusbFunctionService(MTK_MUSB_FUNCTION *Core, bool CableValid,
                       MTK_MUSB_FUNCTION_EVENTS *Events)
{
  uint8_t Usb, Latest, Devctl;
  uint16_t Tx, Rx, AckTx;
  MTK_MUSB_FUNCTION_RESULT Result;
  if (!Core || !Events) return MtkMusbFunctionInvalid;
  *Events = (MTK_MUSB_FUNCTION_EVENTS){ .BusToken = Core->BusToken, .Speed = Core->Speed };
  if (Core->Faulted) return MtkMusbFunctionIoError;
  if (!Core->Connected) return MtkMusbFunctionNotReady;

  if (!CableValid) goto Detach;
  if (!Read8(Core, RegIntrUsb, &Usb) || Usb == UINT8_MAX ||
      !Read8(Core, RegDevctl, &Devctl) || Devctl == UINT8_MAX) return IoError(Core);
  if ((Usb & IntrDetach) || !BDeviceWithVbus(Devctl)) goto Detach;
  if (!ReadCsr(Core, RegIntrTx, &Tx) || !ReadCsr(Core, RegIntrRx, &Rx) ||
      !Read8(Core, RegIntrUsb, &Latest) || Latest == UINT8_MAX) return IoError(Core);

  /* A reset/detach can latch while the endpoint words are sampled. */
  Usb = (Usb | Latest) & IntrBus;
  if (Usb & IntrDetach) goto Detach;
  Tx &= IntrEp0 | IntrBulk | IntrInterrupt;
  Rx &= IntrBulk;
  AckTx = (Usb & IntrReset) ? (Tx & ~IntrEp0) : Tx;
  if (!AckPending(Core, Usb, AckTx, Rx)) return IoError(Core);
  if (Usb & IntrReset) return BusReset(Core, Events);
  if (Core->Speed == MtkMusbFunctionSpeedUnknown) return MtkMusbFunctionOk;
  if ((Usb & IntrResume) && Core->Suspended) {
    Core->Suspended = false;
    Events->Flags |= MtkMusbFunctionEventResume;
  } else if ((Usb & IntrSuspend) && !(Usb & IntrResume) && !Core->Suspended) {
    Core->Suspended = true;
    Events->Flags |= MtkMusbFunctionEventSuspend;
  }
  if (Core->Suspended) return MtkMusbFunctionOk;

  Result = ServiceControl(Core, (Tx & IntrEp0) != 0, Events);
  if (Result == MtkMusbFunctionOk) Result = ServiceData(Core, Events);
  if (Result == MtkMusbFunctionIoError) Events->Flags = 0;
  return Result;

Detach:
  Result = MtkMusbFunctionDisconnect(Core);
  if (Result == MtkMusbFunctionOk) {
    Events->Flags = MtkMusbFunctionEventDetach;
    Events->Speed = MtkMusbFunctionSpeedUnknown;
  }
  return Result;
}

static MTK_MUSB_FUNCTION_RESULT
ControlAccess(MTK_MUSB_FUNCTION *Core, uint64_t Token, uint16_t *Csr)
{
  MTK_MUSB_FUNCTION_RESULT Result;
  if (!Core || !Token) return MtkMusbFunctionInvalid;
  if (Token != Core->SetupToken || Core->ControlPhase == MtkMusbFunctionAwaitSetup)
    return MtkMusbFunctionStale;
  Result = CheckTransfer(Core, false);
  if (Result != MtkMusbFunctionOk) return Result;
  if (!Write8(Core, RegIndex, 0) || !ReadCsr(Core, RegTxCsr, Csr)) return IoError(Core);
  return (*Csr & Csr0Aborted) ? MtkMusbFunctionBusy : MtkMusbFunctionOk;
}

MTK_MUSB_FUNCTION_RESULT
MtkMusbFunctionAcceptControlOut(MTK_MUSB_FUNCTION *Core, uint64_t Token)
{
  uint16_t Csr;
  MTK_MUSB_FUNCTION_RESULT Result = ControlAccess(Core, Token, &Csr);
  if (Result != MtkMusbFunctionOk) return Result;
  if (Core->ControlPhase != MtkMusbFunctionControlOutUnarmed) return MtkMusbFunctionInvalid;
  if (!(Csr & Csr0RxReady) || (Csr & Csr0DataEnd)) return MtkMusbFunctionBusy;
  if (!Write16(Core, RegTxCsr, Csr0ServiceRx | Csr0SentStall)) return IoError(Core);
  Core->ControlPhase = MtkMusbFunctionControlDataOut;
  return MtkMusbFunctionOk;
}

MTK_MUSB_FUNCTION_RESULT
MtkMusbFunctionReadControlOut(MTK_MUSB_FUNCTION *Core, uint64_t Token,
                              uint8_t *Data, uint16_t Capacity, uint16_t *Length)
{
  uint8_t Count;
  uint16_t Csr;
  MTK_MUSB_FUNCTION_RESULT Result;
  if (!Length || (Capacity && !Data)) return MtkMusbFunctionInvalid;
  *Length = 0;
  Result = ControlAccess(Core, Token, &Csr);
  if (Result != MtkMusbFunctionOk) return Result;
  if (Core->ControlPhase != MtkMusbFunctionControlDataOut) return MtkMusbFunctionInvalid;
  if (!(Csr & Csr0RxReady) || (Csr & Csr0DataEnd)) return MtkMusbFunctionBusy;
  if (!Read8(Core, RegRxCount, &Count)) return IoError(Core);
  if (Count > MTK_MUSB_FUNCTION_EP0_PACKET || Count > Core->ControlRemaining) {
    if (!Write16(Core, RegTxCsr, Csr0ServiceRx | Csr0SendStall | Csr0SentStall))
      return IoError(Core);
    ClearControl(Core);
    return MtkMusbFunctionProtocolError;
  }
  if (Capacity < Count) {
    *Length = Count;
    return MtkMusbFunctionBufferTooSmall;
  }
  if (!ReadFifo(Core, RegFifo0, Data, Count)) return IoError(Core);

  Core->ControlRemaining -= Count;
  if (!Core->ControlRemaining || Count < MTK_MUSB_FUNCTION_EP0_PACKET) {
    Core->ControlPhase = MtkMusbFunctionControlNeedsStatusIn;
  } else if (!Write16(Core, RegTxCsr, Csr0ServiceRx | Csr0SentStall)) {
    return IoError(Core);
  }
  *Length = Count;
  return MtkMusbFunctionOk;
}

MTK_MUSB_FUNCTION_RESULT
MtkMusbFunctionWriteControlIn(MTK_MUSB_FUNCTION *Core, uint64_t Token,
                              const uint8_t *Data, uint16_t Length, bool Last)
{
  uint16_t Csr;
  MTK_MUSB_FUNCTION_RESULT Result;
  if ((Length && !Data) || Length > MTK_MUSB_FUNCTION_EP0_PACKET)
    return MtkMusbFunctionInvalid;
  Result = ControlAccess(Core, Token, &Csr);
  if (Result != MtkMusbFunctionOk) return Result;
  if (Core->ControlPhase != MtkMusbFunctionControlDataIn || Length > Core->ControlRemaining ||
      (!Last && (Length < MTK_MUSB_FUNCTION_EP0_PACKET || Length == Core->ControlRemaining)) ||
      (Last && Length == MTK_MUSB_FUNCTION_EP0_PACKET && Length < Core->ControlRemaining))
    return MtkMusbFunctionInvalid;
  if (Core->ControlInPending || (Csr & (Csr0TxReady | Csr0RxReady | Csr0DataEnd)))
    return MtkMusbFunctionBusy;
  if (!WriteFifo(Core, RegFifo0, Data, Length) ||
      !Write16(Core, RegTxCsr, Csr0TxReady | Csr0SentStall | (Last ? Csr0DataEnd : 0)))
    return IoError(Core);

  Core->ControlRemaining -= Length;
  Core->ControlInPending = true;
  if (Last) Core->ControlPhase = MtkMusbFunctionControlStatus;
  return MtkMusbFunctionOk;
}

MTK_MUSB_FUNCTION_RESULT
MtkMusbFunctionArmStatusIn(MTK_MUSB_FUNCTION *Core, uint64_t Token, uint8_t Address)
{
  uint16_t Csr, Command;
  MTK_MUSB_FUNCTION_RESULT Result = ControlAccess(Core, Token, &Csr);
  if (Result != MtkMusbFunctionOk) return Result;
  if (Core->ControlPhase != MtkMusbFunctionControlNeedsStatusIn ||
      Address != Core->SetupAddress || Address == InvalidAddress) return MtkMusbFunctionInvalid;
  if (!(Csr & Csr0RxReady) || (Csr & (Csr0DataEnd | Csr0TxReady))) return MtkMusbFunctionBusy;
  Command = Csr0ServiceRx | Csr0DataEnd | Csr0SentStall;
  /* Matches stock ACKWAIT for a wLength=0 setup carrying the IN flag. */
  if (Core->SetupNoDataIn) Command |= Csr0TxReady;
  if (!Write16(Core, RegTxCsr, Command)) return IoError(Core);
  Core->PendingAddress = Address;
  Core->ControlPhase = MtkMusbFunctionControlStatus;
  return MtkMusbFunctionOk;
}

MTK_MUSB_FUNCTION_RESULT
MtkMusbFunctionStallControl(MTK_MUSB_FUNCTION *Core, uint64_t Token)
{
  uint16_t Csr, Command = Csr0SendStall | Csr0SentStall;
  MTK_MUSB_FUNCTION_RESULT Result = ControlAccess(Core, Token, &Csr);
  if (Result != MtkMusbFunctionOk) return Result;
  if (Core->ControlPhase == MtkMusbFunctionControlStatus || Core->ControlInPending ||
      (Csr & (Csr0TxReady | Csr0DataEnd))) return MtkMusbFunctionBusy;
  if (Csr & Csr0RxReady) Command |= Csr0ServiceRx;
  if (!Write16(Core, RegTxCsr, Command)) return IoError(Core);
  ClearControl(Core);
  return MtkMusbFunctionOk;
}

MTK_MUSB_FUNCTION_RESULT
MtkMusbFunctionConfigureBulk(MTK_MUSB_FUNCTION *Core, uint64_t Token, bool Enable)
{
  MTK_MUSB_FUNCTION_RESULT Result;
  uint16_t Packet = 0;
  if (!Core || !Token) return MtkMusbFunctionInvalid;
  if (Token != Core->BusToken) return MtkMusbFunctionStale;
  Result = CheckTransfer(Core, false);
  if (Result != MtkMusbFunctionOk) return Result;
  if (Enable) Packet = Core->Speed == MtkMusbFunctionHighSpeed ? BulkFifoBytes : 64;
  if (Packet == Core->BulkPacket) return MtkMusbFunctionOk;
  return ResetBulk(Core, Packet, true) ? MtkMusbFunctionOk : IoError(Core);
}

static MTK_MUSB_FUNCTION_RESULT
EndpointAccess(MTK_MUSB_FUNCTION *Core, uint64_t Token, uint8_t Address, bool Aborting, uint16_t *Csr)
{
  MTK_MUSB_FUNCTION_RESULT Result;
  uint16_t Packet;
  uint8_t Ep;
  bool In = (Address & 0x80U) != 0;
  if (!Core || !Token) return MtkMusbFunctionInvalid;
  switch (Address) {
  case MTK_MUSB_FUNCTION_BULK_IN:
  case MTK_MUSB_FUNCTION_BULK_OUT:
    Ep = 1;
    Packet = Core->BulkPacket;
    break;
  case MTK_MUSB_FUNCTION_INTERRUPT_IN:
    Ep = 2;
    Packet = Core->InterruptPacket;
    break;
  default:
    return MtkMusbFunctionInvalid;
  }
  if (Token != Core->BusToken) return MtkMusbFunctionStale;
  if (!Packet) return MtkMusbFunctionNotReady;
  Result = CheckTransfer(Core, Aborting);
  if (Result != MtkMusbFunctionOk) return Result;
  if (!Write8(Core, RegIndex, Ep) || !ReadCsr(Core, In ? RegTxCsr : RegRxCsr, Csr))
    return IoError(Core);
  if (In ? !TxPioMode(*Csr) : (*Csr & RxForeign) != 0) return MtkMusbFunctionProtocolError;
  return MtkMusbFunctionOk;
}

MTK_MUSB_FUNCTION_RESULT
MtkMusbFunctionAbortEndpoint(MTK_MUSB_FUNCTION *Core, uint64_t Token, uint8_t Address)
{
  uint16_t Csr, Enabled, Readback, Pending;
  bool In = (Address & 0x80U) != 0;
  uint16_t Irq = Address == MTK_MUSB_FUNCTION_INTERRUPT_IN ? IntrInterrupt : IntrBulk;
  uint32_t EnableReg = In ? RegIntrTxEnable : RegIntrRxEnable;
  uint32_t StatusReg = In ? RegIntrTx : RegIntrRx;
  uint32_t CsrReg = In ? RegTxCsr : RegRxCsr;
  uint16_t Occupied = In ? TxReady | TxNotEmpty : RxReady | RxFull;
  uint16_t Settings = In ? TxForeign | TxMode | TxSendStall : RxForeign | RxSendStall;
  MTK_MUSB_FUNCTION_RESULT Result = EndpointAccess(Core, Token, Address, true, &Csr);
  if (Result == MtkMusbFunctionProtocolError) {
    Result = CheckTransfer(Core, true);
    return Result == MtkMusbFunctionOk ? IoError(Core) : Result;
  }
  if (Result != MtkMusbFunctionOk) return Result;

  uint16_t Saved = Csr & Settings;
  uint16_t Flush = Saved | (In ? TxFlush | TxWzc : RxFlush | RxWzc);
  if (!ReadCsr(Core, EnableReg, &Enabled)) return IoError(Core);
  uint16_t Masked = Enabled & (uint16_t)~Irq;
  if (Enabled != Masked &&
      (!Write16(Core, EnableReg, Masked) || !ReadCsr(Core, EnableReg, &Readback) ||
       Readback != Masked)) return IoError(Core);

  /* Stock peripheral FIFO flush uses two pulses and clears TXPKTRDY in
   * the command. Neither direction writes CLRDATATOG. A second pass covers
   * an OUT packet arriving during the first flush or interrupt acknowledge. */
  for (unsigned Attempt = 0; Attempt < 2; ++Attempt) {
    if (!ReadCsr(Core, CsrReg, &Csr)) return IoError(Core);
    Result = CheckTransfer(Core, true);
    if (Result != MtkMusbFunctionOk) break;
    if ((Csr & Settings) != Saved) return IoError(Core);
    if ((Csr & Occupied) &&
        (!Write16(Core, CsrReg, Flush) || !Write16(Core, CsrReg, Flush))) return IoError(Core);
    if (!ReadCsr(Core, StatusReg, &Pending) ||
        ((Pending & Irq) && !Write16(Core, StatusReg, Pending & Irq)) ||
        !ReadCsr(Core, CsrReg, &Csr)) return IoError(Core);
    Result = CheckTransfer(Core, true);
    if (Result != MtkMusbFunctionOk) break;
    if ((Csr & Settings) != Saved) return IoError(Core);
    if (!(Csr & Occupied)) break;
  }
  if (Result == MtkMusbFunctionIoError || (Result == MtkMusbFunctionOk && (Csr & Occupied)))
    return IoError(Core);
  if (Enabled != Masked &&
      (!Write16(Core, EnableReg, Enabled) || !ReadCsr(Core, EnableReg, &Readback) ||
       Readback != Enabled)) return IoError(Core);

  /* Service observes CSR readiness for the currently armed packet. An IRQ
   * latched after the acknowledge cannot complete an unarmed transfer. */
  if (Result == MtkMusbFunctionOk) {
    if (Address == MTK_MUSB_FUNCTION_BULK_IN) Core->BulkInPending = false;
    if (Address == MTK_MUSB_FUNCTION_INTERRUPT_IN) Core->InterruptInPending = false;
  }
  return Result;
}

static MTK_MUSB_FUNCTION_RESULT
WriteInPacket(MTK_MUSB_FUNCTION *Core, uint64_t Token, uint8_t Address,
              const uint8_t *Data, uint16_t Length)
{
  uint16_t Csr, MaxPacket;
  bool *Pending, Interrupt = Address == MTK_MUSB_FUNCTION_INTERRUPT_IN;
  MTK_MUSB_FUNCTION_RESULT Result;
  if (Length && !Data) return MtkMusbFunctionInvalid;
  Result = EndpointAccess(Core, Token, Address, false, &Csr);
  if (Result != MtkMusbFunctionOk) return Result;
  MaxPacket = Interrupt ? Core->InterruptPacket : Core->BulkPacket;
  Pending = Interrupt ? &Core->InterruptInPending : &Core->BulkInPending;
  if (Length > MaxPacket) return MtkMusbFunctionInvalid;
  if (Csr & TxSendStall) return MtkMusbFunctionHalted;
  if (Csr & TxIncomplete) return MtkMusbFunctionProtocolError;
  if (*Pending || (Csr & (TxReady | TxNotEmpty | TxSentStall))) return MtkMusbFunctionBusy;
  if (!WriteFifo(Core, Interrupt ? RegFifo2 : RegFifo1, Data, Length) ||
      !Write16(Core, RegTxCsr, TxMode | TxReady | (TxWzc & ~TxUnderrun))) return IoError(Core);
  *Pending = true;
  return MtkMusbFunctionOk;
}

MTK_MUSB_FUNCTION_RESULT
MtkMusbFunctionWriteBulkIn(MTK_MUSB_FUNCTION *Core, uint64_t Token,
                           const uint8_t *Data, uint16_t Length)
{
  return WriteInPacket(Core, Token, MTK_MUSB_FUNCTION_BULK_IN, Data, Length);
}

MTK_MUSB_FUNCTION_RESULT
MtkMusbFunctionReadBulkOut(MTK_MUSB_FUNCTION *Core, uint64_t Token,
                           uint8_t *Data, uint16_t Capacity, uint16_t *Length)
{
  uint16_t Csr, Count;
  MTK_MUSB_FUNCTION_RESULT Result;
  if (!Length || (Capacity && !Data)) return MtkMusbFunctionInvalid;
  *Length = 0;
  Result = EndpointAccess(Core, Token, MTK_MUSB_FUNCTION_BULK_OUT, false, &Csr);
  if (Result != MtkMusbFunctionOk) return Result;
  if (Csr & RxSendStall) return MtkMusbFunctionHalted;
  if (Csr & (RxOverrun | RxDataError | RxIncomplete)) return MtkMusbFunctionProtocolError;
  if (!(Csr & RxReady) || (Csr & RxSentStall)) return MtkMusbFunctionBusy;
  if (!ReadCsr(Core, RegRxCount, &Count)) return IoError(Core);
  if (Count > Core->BulkPacket) return MtkMusbFunctionProtocolError;
  if (Capacity < Count) {
    *Length = Count;
    return MtkMusbFunctionBufferTooSmall;
  }
  if (!ReadFifo(Core, RegFifo1, Data, Count) ||
      !Write16(Core, RegRxCsr, RxWzc & ~RxReady)) return IoError(Core);
  *Length = Count;
  return MtkMusbFunctionOk;
}

MTK_MUSB_FUNCTION_RESULT
MtkMusbFunctionConfigureInterruptIn(MTK_MUSB_FUNCTION *Core, uint64_t Token,
                                    uint16_t MaxPacket)
{
  MTK_MUSB_FUNCTION_RESULT Result;
  /* This fixed FIFO permits one transaction of at most 64 bytes at FS and
   * HS. A wMaxPacketSize with any multiplier or reserved bits also exceeds
   * this limit. Zero is the explicit disable operation. */
  if (!Core || !Token || MaxPacket > MTK_MUSB_FUNCTION_INTERRUPT_MAX_PACKET)
    return MtkMusbFunctionInvalid;
  if (Token != Core->BusToken) return MtkMusbFunctionStale;
  Result = CheckTransfer(Core, false);
  if (Result != MtkMusbFunctionOk) return Result;
  if (MaxPacket == Core->InterruptPacket) return MtkMusbFunctionOk;
  if (Core->InterruptPacket && MaxPacket) return MtkMusbFunctionBusy;
  return ResetInterruptIn(Core, MaxPacket, true) ? MtkMusbFunctionOk : IoError(Core);
}

MTK_MUSB_FUNCTION_RESULT
MtkMusbFunctionWriteInterruptIn(MTK_MUSB_FUNCTION *Core, uint64_t Token,
                                const uint8_t *Data, uint16_t Length)
{
  return WriteInPacket(Core, Token, MTK_MUSB_FUNCTION_INTERRUPT_IN, Data, Length);
}

MTK_MUSB_FUNCTION_RESULT
MtkMusbFunctionGetHalt(MTK_MUSB_FUNCTION *Core, uint64_t Token, uint8_t Address, bool *Halted)
{
  uint16_t Csr;
  MTK_MUSB_FUNCTION_RESULT Result;
  if (!Halted) return MtkMusbFunctionInvalid;
  Result = EndpointAccess(Core, Token, Address, false, &Csr);
  if (Result != MtkMusbFunctionOk) return Result;
  *Halted = (Csr & ((Address & 0x80U) ? TxSendStall : RxSendStall)) != 0;
  return MtkMusbFunctionOk;
}

MTK_MUSB_FUNCTION_RESULT
MtkMusbFunctionSetHalt(MTK_MUSB_FUNCTION *Core, uint64_t Token, uint8_t Address, bool Halted)
{
  uint16_t Csr, Command, Stall, Offset;
  bool In = (Address & 0x80U) != 0, WasHalted;
  MTK_MUSB_FUNCTION_RESULT Result = EndpointAccess(Core, Token, Address, false, &Csr);
  if (Result != MtkMusbFunctionOk) return Result;

  Stall = In ? TxSendStall : RxSendStall;
  WasHalted = (Csr & Stall) != 0;
  if (Halted && WasHalted) return MtkMusbFunctionOk;
  if (In) {
    bool Pending = Address == MTK_MUSB_FUNCTION_INTERRUPT_IN ?
                   Core->InterruptInPending : Core->BulkInPending;
    if (Halted && (Pending || (Csr & (TxReady | TxNotEmpty)))) return MtkMusbFunctionBusy;
    Offset = RegTxCsr;
    Command = TxMode | (Halted ? TxSendStall | TxWzc :
                                  TxClearToggle | (TxWzc & ~TxSentStall));
  } else {
    /* A packet that raced SENDSTALL can remain buffered while halted.
     * Discard it on clear; a live, unhalted packet belongs to its reader. */
    if (Halted && (Csr & (RxReady | RxFull))) return MtkMusbFunctionBusy;
    Offset = RegRxCsr;
    Command = Halted ? RxSendStall | RxWzc :
                       RxClearToggle | (WasHalted ? RxFlush : 0) | (RxWzc & ~RxSentStall);
  }

  /* A host clears a halt that is not set to restart at DATA0, with packets
   * still loaded: stock service_zero_data_request always grants it.
   * SENDSTALL is persistent; SENTSTALL is WZC. Only clear resets DATA0.
   * Pulse the command once and verify the persistent bit independently. */
  if (!Write16(Core, Offset, Command) || !ReadCsr(Core, Offset, &Csr) ||
      ((Csr & Stall) != 0) != Halted) return IoError(Core);
  return MtkMusbFunctionOk;
}
