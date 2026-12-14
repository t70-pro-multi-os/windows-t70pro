/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Host test of the USB-C source state machine with the firmware HUSB311 and
 * SC8989x cores against a board model: HUSB311 registers whose CC and VBUS
 * follow the partner, SC8989x registers and the GPIO48/86 output latches.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "TypecSource.h"

static unsigned Checks;

#define CHECK(Expression) do { \
  ++Checks; \
  if (!(Expression)) { \
    fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #Expression); \
    abort(); \
  } \
} while (0)

enum { PartnerNone, PartnerSink1, PartnerSink2, PartnerCharger1,
       /* Alternate mode adapters: Rd on one pin, Ra on the other. */
       PartnerAma1, PartnerAma2,
       PartnerCable1, PartnerAudio, PartnerDebug, PartnerCable2 };
enum { DevTcpc, DevCharger, DevPin48, DevPin86 };

typedef struct {
  uint8_t Tcpc[256];
  uint8_t Sc[256];
  uint8_t Pin48, Pin86, Mode48, Mode86;
  uint8_t VbusOn, BoostFault;
  unsigned Partner;
  uint32_t NowMs, VbusOffAt, DischargeMs;
  unsigned FailTcpc, FailCharger, FailPin, FailPins;
  unsigned FailRx, WrongRx;
  unsigned ChargerWrites, PinWrites, TcpcWrites;
  unsigned LastDevice;
  uint8_t LastRegister, LastValue;
  /* TCPC start-up model: Parked reads POWER_STATUS as initializing without
   * VBUS detection until BMC_CTRL runs and COMMAND enables VBUS detection.
   * Sticky bits latch again right after a clear; LatchOnRd latches vendor
   * alert bits whenever Rp is taken away, LatchOnRp whenever it is put on,
   * each after a CC debounce. */
  uint8_t Parked, StickyFault, StickyVendor, LatchOnRd, LatchOnRp, PendingVendor;
  uint32_t PendingAt;
  unsigned RoleWrites, PowerUpWrites, EventClears;
  uint32_t Marks[64];
  unsigned MarkCount;
  /* VCONN: the pin it is applied to (0 none), the write sequence numbers at
   * which it and the boost last came on and went off, VBUS at those moments,
   * and an adapter that overloads it. A VCONN
   * pin reads SRC.Open unless VconnPinReadsRa. ReservedCc reports a reserved
   * CC state on CC2 while Rp is on both pins. */
  unsigned VconnPin, VconnOns, VconnOffs, VconnWithVbus, VbusWithoutVconn;
  uint32_t VconnOnAt, VconnOffAt, BoostOnAt, BoostOffAt;
  uint8_t VconnOverload, VconnPinReadsRa, ReservedCc;
  uint32_t Seq;
  /* VBUS a charge-through accessory supplies itself. */
  uint8_t ExternalVbus;
  /* PD partner: a sink speaking revision PdRev (1 = 2.0, 2 = 3.0; 0 none)
   * that requests 5 V 500 mA. Muted, it stops answering. Its messages wait
   * in PdQueue until their time; frame 5 is a Hard Reset. */
  uint8_t PdRev, PdMute, PdNextId;
  uint8_t PdTx[32];
  struct { uint32_t At; uint8_t Frame, Count; uint16_t Header; uint32_t Objects[7]; } PdQueue[8];
  unsigned PdQueued, PdTransmits, PdCaps, PdAccepts, PdPsRdys, PdHardResets, PdCableTries;
  unsigned PdVdms, PdSoftResets;
  uint32_t PdRdo;
} BOARD;

static BOARD Board;
static USB_TC Tc;
static USB_TC_SUPPLY Owner;
/* Setup gives the machine the PD transmit path and clock. */
static int PdIo;

static void PdDeliver(void);
static void PdTransmit(uint8_t Value);

static unsigned
Field(unsigned Pin)
{
  return (Pin == 1U ? Board.Tcpc[0x1a] : (unsigned)Board.Tcpc[0x1a] >> 2) & 3U;
}

/* The partner's termination on a CC pin: 0 open, 1 Ra, 2 Rd. */
static unsigned
Termination(unsigned Pin)
{
  switch (Board.Partner) {
    case PartnerSink1: return Pin == 1U ? 2U : 0U;
    case PartnerSink2: return Pin == 2U ? 2U : 0U;
    case PartnerAma1: return Pin == 1U ? 2U : 1U;
    case PartnerAma2: return Pin == 2U ? 2U : 1U;
    case PartnerCable1: return Pin == 1U ? 1U : 0U;
    case PartnerCable2: return Pin == 2U ? 1U : 0U;
    case PartnerAudio: return 1U;
    case PartnerDebug: return 2U;
    default: return 0U;
  }
}

static int
IsAma(void)
{
  return Board.Partner == PartnerAma1 || Board.Partner == PartnerAma2;
}

static int
Vbus(void)
{
  /* The boost needs OTG_CONFIG and the OTG pin; a charger needs our Rd. */
  int On = ((Board.Sc[3] & 0x20U) && Board.Pin86 && !Board.BoostFault) ||
           (Board.Partner == PartnerCharger1 && Field(1) == 2U) || Board.ExternalVbus;
  if (On) {
    Board.VbusOn = 1U;
  } else if (Board.VbusOn) {
    Board.VbusOn = 0U;
    Board.VbusOffAt = Board.NowMs;
  }
  return On;
}

static uint8_t
TcpcRead(uint8_t Register)
{
  int On = Vbus();

  if (Register == 0x1dU) {
    unsigned Cc1 = Field(1), Cc2 = Field(2), Pin, State[3] = {0U, 0U, 0U};
    /* Rd/Rd sets ConnectResult and reports what a charger presents. */
    if (Cc1 == 2U && Cc2 == 2U) {
      return (uint8_t)(0x10U | (Board.Partner == PartnerCharger1 ? 1U : 0U));
    }
    /* A pin with Rp reports the partner's termination; the VCONN pin
     * (role open) reads open, or Ra on a chip that still senses it. */
    for (Pin = 1U; Pin <= 2U; ++Pin) {
      if (Field(Pin) == 1U) {
        State[Pin] = Termination(Pin);
      } else if ((Field(Pin) == 3U) && (Board.VconnPin == Pin) && Board.VconnPinReadsRa) {
        State[Pin] = Termination(Pin) == 1U ? 1U : 0U;
      }
    }
    if (Board.ReservedCc && Cc1 == 1U && Cc2 == 1U) State[2] = 3U;
    return (uint8_t)(State[1] | (State[2] << 2));
  }
  if (Register == 0x1eU) {
    return Board.Parked ? 0x40U : (uint8_t)(0x08U | (On ? 0x04U : 0U));
  }
  if (Register == 0x1fU) return (uint8_t)(Board.Tcpc[0x1f] | Board.StickyFault);
  if (Register == 0x10U) PdDeliver();
  if (Register == 0x98U) {
    if (Board.PendingVendor && (int32_t)(Board.NowMs - Board.PendingAt) >= 0) {
      Board.Tcpc[0x98] |= Board.PendingVendor;
      Board.PendingVendor = 0U;
    }
    return (uint8_t)(Board.Tcpc[0x98] | Board.StickyVendor);
  }
  if (Register == 0x97U) {
    return (uint8_t)((!On && Board.NowMs - Board.VbusOffAt >= Board.DischargeMs) ? 0x02U : 0U);
  }
  return Board.Tcpc[Register];
}

static void
Log(unsigned Device, uint8_t Register, uint8_t Value)
{
  Board.LastDevice = Device;
  Board.LastRegister = Register;
  Board.LastValue = Value;
}

static int
IoReadTcpc(void *Context, uint8_t Register, uint8_t Length, uint8_t *Bytes)
{
  unsigned Index;

  CHECK(Context == &Board && Length >= 1U && Register + Length <= 256U);
  /* Only the PD receive buffer is read in longer blocks. */
  CHECK(Length <= 6U || (PdIo && (Register == 0x30U || Register == 0x34U) && Length <= 28U));
  if (Board.FailTcpc) { Board.FailTcpc--; return 1; }
  if (Register == 0x2fU && Length == 1U) {
    if (Board.FailRx) { Board.FailRx--; return 1; }
    if (Board.WrongRx) { Board.WrongRx--; Bytes[0] = 7U; return 0; }
  }
  for (Index = 0; Index < Length; ++Index) Bytes[Index] = TcpcRead((uint8_t)(Register + Index));
  return 0;
}

static int
IoWriteTcpc(void *Context, uint8_t Register, uint8_t Value)
{
  CHECK(Context == &Board);
  if (Board.FailTcpc) { Board.FailTcpc--; return 1; }
  switch (Register) {
    case 0x1aU:
    case 0x2eU:
    case 0x2fU:
      /* The role, header and RX detection. */
      if (Register == 0x1aU && (Board.Tcpc[0x1a] == 0x05U) != (Value == 0x05U)) {
        Board.PendingVendor |= Value == 0x05U ? Board.LatchOnRp : Board.LatchOnRd;
        Board.PendingAt = Board.NowMs + 10U;
      }
      Board.Tcpc[Register] = Value;
      Board.RoleWrites++;
      break;
    case 0x10U:
    case 0x11U:
    case 0x1fU:
    case 0x98U:
      /* Write one to clear: never zero, never more than what is latched. */
      CHECK(Value != 0U);
      CHECK((Value & (uint8_t)~TcpcRead(Register)) == 0U);
      Board.Tcpc[Register] &= (uint8_t)~Value;
      Board.EventClears++;
      break;
    case 0x19U:
      /* BIST off, or the plug orientation for VCONN. */
      CHECK((Value & 0x02U) == 0U && (Value & 0xfcU) == (Board.Tcpc[0x19] & 0xfcU));
      if ((Value ^ Board.Tcpc[0x19]) & 0x01U) CHECK(!(Board.Tcpc[0x1c] & 0x01U));
      if (!((Value ^ Board.Tcpc[0x19]) & 0x01U)) Board.PowerUpWrites++;
      Board.Tcpc[Register] = Value;
      break;
    case 0x1cU:
      CHECK((Value & 0xfeU) == (Board.Tcpc[0x1c] & 0xfeU));
      if ((Value & 0x01U) && !(Board.Tcpc[0x1c] & 0x01U)) {
        /* VCONN goes to the open pin the orientation names, before VBUS. */
        Board.VconnPin = (Board.Tcpc[0x19] & 0x01U) ? 1U : 2U;
        CHECK(Field(Board.VconnPin) == 3U && Field(3U - Board.VconnPin) == 1U);
        CHECK(IsAma() && Termination(Board.VconnPin) == 1U);
        if (Vbus()) Board.VconnWithVbus++;
        Board.VconnOns++;
        Board.VconnOnAt = ++Board.Seq;
        if (Board.VconnOverload) Board.Tcpc[0x1f] |= 0x02U;
      } else if (!(Value & 0x01U) && (Board.Tcpc[0x1c] & 0x01U)) {
        Board.VconnPin = 0U;
        Board.VconnOffs++;
        Board.VconnOffAt = ++Board.Seq;
      } else {
        Board.PowerUpWrites++;
      }
      Board.Tcpc[Register] = Value;
      break;
    case 0x23U:
      CHECK(Value == 0x33U);
      if (Board.Tcpc[0x90] == 0x07U) Board.Parked = 0U;
      Board.PowerUpWrites++;
      break;
    case 0x90U: CHECK(Value == 0x07U); Board.Tcpc[Register] = Value; Board.PowerUpWrites++; break;
    case 0x95U: CHECK(Value == 0x01U); Board.Tcpc[Register] = Value; Board.PowerUpWrites++; break;
    case 0x9bU:
      /* The run value; auto idle off only while VCONN is on (stock set_vconn). */
      CHECK(Value == 0x38U || (Value == 0x30U && (Board.Tcpc[0x1c] & 0x01U)));
      if (Value == 0x38U && Board.Tcpc[0x9b] != 0x30U) Board.PowerUpWrites++;
      Board.Tcpc[Register] = Value;
      break;
    case 0xa1U: CHECK(Value == 0x0fU); Board.Tcpc[Register] = Value; Board.PowerUpWrites++; break;
    case 0x50U: CHECK(PdIo); PdTransmit(Value); break;
    default:
      CHECK(!"TCPC register outside the source and start-up sets");
  }
  Board.TcpcWrites++;
  Log(DevTcpc, Register, Value);
  (void)Vbus();
  return 0;
}

static int
IoReadCharger(void *Context, uint8_t Register, uint8_t *Value)
{
  CHECK(Context == &Board);
  if (Board.FailCharger) { Board.FailCharger--; return 1; }
  *Value = Board.Sc[Register];
  return 0;
}

static int
IoWriteCharger(void *Context, uint8_t Register, uint8_t Value)
{
  CHECK(Context == &Board);
  CHECK(Register == 0x00U || Register == 0x03U || Register == 0x0aU);
  if (Board.FailCharger) { Board.FailCharger--; return 1; }
  if (Register == 0x03U && (Value & 0x20U) && !(Board.Sc[3] & 0x20U)) {
    Board.BoostOnAt = ++Board.Seq;
    if (IsAma() && !(Board.Tcpc[0x1c] & 0x01U)) Board.VbusWithoutVconn++;
  } else if (Register == 0x03U && !(Value & 0x20U) && (Board.Sc[3] & 0x20U)) {
    Board.BoostOffAt = ++Board.Seq;
  }
  Board.Sc[Register] = Value;
  Board.ChargerWrites++;
  Log(DevCharger, Register, Value);
  (void)Vbus();
  return 0;
}

static uint32_t
PinByte(uint8_t Level, uint8_t Mode)
{
  return ((uint32_t)Mode << 4) | (1U << 1) | ((uint32_t)Level << 2) | Level;
}

static int
IoReadPins(void *Context, uint32_t *Sample)
{
  CHECK(Context == &Board);
  if (Board.FailPins) { Board.FailPins--; return 1; }
  *Sample = USB_TC_PIN_SAMPLE | (PinByte(Board.Pin86, Board.Mode86) << 8) |
            PinByte(Board.Pin48, Board.Mode48);
  return 0;
}

static int
IoWritePin(void *Context, uint8_t Pin, uint8_t Value)
{
  CHECK(Context == &Board && (Pin == 48U || Pin == 86U) && Value <= 1U);
  if (Board.FailPin) { Board.FailPin--; return 1; }
  if (Pin == 48U) Board.Pin48 = Value;
  else Board.Pin86 = Value;
  Board.PinWrites++;
  Log(Pin == 48U ? DevPin48 : DevPin86, 0, Value);
  (void)Vbus();
  return 0;
}

static int
IoDelay(void *Context, uint32_t Milliseconds)
{
  CHECK(Context == &Board && Milliseconds <= 5000U);
  Board.NowMs += Milliseconds;
  return 0;
}

static void
IoMark(void *Context, uint32_t Mark)
{
  CHECK(Context == &Board && Mark > UsbTcMarkNone && Mark <= UsbTcMarkAccessory);
  /* Only changes are reported. */
  CHECK(!Board.MarkCount || Board.Marks[(Board.MarkCount - 1U) % 64U] != Mark);
  Board.Marks[Board.MarkCount++ % 64U] = Mark;
}

/* The PD partner model. */
static int
PdAttached(void)
{
  return Board.PdRev && !Board.PdMute &&
         (Board.Partner == PartnerSink1 || Board.Partner == PartnerSink2 || IsAma());
}

static void
PdQueue(uint32_t Delay, uint8_t Frame, uint8_t Type, uint8_t Count, const uint32_t *Objects)
{
  unsigned I;

  CHECK(Board.PdQueued < 8U);
  I = Board.PdQueued++;
  memset(&Board.PdQueue[I], 0, sizeof(Board.PdQueue[I]));
  Board.PdQueue[I].At = Board.NowMs + Delay;
  Board.PdQueue[I].Frame = Frame;
  Board.PdQueue[I].Count = Count;
  /* A sink and UFP, its own revision, its next MessageID. */
  Board.PdQueue[I].Header = (uint16_t)(Type | ((uint16_t)Board.PdRev << 6) |
                                       ((uint16_t)(Board.PdNextId++ & 7U) << 9) |
                                       ((uint16_t)Count << 12));
  if (Count) memcpy(Board.PdQueue[I].Objects, Objects, 4U * Count);
}

/* A due message lands in the receive buffer once the last one is taken. */
static void
PdDeliver(void)
{
  unsigned I, J;

  for (I = 0U; I < Board.PdQueued; ++I) {
    if ((int32_t)(Board.NowMs - Board.PdQueue[I].At) < 0) continue;
    if (Board.PdQueue[I].Frame == 5U) {
      Board.Tcpc[0x10] |= 0x08U;
      Board.Tcpc[0x2f] = 0U;  /* the TCPC clears RECEIVE_DETECT */
    } else if (!(Board.Tcpc[0x10] & 0x04U) && Board.Tcpc[0x2f]) {
      Board.Tcpc[0x30] = (uint8_t)(3U + 4U * Board.PdQueue[I].Count);
      Board.Tcpc[0x31] = 0U;
      Board.Tcpc[0x32] = (uint8_t)Board.PdQueue[I].Header;
      Board.Tcpc[0x33] = (uint8_t)(Board.PdQueue[I].Header >> 8);
      for (J = 0U; J < 4U * Board.PdQueue[I].Count; ++J) {
        Board.Tcpc[0x34 + J] = (uint8_t)(Board.PdQueue[I].Objects[J / 4U] >> (8U * (J % 4U)));
      }
      Board.Tcpc[0x10] |= 0x04U;
    } else {
      continue;
    }
    memmove(&Board.PdQueue[I], &Board.PdQueue[I + 1U], (Board.PdQueued - I - 1U) * sizeof(Board.PdQueue[0]));
    Board.PdQueued--;
    return;
  }
}

static void
PdTransmit(uint8_t Value)
{
  uint8_t Type = (uint8_t)(Value & 7U), Message, Count;
  uint16_t Header = (uint16_t)(Board.PdTx[1] | (Board.PdTx[2] << 8));
  uint32_t Rdo = 0x1300C832U;

  Board.PdTransmits++;
  if (Type == 5U) {
    /* Both sides start over; the TCPC clears RECEIVE_DETECT. */
    Board.PdHardResets++;
    Board.PdQueued = 0U;
    Board.PdNextId = 0U;
    Board.Tcpc[0x2f] = 0U;
    Board.Tcpc[0x10] |= 0x40U;
    return;
  }
  CHECK(Type <= 2U && Board.PdTx[0] >= 2U);
  if (Type != 0U) {
    /* No cable plug answers SOP'. */
    Board.PdCableTries++;
    Board.Tcpc[0x10] |= 0x10U;
    return;
  }
  /* The port is a DFP source. */
  CHECK((Header & 0x0120U) == 0x0120U);
  if (!PdAttached()) {
    Board.Tcpc[0x10] |= 0x10U;
    return;
  }
  Board.Tcpc[0x10] |= 0x40U;
  Message = (uint8_t)(Header & 0x1fU);
  Count = (uint8_t)((Header >> 12) & 7U);
  if (Header & 0x8000U) return;
  if (!Count) {
    if (Message == 3U) Board.PdAccepts++;
    if (Message == 6U) Board.PdPsRdys++;
    if (Message == 13U) {
      Board.PdSoftResets++;
      Board.PdNextId = 0U;
      PdQueue(3U, 0U, 3U, 0U, 0);
    }
    return;
  }
  if (Message == 1U) {
    Board.PdCaps++;
    PdQueue(5U, 0U, 2U, 1U, &Rdo);
  } else if (Message == 2U) {
    CHECK(!"the port requests as a source");
  } else if (Message == 15U) {
    Board.PdVdms++;
  }
}

static int
IoWriteTcpcBlock(void *Context, uint8_t Register, uint8_t Length, const uint8_t *Bytes)
{
  unsigned I;

  CHECK(Context == &Board && PdIo);
  if (Board.FailTcpc) { Board.FailTcpc--; return 1; }
  if (Register == 0x51U) {
    CHECK(Length == Bytes[0] + 1U && Length <= 31U);
    memcpy(Board.PdTx, Bytes, Length);
  } else {
    /* The PD alert bits, write one to clear. */
    CHECK(Register == 0x10U && Length == 2U);
    CHECK((((uint16_t)Bytes[0] | ((uint16_t)Bytes[1] << 8)) & (uint16_t)~0x047CU) == 0U);
    for (I = 0U; I < 2U; ++I) {
      CHECK((Bytes[I] & (uint8_t)~Board.Tcpc[0x10 + I]) == 0U);
      Board.Tcpc[0x10 + I] &= (uint8_t)~Bytes[I];
    }
  }
  Board.TcpcWrites++;
  return 0;
}

static uint32_t
IoNowMs(void *Context)
{
  CHECK(Context == &Board);
  return Board.NowMs;
}

/* Mock the charger owner separately from the legacy register and GPIO
 * callbacks. Type-C can ask for VBUS but cannot touch those callbacks. */
static int
OwnerSet(void *Context, int Enable)
{
  USB_TC *Port = &Tc;
  MTK_CHARGER_TCPC_EVIDENCE Evidence;

  CHECK(Context == &Board && Port->Supply == &Owner);
  if (Enable) {
    if (UsbTcEvidence(Port, &Evidence) ||
        UsbTcConfirm(Port, Evidence.CcStatus, Evidence.RoleControl)) return 1;
    Board.BoostOnAt = ++Board.Seq;
    if (IsAma() && !(Board.Tcpc[0x1c] & 1U)) Board.VbusWithoutVconn++;
    Board.Sc[3] = (uint8_t)((Board.Sc[3] & ~0x10U) | 0x20U);
    Board.Sc[0xa] = 0xc3U;
  } else if (Owner.Sample.State != MtkChargerVbusOff) {
    Board.BoostOffAt = ++Board.Seq;
    Board.Sc[3] = (uint8_t)((Board.Sc[3] & ~0x20U) | 0x10U);
    Board.Sc[0xa] = 0x73U;
  }
  Board.Pin48 = Board.Pin86 = (uint8_t)Enable;
  Owner.Sample.State = Enable ? MtkChargerVbusOn : MtkChargerVbusOff;
  Owner.Sample.ScReg03 = Board.Sc[3];
  Owner.Sample.ScReg0A = Board.Sc[0xa];
  Owner.Sample.Gpio48 = Owner.Sample.Gpio86 = (uint8_t)PinByte(Board.Pin86, 0U);
  (void)Vbus();
  return 0;
}

static void
Setup(void)
{
  USB_TC_IO Io = {&Board, IoReadTcpc, IoWriteTcpc, IoReadCharger, IoWriteCharger,
                  IoReadPins, IoWritePin, IoDelay, IoMark, 0, 0};

  if (PdIo) {
    Io.WriteTcpcBlock = IoWriteTcpcBlock;
    Io.NowMs = IoNowMs;
  }
  memset(&Board, 0, sizeof(Board));
  Board.Tcpc[0] = 0x99U; Board.Tcpc[1] = 0x2eU; Board.Tcpc[2] = 0x11U; Board.Tcpc[3] = 0x03U;
  Board.Tcpc[0x1a] = 0x0aU;  /* Rd on both CC pins, as the firmware leaves it */
  Board.Tcpc[0x2e] = 0x06U;
  Board.Tcpc[0x2f] = 0x07U;
  /* The start-up values the firmware power-up leaves. */
  Board.Tcpc[0x90] = 0x07U; Board.Tcpc[0x95] = 0x01U; Board.Tcpc[0x9b] = 0x38U; Board.Tcpc[0xa1] = 0x0fU;
  Board.Sc[0x00] = 0x25U; Board.Sc[0x03] = 0x1aU; Board.Sc[0x0a] = 0x73U; Board.Sc[0x14] = 0x10U;
  Board.NowMs = 1000U;
  Board.DischargeMs = 40U;
  memset(&Tc, 0x5a, sizeof(Tc));
  CHECK(UsbTcInitialize(&Tc, &Io) == 0);
  if (PdIo) {
    Owner = (USB_TC_SUPPLY){0};
    Owner.Set = OwnerSet;
    Owner.Sample.Size = sizeof(Owner.Sample);
    Owner.Sample.ScReg03 = Board.Sc[3];
    Owner.Sample.ScReg0A = Board.Sc[0xa];
    Owner.Sample.Gpio48 = Owner.Sample.Gpio86 = (uint8_t)PinByte(0U, 0U);
    Tc.Supply = &Owner;
  }
  CHECK(Tc.State == UsbTcStopped && Tc.Attaches == 0U && Tc.LastError == 0U);
  CHECK(!Tc.PowerUps && !Tc.PoweringUp && Tc.LastMark == UsbTcMarkNone);
  UsbTcStart(&Tc);
  CHECK(Tc.State == UsbTcInit && Tc.NeedPowerUp && Board.MarkCount == 1U &&
        Board.Marks[0] == UsbTcMarkStart);
}

/* Index of the first Mark reported from From on, or MarkCount. */
static unsigned
FindMark(unsigned From, uint32_t Mark)
{
  for (; From < Board.MarkCount; ++From) {
    if (Board.Marks[From % 64U] == Mark) break;
  }
  return From;
}

static uint32_t LastDelay;

static void
Tick(void)
{
  LastDelay = UsbTcStep(&Tc);
  CHECK(LastDelay <= USB_TC_BACKOFF_MAX_MS);
  Board.NowMs += LastDelay ? LastDelay : 1U;
}

static void
Run(uint32_t Ms)
{
  uint32_t End = Board.NowMs + Ms;
  unsigned Ticks = 0;

  while ((int32_t)(End - Board.NowMs) > 0) {
    Tick();
    CHECK(++Ticks < 1000000U);
  }
}

static int
RunUntil(USB_TC_STATE State, uint32_t Ms)
{
  uint32_t End = Board.NowMs + Ms;

  do {
    Tick();
    if (Tc.State == State) return 1;
  } while ((int32_t)(End - Board.NowMs) > 0);
  return 0;
}

static int
SinkPresentation(void)
{
  return Board.Tcpc[0x1a] == 0x0aU && (Board.Tcpc[0x2e] & 0x09U) == 0U;
}

static int
Charging(void)
{
  return !Board.Pin48 && !Board.Pin86 && Board.Sc[3] == 0x1aU &&
         Board.Sc[0] == 0x25U && Board.Sc[0x0a] == 0x73U;
}

static int
Sourcing(void)
{
  return Vbus() && Board.Pin48 == 1U && Board.Pin86 == 1U &&
         (Board.Sc[3] & 0x30U) == 0x20U && (Board.Sc[0x0a] & 0xf7U) == 0xc3U &&
         Board.Tcpc[0x1a] == 0x05U && (Board.Tcpc[0x2e] & 0x09U) == 0x09U && !Board.Tcpc[0x2f];
}

/* Sourcing an alternate mode adapter: VCONN on its Ra pin, Rp only on its
 * Rd pin, auto idle off, and VBUS on. */
static int
SourcingVconn(unsigned RdPin)
{
  unsigned VconnPin = 3U - RdPin;

  return Vbus() && Board.Pin48 == 1U && Board.Pin86 == 1U &&
         (Board.Sc[3] & 0x30U) == 0x20U && (Board.Sc[0x0a] & 0xf7U) == 0xc3U &&
         Board.Tcpc[0x1a] == (RdPin == 1U ? 0x0dU : 0x07U) &&
         (Board.Tcpc[0x19] & 0x01U) == (VconnPin == 1U ? 1U : 0U) &&
         (Board.Tcpc[0x1c] & 0x01U) && Board.VconnPin == VconnPin && Board.Tcpc[0x9b] == 0x30U &&
         (Board.Tcpc[0x2e] & 0x09U) == 0x09U && !Board.Tcpc[0x2f] &&
         Tc.Husb.Partner == MTK_HUSB311_TYPEC_PARTNER_VCONN_SINK &&
         Tc.Husb.AttachedCcPin == RdPin;
}

/* No VCONN and no orientation left behind. */
static int
VconnOff(void)
{
  return !(Board.Tcpc[0x1c] & 0x01U) && !Board.VconnPin && Board.Tcpc[0x9b] == 0x38U &&
         !(Board.Tcpc[0x19] & 0x01U) && Board.VconnOns == Board.VconnOffs;
}

static void
TestHotplug(void)
{
  unsigned Probes, Writes;

  Setup();
  /* Nothing attached: probes end with the sink presentation and no writes. */
  Run(9000);
  CHECK(RunUntil(UsbTcIdle, 1000));
  CHECK(Tc.Probes >= 4U && !Tc.Attaches && !Tc.Faults && SinkPresentation());
  CHECK(Board.Tcpc[0x2e] == 0x06U && Board.Tcpc[0x2f] == 0x07U);
  CHECK(!Board.ChargerWrites && !Board.PinWrites && Charging());
  /* A bus-powered sink on CC2, such as a USB Ethernet adapter. */
  Board.Partner = PartnerSink2;
  CHECK(RunUntil(UsbTcSourcing, USB_TC_IDLE_PROBE_MS + 1000U));
  CHECK(Tc.Attaches == 1U && !Tc.Adopted && Sourcing());
  CHECK(Tc.Husb.AttachedCcPin == MTK_HUSB311_TYPEC_CC_PIN_2);
  /* OTG_CONFIG is the last write: VBUS follows everything else. */
  CHECK(Board.LastDevice == DevCharger && Board.LastRegister == 3U && (Board.LastValue & 0x20U));
  Writes = Board.ChargerWrites + Board.PinWrites + Board.TcpcWrites;
  Run(30000);
  CHECK(Tc.State == UsbTcSourcing && Sourcing() && !Tc.BackoffMs);
  CHECK(Board.ChargerWrites + Board.PinWrites + Board.TcpcWrites == Writes);
  /* Unplugged: boost off, then charging and Rd come back. */
  Board.Partner = PartnerNone;
  CHECK(RunUntil(UsbTcIdle, 1500));
  CHECK(Tc.Detaches == 1U && !Tc.SourceFailed && !Vbus());
  CHECK(Charging() && SinkPresentation() && Board.Tcpc[0x2e] == 0x06U && Board.Tcpc[0x2f] == 0x07U);
  CHECK(Board.LastDevice == DevTcpc);
  /* Back on CC1. */
  Board.Partner = PartnerSink1;
  CHECK(RunUntil(UsbTcSourcing, USB_TC_IDLE_PROBE_MS + 1000U));
  CHECK(Tc.Attaches == 2U && Tc.Husb.AttachedCcPin == MTK_HUSB311_TYPEC_CC_PIN_1 && Sourcing());
  /* Swapped faster than the detach debounce: a new probe still follows. */
  Board.Partner = PartnerSink2;
  CHECK(RunUntil(UsbTcIdle, 1500));
  CHECK(RunUntil(UsbTcSourcing, 3000) && Tc.Attaches == 3U && Sourcing());
  Board.Partner = PartnerNone;
  CHECK(RunUntil(UsbTcIdle, 1500));
  CHECK(Tc.Detaches == 3U && Charging() && SinkPresentation());
  /* A charger sees our Rd and supplies VBUS; no probe disturbs it. */
  Board.Partner = PartnerCharger1;
  Run(3000);
  Probes = Tc.Probes;
  Writes = Board.ChargerWrites + Board.PinWrites + Board.TcpcWrites;
  Run(20000);
  CHECK(Tc.Probes == Probes && Board.ChargerWrites + Board.PinWrites + Board.TcpcWrites == Writes);
  CHECK(Vbus() && Charging() && Board.Tcpc[0x1a] == 0x0aU);
  Board.Partner = PartnerNone;
  Run(5000);
  CHECK(Tc.Probes > Probes && Tc.State != UsbTcFaulted);
  /* Stop while sourcing: VBUS off and Rd back within the budget. */
  Board.Partner = PartnerSink2;
  CHECK(RunUntil(UsbTcSourcing, 3000));
  CHECK(UsbTcStop(&Tc, 3000) == 0 && Tc.State == UsbTcStopped);
  CHECK(!Vbus() && Charging() && SinkPresentation());
  CHECK(UsbTcStep(&Tc) == USB_TC_IDLE_PROBE_MS && Tc.State == UsbTcStopped && !Vbus());
  /* Started again with the sink still attached. */
  UsbTcStart(&Tc);
  CHECK(RunUntil(UsbTcSourcing, 3000) && Sourcing() && Tc.Attaches == 5U);
  /* Stop while a probe holds the CC pins. */
  Board.Partner = PartnerNone;
  CHECK(RunUntil(UsbTcProbing, 5000));
  Tick();
  CHECK(UsbTcStop(&Tc, 3000) == 0 && SinkPresentation() && Tc.Husb.State == MtkHusb311TypecStateIdle);
  CHECK(Board.Tcpc[0x2f] == 0x07U && Charging());
  CHECK(!Tc.Faults);
}

static void
SetInheritedSource(void)
{
  Board.Sc[3] = 0x2aU;
  Board.Pin48 = Board.Pin86 = 1U;
  Board.Tcpc[0x1a] = 0x05U;
  Board.Tcpc[0x2e] = 0x0fU;
  Board.Tcpc[0x2f] = 0U;
  Board.VbusOn = 1U;
}

static void
TestInherited(void)
{
  /* The firmware left the source running for a sink found at boot. */
  Setup();
  SetInheritedSource();
  Board.Partner = PartnerSink1;
  CHECK(RunUntil(UsbTcSourcing, 100) && Tc.Adopted && Tc.Attaches == 1U);
  Run(10000);
  CHECK(Tc.State == UsbTcSourcing && Vbus() && !Board.ChargerWrites && !Board.PinWrites && !Board.TcpcWrites);
  Board.Partner = PartnerNone;
  CHECK(RunUntil(UsbTcIdle, 1500));
  CHECK(Tc.Detaches == 1U && !Tc.Adopted && Charging() && SinkPresentation());
  CHECK(Board.Tcpc[0x2e] == 0x06U);
  /* Later sinks get the normal probe. */
  Board.Partner = PartnerSink2;
  CHECK(RunUntil(UsbTcSourcing, 3000) && !Tc.Adopted && Sourcing());
  CHECK(UsbTcStop(&Tc, 3000) == 0 && Charging());

  /* Stopping keeps nothing of an inherited source. */
  Setup();
  SetInheritedSource();
  Board.Partner = PartnerSink2;
  CHECK(RunUntil(UsbTcSourcing, 100) && Tc.Adopted);
  CHECK(UsbTcStop(&Tc, 5000) == 0 && !Vbus() && Charging() && SinkPresentation());

  /* The same source with nothing attached any more. */
  Setup();
  SetInheritedSource();
  CHECK(RunUntil(UsbTcIdle, 1000) && !Tc.Attaches && Charging());
  CHECK(SinkPresentation() && Board.Tcpc[0x2e] == 0x06U);

  /* An inherited Rp whose VBUS does not discharge: an external supply. */
  Setup();
  SetInheritedSource();
  Board.DischargeMs = 0xFFFFFFFFU;
  CHECK(RunUntil(UsbTcIdle, USB_TC_ADOPTED_DISCHARGE_MS + 1000U) && Charging() && SinkPresentation());

  /* Rp left without a source; the sink presentation comes back. */
  Setup();
  Board.Tcpc[0x1a] = 0x05U;
  CHECK(RunUntil(UsbTcIdle, 1000) && Board.Tcpc[0x1a] == 0x0aU && !Board.ChargerWrites);

  /* A charger register reset sets OTG_CONFIG again while idle. */
  Run(3000);
  Board.Sc[3] = 0x3aU;
  Run(3000);
  CHECK(Board.Sc[3] == 0x1aU && !Board.PinWrites && Board.ChargerWrites == 1U);
  Board.Partner = PartnerSink1;
  CHECK(RunUntil(UsbTcSourcing, 3000) && Sourcing());
  CHECK(!Tc.Faults);

  /* And while a probe holds the CC pins. */
  Setup();
  CHECK(RunUntil(UsbTcProbing, 5000));
  Tick();
  Tick();
  Board.Sc[3] = 0x3aU;
  Run(40000);
  CHECK(Board.Sc[3] == 0x1aU && Charging() && Tc.State != UsbTcFaulted);
  CHECK(RunUntil(UsbTcIdle, 3000) && SinkPresentation());
  Board.Partner = PartnerSink2;
  CHECK(RunUntil(UsbTcSourcing, USB_TC_BACKOFF_MAX_MS + 3000U) && Sourcing());

  /* Boost pins in a non-GPIO function: nothing is touched. */
  Setup();
  Board.Mode86 = 1U;
  Board.Partner = PartnerSink1;
  Run(10000);
  CHECK(!Tc.Attaches && !Board.PinWrites && !Board.ChargerWrites && !Vbus());
  CHECK((Tc.LastError >> 24) == UsbTcAtAdopt || (Tc.LastError >> 24) == UsbTcAtEnable);
}

static void
TestFaults(void)
{
  uint32_t Backoff;

  /* The boost trips on the sink's load: back off with longer gaps. */
  Setup();
  Board.Partner = PartnerSink2;
  Board.BoostFault = 1U;
  CHECK(RunUntil(UsbTcSourcing, 3000));
  CHECK(RunUntil(UsbTcIdle, 1500));
  CHECK(Tc.SourceFailed && Tc.Detaches == 1U && (Tc.LastError >> 24) == UsbTcAtBoostLost);
  CHECK(LastDelay == USB_TC_BACKOFF_MIN_MS && Charging() && SinkPresentation());
  Run(20000);
  CHECK(Tc.BackoffMs >= 4U * USB_TC_BACKOFF_MIN_MS && Tc.BackoffMs <= USB_TC_BACKOFF_MAX_MS);
  Run(300000);
  CHECK(Tc.BackoffMs == USB_TC_BACKOFF_MAX_MS && Tc.State != UsbTcFaulted && !Tc.Faults);
  /* Once the overload is gone the source stays up and the backoff resets. */
  Board.BoostFault = 0U;
  CHECK(RunUntil(UsbTcSourcing, USB_TC_BACKOFF_MAX_MS + 3000U));
  Run(USB_TC_STABLE_SOURCE_MS + 1000U);
  CHECK(Tc.State == UsbTcSourcing && Sourcing() && !Tc.SourceFailed && !Tc.BackoffMs);
  /* The overloaded sink leaves: the next clean probe clears the backoff. */
  Board.BoostFault = 1U;
  CHECK(RunUntil(UsbTcIdle, 1500) && Tc.SourceFailed);
  Board.BoostFault = 0U;
  Board.Partner = PartnerNone;
  Run(USB_TC_BACKOFF_MIN_MS + USB_TC_IDLE_PROBE_MS + 1000U);
  CHECK(!Tc.SourceFailed && !Tc.BackoffMs);

  /* I2C timeouts while idle: retried after a backoff. */
  Setup();
  CHECK(RunUntil(UsbTcIdle, 1000));
  Board.FailTcpc = 3U;
  Run(9000);
  CHECK((Tc.LastError >> 24) == UsbTcAtPort && !Board.FailTcpc && Tc.State != UsbTcFaulted);
  Board.Partner = PartnerSink1;
  CHECK(RunUntil(UsbTcSourcing, 6000) && Sourcing());
  /* A failed sample while sourcing reads as a detach; the sink is powered again. */
  Board.FailCharger = 4U;
  CHECK(RunUntil(UsbTcIdle, 8000));
  CHECK(Charging() && SinkPresentation());
  CHECK(RunUntil(UsbTcSourcing, 5000) && Tc.Attaches == 2U && Sourcing());
  Board.Partner = PartnerNone;
  CHECK(RunUntil(UsbTcIdle, 1500));
  /* A GPIO write failure in the boost sequence is rolled back. */
  Board.FailPin = 1U;
  Board.Partner = PartnerSink2;
  CHECK(RunUntil(UsbTcIdle, 3000));
  CHECK(!Vbus() && Charging() && !Board.FailPin && Tc.SourceFailed);
  CHECK((Tc.LastError >> 24) == UsbTcAtEnable);
  CHECK(RunUntil(UsbTcSourcing, 5000) && Sourcing());
  /* Every TCPC transfer fails for a while in the middle of sourcing. */
  Board.FailTcpc = 40U;
  Run(60000);
  CHECK(!Board.FailTcpc && Tc.State != UsbTcFaulted);
  CHECK(RunUntil(UsbTcSourcing, USB_TC_BACKOFF_MAX_MS + 3000U) && Sourcing());
  CHECK(UsbTcStop(&Tc, 3000) == 0 && Charging());

  /* Charger writes that do not happen while turning the boost off. */
  Setup();
  Board.Partner = PartnerSink1;
  CHECK(RunUntil(UsbTcSourcing, 3000));
  Board.Partner = PartnerNone;
  Board.FailCharger = 5U;
  Run(60000);
  CHECK(!Board.FailCharger && Tc.State != UsbTcFaulted && Tc.State != UsbTcReleasing);
  CHECK(!Vbus() && Charging() && SinkPresentation() && Tc.Faults);

  /* A TCPC fault that latches again after the power-up clears it blocks the
   * probe; the diagnostics say where and the CC pins are never touched. */
  Setup();
  Board.StickyFault = 0x80U;
  Board.Partner = PartnerSink2;
  Run(5000);
  CHECK(!Tc.Attaches && !Vbus() && SinkPresentation() && !Board.RoleWrites && !Tc.Probes);
  CHECK((Tc.LastError >> 24) == UsbTcAtPowerUp && ((Tc.LastError >> 8) & 0xffU) == 6U);
  CHECK((Tc.LastError & 0xffU) == 0x1fU && Tc.LastValue == 0x80U && Tc.PowerUps >= 2U);
  CHECK(Tc.Husb.PowerUpEntryFault == 0x80U);
  Run(120000);
  CHECK(Tc.PowerUps <= 12U && Tc.BackoffMs == USB_TC_BACKOFF_MAX_MS && !Board.RoleWrites);
  /* Once it clears, the next power-up lets the sink in. */
  Board.StickyFault = 0U;
  CHECK(RunUntil(UsbTcSourcing, USB_TC_BACKOFF_MAX_MS + 3000U) && Sourcing());

  /* A pin sample that cannot be read: no source, retried with backoff. */
  Setup();
  Board.FailPins = 5U;
  Board.Partner = PartnerSink1;
  Run(2000);
  CHECK((Tc.LastError >> 24) == UsbTcAtPins && !Tc.Attaches);
  CHECK(RunUntil(UsbTcSourcing, 40000) && Sourcing());

  /* A stop budget that runs out reports failure and resumes the release. */
  Setup();
  Board.Partner = PartnerSink1;
  CHECK(RunUntil(UsbTcSourcing, 3000));
  Board.DischargeMs = 10000U;
  CHECK(UsbTcStop(&Tc, 100) != 0 && Tc.State == UsbTcReleasing && Tc.Stopping);
  CHECK(!Board.Pin86 && !(Board.Sc[3] & 0x20U));
  UsbTcStart(&Tc);
  CHECK(RunUntil(UsbTcIdle, 12000) && SinkPresentation() && Charging());

  /* Bad wiring is refused up front. */
  {
    USB_TC_IO Io = {&Board, IoReadTcpc, IoWriteTcpc, IoReadCharger, IoWriteCharger,
                    IoReadPins, 0, IoDelay, 0, 0, 0};
    CHECK(UsbTcInitialize(&Tc, &Io) != 0);
    CHECK(UsbTcInitialize(&Tc, 0) != 0);
  }

  /* The wrong TCPC identity: nothing is written. */
  Setup();
  Board.Tcpc[0] = 0x98U;
  Board.Partner = PartnerSink1;
  Run(5000);
  CHECK((Tc.LastError >> 24) == UsbTcAtIdentity && !Board.TcpcWrites && !Board.ChargerWrites);
  Backoff = Tc.BackoffMs;
  CHECK(Backoff >= USB_TC_BACKOFF_MIN_MS);
}

static void
TestPowerUp(void)
{
  unsigned At, PowerUps, Probes, Clears;

  /* A vendor alert other than VBUS_80 latched before the driver starts:
   * the alert check refused every probe and nothing was ever powered. The
   * stock start-up clears it before the first probe. */
  Setup();
  Board.Tcpc[0x98] = 0x20U;
  Board.Tcpc[0x10] = 0x01U;
  Run(9000);
  CHECK(Tc.PowerUps == 1U && !Tc.NeedPowerUp && Tc.Husb.PowerUpStep == 9U);
  CHECK(!Board.Tcpc[0x98] && !Board.Tcpc[0x10] && Tc.Probes >= 4U && !Tc.LastError);
  CHECK(Board.PowerUpWrites >= 6U && !Board.ChargerWrites && !Board.PinWrites);
  CHECK(SinkPresentation() && Charging());
  /* A bus-powered dock plugged in long after start gets VBUS. */
  Board.Partner = PartnerSink2;
  CHECK(RunUntil(UsbTcSourcing, USB_TC_IDLE_PROBE_MS + 1000U) && Sourcing());
  CHECK(Tc.Attaches == 1U && Tc.PowerUps == 1U);
  At = FindMark(0U, UsbTcMarkPowerUp);
  At = FindMark(At, UsbTcMarkProbe);
  At = FindMark(At, UsbTcMarkEnable);
  CHECK(FindMark(At, UsbTcMarkSourcing) < Board.MarkCount);
  Board.Partner = PartnerNone;
  CHECK(RunUntil(UsbTcIdle, 1500) && Charging() && SinkPresentation());
  CHECK(FindMark(At, UsbTcMarkRelease) < Board.MarkCount);
  /* Stopped while sourcing: the release shows between the two stop marks. */
  Board.Partner = PartnerSink1;
  CHECK(RunUntil(UsbTcSourcing, USB_TC_IDLE_PROBE_MS + 1000U));
  At = Board.MarkCount;
  CHECK(UsbTcStop(&Tc, 3000) == 0 && Board.MarkCount == At + 3U);
  CHECK(Board.Marks[At % 64U] == UsbTcMarkStop && Board.Marks[(At + 1U) % 64U] == UsbTcMarkRelease);
  UsbTcStart(&Tc);
  Board.Partner = PartnerNone;
  Run(3000);
  CHECK(UsbTcStop(&Tc, 3000) == 0 && Board.Marks[(Board.MarkCount - 1U) % 64U] == UsbTcMarkStop);
  /* Every start runs the stock start-up again before probing. */
  UsbTcStart(&Tc);
  CHECK(Board.Marks[(Board.MarkCount - 1U) % 64U] == UsbTcMarkStart);
  Run(3000);
  CHECK(Tc.PowerUps == 3U && !Tc.NeedPowerUp);

  /* The same latch, with the driver already idle: refused once, started,
   * then the dock is found. */
  Setup();
  Run(5000);
  PowerUps = Tc.PowerUps;
  Board.Tcpc[0x98] = 0x40U;
  Board.Partner = PartnerSink1;
  CHECK(RunUntil(UsbTcSourcing, 2U * USB_TC_IDLE_PROBE_MS + 1000U) && Sourcing());
  CHECK(Tc.PowerUps == PowerUps + 1U && !Board.Tcpc[0x98]);

  /* A TCPC without VBUS detection (initializing, detection off) cannot see
   * the dock: started first, then probed. */
  Setup();
  Board.Parked = 1U;
  Board.Tcpc[0x90] = 0U;
  Board.Tcpc[0x9b] = 0U;
  Run(3000);
  CHECK(!Board.Parked && Tc.PowerUps == 1U && Tc.Probes >= 1U && Board.Tcpc[0x90] == 0x07U);
  CHECK(Board.Tcpc[0x9b] == 0x38U && Tc.Husb.PowerUpEntryPower == 0x40U);
  Board.Partner = PartnerSink1;
  CHECK(RunUntil(UsbTcSourcing, USB_TC_IDLE_PROBE_MS + 1000U) && Sourcing());
  /* Parked again behind the driver while idle: started again. */
  Board.Partner = PartnerNone;
  CHECK(RunUntil(UsbTcIdle, 1500));
  Board.Parked = 1U;
  Board.Tcpc[0x90] = 0U;
  Run(5000);
  CHECK(!Board.Parked && Tc.PowerUps == 2U);

  /* A dock with its own power input presents Rp: it charges the tablet,
   * nothing is probed and the sink presentation stays. When its supply is
   * unplugged it becomes a bus-powered sink and gets VBUS. */
  Setup();
  Run(5000);
  Board.Partner = PartnerCharger1;
  Run(3000);
  Probes = Tc.Probes;
  PowerUps = Tc.PowerUps;
  Run(20000);
  CHECK(Tc.Probes == Probes && Tc.PowerUps == PowerUps && Vbus() && Charging());
  CHECK(SinkPresentation() && !Tc.Attaches);
  Board.Partner = PartnerSink1;
  CHECK(RunUntil(UsbTcSourcing, 2U * USB_TC_IDLE_PROBE_MS + 1000U) && Sourcing());

  /* Event bits the chip latches whenever Rp comes and goes (wake-up and Ra
   * detach) are cleared as they appear; no start-up, no refused probe. */
  Setup();
  Board.LatchOnRd = 0x20U;
  Board.LatchOnRp = 0x01U;
  Run(20000);
  CHECK(Tc.Probes >= 6U && Tc.PowerUps == 1U && !Tc.LastError);
  Clears = Board.EventClears;
  CHECK(Clears >= Tc.Probes);
  Board.Partner = PartnerSink2;
  CHECK(RunUntil(UsbTcSourcing, USB_TC_IDLE_PROBE_MS + 1000U) && Sourcing());
  Run(10000);
  CHECK(Tc.State == UsbTcSourcing && Tc.Attaches == 1U && !Tc.Detaches);
  Board.Partner = PartnerNone;
  CHECK(RunUntil(UsbTcIdle, 1500));
  Board.Partner = PartnerSink1;
  CHECK(RunUntil(UsbTcSourcing, USB_TC_IDLE_PROBE_MS + 1000U) && Tc.Attaches == 2U);
  CHECK(Tc.PowerUps == 1U && !Tc.LastError);

  /* An alert bit that latches again at once: the start-up cannot clear it,
   * the probe stays refused with growing gaps, the CC pins stay Rd. */
  Setup();
  Board.StickyVendor = 0x40U;
  Board.Partner = PartnerSink1;
  Run(120000);
  CHECK(!Tc.Attaches && !Board.RoleWrites && SinkPresentation() && !Vbus());
  CHECK((Tc.LastError >> 24) == UsbTcAtProbe && ((Tc.LastError >> 8) & 0xffU) == 6U);
  CHECK((Tc.LastError & 0xffU) == 0x98U && (Tc.LastValue & 0x40U));
  CHECK(Tc.PowerUps <= 12U && Tc.BackoffMs == USB_TC_BACKOFF_MAX_MS);
  Board.StickyVendor = 0U;
  CHECK(RunUntil(UsbTcSourcing, USB_TC_BACKOFF_MAX_MS + 3000U) && Sourcing());

  /* The start-up writes fail on the bus: retried with backoff. */
  Setup();
  CHECK(RunUntil(UsbTcIdle, 1000));
  Board.FailTcpc = 1U;
  Board.Tcpc[0x98] = 0x20U;
  Tick();
  CHECK(Tc.NeedPowerUp && Tc.State == UsbTcIdle && LastDelay == USB_TC_BACKOFF_MIN_MS);
  Board.Partner = PartnerSink2;
  CHECK(RunUntil(UsbTcSourcing, 5000) && Sourcing() && !Tc.NeedPowerUp);
}

static void
NotAttached(unsigned Partner)
{
  unsigned Probes;

  Setup();
  CHECK(RunUntil(UsbTcIdle, 3000));
  Board.Partner = Partner;
  Probes = Tc.Probes;
  Run(20000);
  CHECK(Tc.Probes > Probes && !Tc.Attaches && !Board.ChargerWrites && !Board.PinWrites);
  CHECK(!Board.VconnOns && !Vbus() && Charging() && Tc.State != UsbTcFaulted && !Tc.Faults);
  CHECK(RunUntil(UsbTcIdle, 3000) && SinkPresentation() && Board.Tcpc[0x2f] == 0x07U);
  CHECK(Tc.Husb.ProbePartner == Partner - PartnerCable1 + MTK_HUSB311_TYPEC_PARTNER_CABLE);
  CHECK(Tc.RaWaits == (Partner == PartnerCable1 ? Tc.Probes : 0U));
  CHECK(Tc.RaTimeouts == Tc.RaWaits && !Tc.RaAttaches);
  /* Like nothing attached (stock stays unattached), but the record keeps
   * what the probe saw. */
  CHECK(!Tc.LastError && !Tc.SourceFailed && !Tc.BackoffMs);
  CHECK((UsbTcPartner(&Tc) >> 24) == Tc.Husb.ProbePartner && !((UsbTcPartner(&Tc) >> 16) & 0xffU));
}

static void
TestVconn(void)
{
  unsigned Writes;

  /* An alternate mode adapter (hub and Ethernet behind it) on CC2: VCONN on
   * CC1 first, then VBUS; the data role stays host. */
  Setup();
  CHECK(RunUntil(UsbTcIdle, 3000));
  Board.Partner = PartnerAma2;
  CHECK(RunUntil(UsbTcSourcing, USB_TC_IDLE_PROBE_MS + 1000U));
  CHECK(Tc.Attaches == 1U && SourcingVconn(2U));
  CHECK(Board.VconnOns == 1U && !Board.VconnWithVbus && !Board.VbusWithoutVconn);
  CHECK(Board.VconnOnAt < Board.BoostOnAt);
  CHECK(Tc.VconnOns == 1U && !Tc.VconnOffs && Tc.VconnLive);
  CHECK(UsbTcPartner(&Tc) == (((uint32_t)MTK_HUSB311_TYPEC_PARTNER_VCONN_SINK << 24) |
                              ((uint32_t)MTK_HUSB311_TYPEC_PARTNER_VCONN_SINK << 16) |
                              (2U << 8) | 0x09U));
  CHECK(Board.LastDevice == DevCharger && Board.LastRegister == 3U && (Board.LastValue & 0x20U));
  CHECK((Tc.Port >> 24) == 0x07U && ((Tc.Port >> 8) & 0x01U) && (Tc.Port & 0x04U));
  Writes = Board.ChargerWrites + Board.PinWrites + Board.TcpcWrites;
  Run(30000);
  CHECK(Tc.State == UsbTcSourcing && SourcingVconn(2U) && !Tc.BackoffMs);
  CHECK(Board.ChargerWrites + Board.PinWrites + Board.TcpcWrites == Writes);
  /* Unplugged: VBUS off, then VCONN off, then charging and Rd come back. */
  Board.Partner = PartnerNone;
  CHECK(RunUntil(UsbTcIdle, 1500));
  CHECK(Tc.Detaches == 1U && !Tc.SourceFailed && !Vbus() && VconnOff());
  CHECK(Board.BoostOffAt < Board.VconnOffAt && Tc.VconnOffs == 1U && !Tc.VconnLive);
  CHECK(Charging() && SinkPresentation() && Board.Tcpc[0x2e] == 0x06U && Board.Tcpc[0x2f] == 0x07U);
  CHECK(Tc.Husb.State == MtkHusb311TypecStateIdle && !Tc.Faults);
  /* The other plug orientation. */
  Board.Partner = PartnerAma1;
  CHECK(RunUntil(UsbTcSourcing, USB_TC_IDLE_PROBE_MS + 1000U));
  CHECK(Tc.Attaches == 2U && SourcingVconn(1U) && Board.VconnOnAt < Board.BoostOnAt);
  /* Turned around faster than the detach debounce. */
  Board.Partner = PartnerAma2;
  CHECK(RunUntil(UsbTcIdle, 1500) && VconnOff() && !Vbus());
  CHECK(RunUntil(UsbTcSourcing, 3000) && Tc.Attaches == 3U && SourcingVconn(2U));
  /* Replaced by a plain sink: no VCONN for it. */
  Board.Partner = PartnerSink1;
  CHECK(RunUntil(UsbTcIdle, 1500) && VconnOff());
  CHECK(RunUntil(UsbTcSourcing, 3000) && Sourcing() && !Board.VconnPin);
  CHECK(Tc.Husb.Partner == MTK_HUSB311_TYPEC_PARTNER_SINK && Board.VconnOns == 3U);
  /* Stop while sourcing the adapter: VBUS and VCONN off within the budget. */
  Board.Partner = PartnerAma1;
  CHECK(RunUntil(UsbTcIdle, 1500));
  CHECK(RunUntil(UsbTcSourcing, 3000) && SourcingVconn(1U));
  CHECK(UsbTcStop(&Tc, 3000) == 0 && Tc.State == UsbTcStopped);
  CHECK(!Vbus() && VconnOff() && Charging() && SinkPresentation());
  CHECK(Board.BoostOffAt < Board.VconnOffAt && Tc.VconnOns == Tc.VconnOffs);
  /* D0 again with the adapter still plugged in. */
  UsbTcStart(&Tc);
  CHECK(RunUntil(UsbTcSourcing, 3000) && SourcingVconn(1U) && Board.VconnOnAt < Board.BoostOnAt);
  CHECK(UsbTcStop(&Tc, 3000) == 0 && VconnOff() && !Vbus());
  CHECK(!Tc.Faults);

  /* An HUSB311 that still senses Ra on the VCONN pin. */
  Setup();
  Board.VconnPinReadsRa = 1U;
  Board.Partner = PartnerAma2;
  CHECK(RunUntil(UsbTcSourcing, 5000) && SourcingVconn(2U));
  Run(10000);
  CHECK(Tc.State == UsbTcSourcing && SourcingVconn(2U));
  Board.Partner = PartnerNone;
  CHECK(RunUntil(UsbTcIdle, 1500) && VconnOff() && Charging());

  /* Pulled out while the probe holds Rp: nothing comes on. */
  Setup();
  CHECK(RunUntil(UsbTcIdle, 3000));
  Board.Partner = PartnerAma1;
  CHECK(RunUntil(UsbTcProbing, 3000));
  Tick();
  Board.Partner = PartnerNone;
  Run(10000);
  CHECK(!Board.VconnOns && !Vbus() && Charging() && SinkPresentation() && !Tc.Faults);

  /* An adapter that overloads VCONN: VCONN goes off again, VBUS never
   * comes on, and the probes back off. */
  Setup();
  Board.VconnOverload = 1U;
  Board.Partner = PartnerAma1;
  Run(60000);
  CHECK(Board.VconnOns >= 1U && Board.VconnOns == Board.VconnOffs && !Board.BoostOnAt);
  CHECK(Tc.Husb.VconnFaults >= 1U && !Tc.Attaches && !Vbus() && Charging());
  CHECK(Tc.State != UsbTcFaulted && Tc.Husb.State != MtkHusb311TypecStateQuarantined);
  CHECK(Board.VconnOns <= 8U);
  Board.VconnOverload = 0U;
  Board.Tcpc[0x1f] = 0U;
  CHECK(RunUntil(UsbTcSourcing, USB_TC_BACKOFF_MAX_MS + 5000U) && SourcingVconn(1U));

  /* Ra only: an unpowered cable, no attach. */
  NotAttached(PartnerCable1);
}

/* Accessories as stock tcpci_typec attaches them: an audio accessory keeps
 * Rp on both pins with neither VBUS nor VCONN, a debug accessory gets VBUS
 * like a sink, and both stay until a CC pin opens for the CC debounce. */
static void
TestAccessories(void)
{
  USB_TC_ACCESSORY Accessory;
  unsigned Writes, Mark;
  uint32_t Start;

  Setup();
  UsbTcGetAccessory(&Tc, &Accessory);
  CHECK(Accessory.Kind == MtkTypecAccessoryNone && Accessory.Flags == 0U);
  CHECK(RunUntil(UsbTcIdle, 3000));
  Mark = Board.MarkCount;
  Board.Partner = PartnerAudio;
  CHECK(RunUntil(UsbTcAccessory, USB_TC_IDLE_PROBE_MS + 1000U));
  CHECK(Tc.Accessories == 1U && !Tc.Attaches && !Board.ChargerWrites && !Board.PinWrites);
  CHECK(!Board.VconnOns && !Vbus() && Charging() && Board.Tcpc[0x1a] == 0x05U &&
        !(Board.Tcpc[0x19] & 0x01U) && !(Board.Tcpc[0x1c] & 0x01U) && !Board.Tcpc[0x2f]);
  CHECK(FindMark(Mark, UsbTcMarkAccessory) < Board.MarkCount &&
        FindMark(Mark, UsbTcMarkEnable) == Board.MarkCount);
  UsbTcGetAccessory(&Tc, &Accessory);
  CHECK(Accessory.Kind == MtkTypecAccessoryAudio && Accessory.Flags == 0U &&
        Accessory.Orientation == MtkTypecOrientationUnknown && Accessory.CcStatus == 0x05U);
  CHECK(UsbTcPartner(&Tc) == (((uint32_t)MTK_HUSB311_TYPEC_PARTNER_AUDIO << 24) |
                              ((uint32_t)MTK_HUSB311_TYPEC_PARTNER_AUDIO << 16) | (3U << 8) | 0x05U));
  Writes = Board.ChargerWrites + Board.PinWrites + Board.TcpcWrites;
  Run(30000);
  CHECK(Tc.State == UsbTcAccessory && LastDelay == USB_TC_ACCESSORY_POLL_MS);
  CHECK(Board.ChargerWrites + Board.PinWrites + Board.TcpcWrites == Writes);
  /* A pin open for less than the debounce changes nothing. */
  Board.Partner = PartnerCable1;
  Tick();
  Tick();
  Board.Partner = PartnerAudio;
  Run(1000);
  CHECK(Tc.State == UsbTcAccessory && !Tc.Detaches);
  /* A charge-through accessory's own VBUS is reported, never sourced. */
  Board.ExternalVbus = 1U;
  Tick();
  UsbTcGetAccessory(&Tc, &Accessory);
  CHECK(Tc.State == UsbTcAccessory && Accessory.Flags == MTK_TYPEC_ACCESSORY_VBUS);
  CHECK(Charging() && !Board.Pin86 && !(Board.Sc[3] & 0x20U));
  /* Unplugged: released after the CC debounce, the sink presentation back. */
  Board.Partner = PartnerNone;
  Board.ExternalVbus = 0U;
  Start = Board.NowMs;
  CHECK(RunUntil(UsbTcReleasing, 1000));
  CHECK(Board.NowMs - Start >= USB_TC_ACCESSORY_DEBOUNCE_MS &&
        Board.NowMs - Start <= USB_TC_ACCESSORY_DEBOUNCE_MS + 2U * USB_TC_ACCESSORY_POLL_MS);
  UsbTcGetAccessory(&Tc, &Accessory);
  CHECK(Accessory.Kind == MtkTypecAccessoryNone && Accessory.Flags == 0U);
  CHECK(RunUntil(UsbTcIdle, 1500) && Tc.Detaches == 1U && SinkPresentation() && Charging());
  CHECK(Board.Tcpc[0x2e] == 0x06U && Board.Tcpc[0x2f] == 0x07U && !Tc.Faults && !Tc.LastError);

  /* A debug accessory: VBUS on as for a sink, Rp on both pins, no VCONN. */
  Board.Partner = PartnerDebug;
  CHECK(RunUntil(UsbTcSourcing, USB_TC_IDLE_PROBE_MS + 1000U));
  CHECK(Sourcing() && Tc.Accessories == 2U && Tc.Attaches == 1U && !Board.VconnOns);
  UsbTcGetAccessory(&Tc, &Accessory);
  CHECK(Accessory.Kind == MtkTypecAccessoryDebug && Accessory.Flags == 0U && Accessory.CcStatus == 0x0aU);
  Writes = Board.ChargerWrites + Board.PinWrites + Board.TcpcWrites;
  Run(30000);
  CHECK(Tc.State == UsbTcSourcing && Sourcing());
  CHECK(Board.ChargerWrites + Board.PinWrites + Board.TcpcWrites == Writes);
  Board.Partner = PartnerNone;
  CHECK(RunUntil(UsbTcIdle, 1500) && !Vbus() && Charging() && SinkPresentation());
  CHECK(Tc.Detaches == 2U && !Tc.SourceFailed && !Tc.Faults);

  /* The debug accessory leaves its Rd/Rd for less than the CC debounce:
   * nothing changes. Then it goes for good: released after the CC debounce
   * (stock typec_detach_wait_entry). */
  Board.Partner = PartnerDebug;
  CHECK(RunUntil(UsbTcSourcing, USB_TC_IDLE_PROBE_MS + 1000U) && Tc.Accessories == 3U);
  Run(1000);
  CHECK(LastDelay == USB_TC_ACCESSORY_POLL_MS);
  Board.Partner = PartnerNone;
  Tick();
  Tick();
  Board.Partner = PartnerDebug;
  Run(1000);
  CHECK(Tc.State == UsbTcSourcing && Tc.Detaches == 2U && Sourcing());
  Board.Partner = PartnerNone;
  Start = Board.NowMs;
  CHECK(RunUntil(UsbTcReleasing, 1000));
  CHECK(Board.NowMs - Start >= USB_TC_ACCESSORY_DEBOUNCE_MS &&
        Board.NowMs - Start <= USB_TC_ACCESSORY_DEBOUNCE_MS + 2U * USB_TC_ACCESSORY_POLL_MS);
  CHECK(RunUntil(UsbTcIdle, 1500) && !Vbus() && Charging() && !Tc.SourceFailed && Tc.Detaches == 3U);
  /* Rd/Rd turning into Rd/Ra is a detach too, then an attach of the adapter
   * with VCONN. */
  Board.Partner = PartnerDebug;
  CHECK(RunUntil(UsbTcSourcing, USB_TC_IDLE_PROBE_MS + 1000U));
  Board.Partner = PartnerAma1;
  CHECK(RunUntil(UsbTcIdle, 1500) && Tc.Detaches == 4U && !Vbus());
  CHECK(RunUntil(UsbTcSourcing, USB_TC_IDLE_PROBE_MS + 1000U) && SourcingVconn(1U));
  Board.Partner = PartnerNone;
  CHECK(RunUntil(UsbTcIdle, 1500) && VconnOff() && !Vbus());
  /* The same for an audio accessory: Ra/Ra turning into Rd/Ra. */
  Board.Partner = PartnerAudio;
  CHECK(RunUntil(UsbTcAccessory, USB_TC_IDLE_PROBE_MS + 1000U));
  Board.Partner = PartnerAma2;
  CHECK(RunUntil(UsbTcIdle, 1500) && Tc.Detaches == 6U);
  CHECK(RunUntil(UsbTcSourcing, USB_TC_IDLE_PROBE_MS + 1000U) && SourcingVconn(2U));
  Board.Partner = PartnerNone;
  CHECK(RunUntil(UsbTcIdle, 1500) && VconnOff() && !Vbus() && !Tc.Faults);

  /* D0 exit with an audio accessory attached, and D0 entry with it still
   * plugged in. */
  Board.Partner = PartnerAudio;
  CHECK(RunUntil(UsbTcAccessory, USB_TC_IDLE_PROBE_MS + 1000U));
  CHECK(UsbTcStop(&Tc, 3000) == 0 && Tc.State == UsbTcStopped);
  UsbTcGetAccessory(&Tc, &Accessory);
  CHECK(Accessory.Kind == MtkTypecAccessoryNone && Accessory.Flags == MTK_TYPEC_ACCESSORY_STOPPED);
  CHECK(SinkPresentation() && Charging() && !Vbus());
  UsbTcStart(&Tc);
  CHECK(RunUntil(UsbTcAccessory, 3000));
  CHECK(UsbTcStop(&Tc, 3000) == 0 && SinkPresentation() && !Tc.Faults);

  /* An audio accessory that supplies VBUS as it is plugged in: found by the
   * probe that runs with VBUS and no Rp, the VBUS flag set from the start,
   * nothing of ours switched on. */
  Setup();
  CHECK(RunUntil(UsbTcIdle, 3000));
  Board.ExternalVbus = 1U;
  Board.Partner = PartnerAudio;
  CHECK(RunUntil(UsbTcAccessory, USB_TC_IDLE_PROBE_MS + 1000U));
  UsbTcGetAccessory(&Tc, &Accessory);
  CHECK(Accessory.Kind == MtkTypecAccessoryAudio && Accessory.Flags == MTK_TYPEC_ACCESSORY_VBUS);
  CHECK(!Board.ChargerWrites && !Board.PinWrites && !Board.VconnOns && Charging());
  CHECK(Board.Tcpc[0x1a] == 0x05U && Tc.Husb.VbusExternal);
  Run(5000);
  CHECK(Tc.State == UsbTcAccessory && !Board.ChargerWrites && !Board.PinWrites);
  /* The accessory goes while VBUS stays: the release does not wait for 0 V. */
  Board.Partner = PartnerNone;
  CHECK(RunUntil(UsbTcIdle, 1500) && SinkPresentation() && Tc.Detaches == 1U && !Tc.Faults);
  CHECK(Tc.Husb.State == MtkHusb311TypecStateIdle && !Tc.Husb.VbusExternal);
  /* VBUS with nothing on CC: the accessory probe keeps looking, nothing
   * attaches and nothing is switched on. */
  Mark = Tc.Probes;
  Run(20000);
  CHECK(Tc.Probes > Mark && Tc.State != UsbTcFaulted && !Tc.Faults && !Tc.Attaches);
  CHECK(!Board.ChargerWrites && !Board.PinWrites && !Board.VconnOns && Charging());
  /* A sink or an alternate mode adapter while VBUS is there is not powered. */
  Board.Partner = PartnerSink1;
  Run(20000);
  CHECK(!Tc.Attaches && !Board.ChargerWrites && !Board.PinWrites && !Board.VconnOns && !Tc.Faults);
  Board.Partner = PartnerAma2;
  Run(20000);
  CHECK(!Tc.Attaches && !Board.ChargerWrites && !Board.PinWrites && !Board.VconnOns && !Tc.Faults);
  CHECK(Tc.Accessories == 1U);
  /* Plugged back in, then VBUS goes: still the accessory, flag cleared. */
  Board.Partner = PartnerAudio;
  CHECK(RunUntil(UsbTcAccessory, USB_TC_IDLE_PROBE_MS + 1000U) && Tc.AccessoryVbus);
  Board.ExternalVbus = 0U;
  Run(500);
  UsbTcGetAccessory(&Tc, &Accessory);
  CHECK(Tc.State == UsbTcAccessory && Accessory.Flags == 0U);
  CHECK(UsbTcStop(&Tc, 3000) == 0 && SinkPresentation() && !Tc.Faults);

  /* A charger shows Rp: the sink presentation stays and nothing probes. */
  Setup();
  CHECK(RunUntil(UsbTcIdle, 3000));
  Board.Partner = PartnerCharger1;
  Mark = Tc.Probes;
  Run(20000);
  CHECK(Tc.Probes == Mark && SinkPresentation() && Vbus() && !Board.ChargerWrites && !Board.PinWrites);
}

/* Return the time Rp was presented, before the first attach sample. */
static uint32_t
WaitForRp(void)
{
  CHECK(RunUntil(UsbTcProbing, 100U));
  for (unsigned I = 0; I < 100U && Board.Tcpc[0x1a] != 0x05U; ++I) Tick();
  CHECK(Tc.State == UsbTcProbing && Board.Tcpc[0x1a] == 0x05U);
  CHECK(LastDelay == MTK_HUSB311_TYPEC_SAMPLE_PERIOD_MS);
  return Board.NowMs - LastDelay;
}

static uint32_t
StartCableProbe(unsigned RdPin)
{
  Setup();
  Board.Partner = RdPin == 1U ? PartnerCable2 : PartnerCable1;
  return WaitForRp();
}

static void
TestLateRd(void)
{
  /* Include the last sample of the normal fast probe, the first arrival
   * it misses, and the two sides of the cable-only deadline. */
  static const unsigned Arrivals[] = {105U, 106U, 150U, 250U, 405U, 406U};

  for (unsigned Pin = 1U; Pin <= 2U; ++Pin) {
    for (unsigned I = 0; I < sizeof(Arrivals) / sizeof(Arrivals[0]); ++I) {
      uint32_t Start = StartCableProbe(Pin);
      uint32_t Seen = 0U;
      while (Tc.State == UsbTcProbing && Board.NowMs - Start < 1000U) {
        if (Board.NowMs - Start >= Arrivals[I]) {
          Board.Partner = Pin == 1U ? PartnerAma1 : PartnerAma2;
        }
        CHECK(!Board.VconnOns && !Board.PinWrites && !Board.ChargerWrites && !Vbus());
        uint32_t Sample = Board.NowMs;
        Tick();
        if (Tc.Husb.ProbePartner == MTK_HUSB311_TYPEC_PARTNER_VCONN_SINK && !Seen) {
          Seen = Sample;
          CHECK(!Tc.Husb.ProbeStableMs && LastDelay == MTK_HUSB311_TYPEC_SAMPLE_PERIOD_MS);
        }
      }
      CHECK(Tc.Probes == 1U && Tc.RaWaits == 1U && !Tc.LastError && !Tc.Faults);
      if (Arrivals[I] <= 405U) {
        CHECK(Seen && Board.NowMs - LastDelay - Seen >= MTK_HUSB311_TYPEC_ATTACH_DEBOUNCE_MS);
        CHECK(Tc.State == UsbTcSourcing && SourcingVconn(Pin) && Board.VconnOnAt < Board.BoostOnAt);
        CHECK(Tc.RaAttaches == 1U && !Tc.RaTimeouts);
      } else {
        CHECK(!Seen && Tc.State == UsbTcIdle && SinkPresentation() && Charging());
        CHECK(Tc.RaTimeouts == 1U && !Tc.RaAttaches && !Board.VconnOns && !Board.PinWrites);
        CHECK(Board.Tcpc[0x2f] == 7U && LastDelay == USB_TC_IDLE_PROBE_MS);
        CHECK(RunUntil(UsbTcSourcing, 1000U) && Tc.Probes == 2U && SourcingVconn(Pin));
        CHECK(!Tc.RaAttaches);
      }
      CHECK(UsbTcStop(&Tc, 3000U) == 0 && VconnOff() && SinkPresentation() && Charging());
    }
  }

  /* Stopping during the cable-only wait cancels the probe immediately. */
  StartCableProbe(2U);
  Run(200U);
  CHECK(Tc.State == UsbTcProbing && LastDelay == USB_TC_RA_POLL_MS);
  CHECK(UsbTcStop(&Tc, 3000U) == 0 && SinkPresentation() && Charging());
  CHECK(!Board.VconnOns && !Board.PinWrites && Board.Tcpc[0x2f] == 7U);

  /* An interrupted debounce must not energize a cable. */
  StartCableProbe(1U);
  Run(150U);
  Board.Partner = PartnerAma1;
  Run(150U);
  CHECK(Tc.Husb.ProbeStableMs && !Board.VconnOns && !Board.PinWrites);
  Board.Partner = PartnerCable2;
  Tick();
  CHECK(!Board.VconnOns && !Board.ChargerWrites);
  CHECK(UsbTcStop(&Tc, 3000U) == 0 && SinkPresentation() && Charging());
  CHECK(!Board.VconnOns && !Board.PinWrites && Board.Tcpc[0x2f] == 7U);
}

static void
TestRxRetry(void)
{
  /* A read lost during setup is outside the attach retry. */
  Setup();
  CHECK(RunUntil(UsbTcIdle, 100U));
  Board.FailRx = 1U;
  Tick();
  CHECK(!Board.FailRx && !Tc.RxRetries && Tc.State == UsbTcIdle);
  CHECK(!Board.VconnOns && !Board.PinWrites && SinkPresentation());

  /* A single failed read can recover on the same probe. A second
   * failure on a later sample must still abort that probe. */
  StartCableProbe(1U);
  Tick();
  Board.FailRx = 1U;
  Tick();
  CHECK(Tc.RxRetries == 1U && Tc.RxRecovered == 1U && !Tc.LastError);
  CHECK(Tc.State == UsbTcProbing && LastDelay == USB_TC_RA_POLL_MS);
  Board.FailRx = 1U;
  Tick();
  CHECK(RunUntil(UsbTcIdle, 500U) && Tc.RxRetries == 1U && !Tc.Faults);
  CHECK(Tc.LastError == 0x05030c2fU && Tc.LastValue == 0xffffU);
  CHECK(!Board.PinWrites && !Board.ChargerWrites && !Board.VconnOns);
  CHECK(SinkPresentation() && Board.Tcpc[0x2f] == 7U);
  Board.Partner = PartnerAma1;
  WaitForRp();
  Board.FailRx = 1U;
  CHECK(RunUntil(UsbTcSourcing, 1000U) && SourcingVconn(1U));
  CHECK(Tc.RxRetries == 2U && Tc.RxRecovered == 2U && !Tc.RaAttaches);
  CHECK(UsbTcStop(&Tc, 3000U) == 0 && VconnOff() && SinkPresentation());

  /* Successful reads with unexpected values must never be retried. */
  StartCableProbe(1U);
  Board.WrongRx = 1U;
  CHECK(RunUntil(UsbTcIdle, 500U) && !Tc.RxRetries && !Tc.Attaches);
  CHECK(Tc.LastError == 0x05040c2fU && Tc.LastValue == 7U);

  /* An exhausted retry can still cleanly roll back the probe. */
  StartCableProbe(1U);
  Board.FailRx = 2U;
  CHECK(RunUntil(UsbTcIdle, 500U) && !Tc.Faults && Tc.RxRetries == 1U && !Tc.RxRecovered);
  CHECK(Tc.LastError == 0x05030c2fU && Tc.LastValue == 0xffffU);
  CHECK(SinkPresentation() && Board.Tcpc[0x2f] == 7U && !Board.VconnOns && !Board.PinWrites);

  /* A successful transport retry with the wrong RX value is a conflict. */
  StartCableProbe(2U);
  Board.FailRx = Board.WrongRx = 1U;
  CHECK(RunUntil(UsbTcIdle, 500U) && Tc.RxRecovered == 1U);
  CHECK(Tc.LastError == 0x05040c2fU && Tc.LastValue == 7U);
  CHECK(!Board.VconnOns && !Board.PinWrites && !Board.ChargerWrites && SinkPresentation());

  /* Repeated failure through rollback must still quarantine the port. */
  StartCableProbe(1U);
  Tick();
  Board.FailRx = 3U;
  CHECK(RunUntil(UsbTcFaulted, 500U));
  CHECK(Tc.RxRetries == 1U && !Tc.RxRecovered && !Board.FailRx);
  CHECK(Tc.Faults == 1U && Tc.LastError == 0x05080c2fU && Tc.LastValue == 0xffffU);
  CHECK(UsbTcPartner(&Tc) == 0x03000004U && Tc.Port == 0x0a100008U && Tc.Pins == 0x01000202U);
  CHECK(!Board.ChargerWrites && !Board.PinWrites && !Board.VconnOns);
  CHECK(RunUntil(UsbTcIdle, 3000U) && SinkPresentation() && Charging());
  CHECK(Board.Tcpc[0x2f] == 7U && !Tc.Token && !Tc.Attaches);
}

/* USB Power Delivery on the source: contract, Rp 3.0 A, a Hard Reset from
 * the partner with VBUS and VCONN cycled, detach, a sink without PD, a
 * partner that goes quiet (error recovery) and D0 exit while PD runs. */
static void
TestPd(void)
{
  uint32_t BoostOff, Attaches;

  PdIo = 1;

  /* An alternate mode adapter speaking PD 3.0. */
  Setup();
  Board.Partner = PartnerAma1;
  Board.PdRev = 2U;
  CHECK(RunUntil(UsbTcSourcing, 5000));
  CHECK(Tc.PdOn && Tc.Pd.Starts == 1U);
  Run(1500);
  CHECK(Tc.Pd.Contract.Valid && Tc.Pd.Revision == 2U && Board.PdCaps >= 1U &&
        Board.PdAccepts == 1U && Board.PdPsRdys == 1U);
  /* Rp 3.0 A on the Rd pin with the contract, VCONN on the Ra pin, SOP and
   * SOP' reception, one cable probe that no plug answered. */
  CHECK(Board.Tcpc[0x1a] == 0x2dU && Board.VconnPin == 2U && (Board.Tcpc[0x1c] & 0x01U));
  CHECK(Board.Tcpc[0x2f] == 0x23U && Board.PdCableTries >= 1U && Board.PdVdms >= 1U);
  CHECK(Tc.State == UsbTcSourcing && !Tc.Detaches && !Tc.Faults && Vbus());
  /* The partner's Hard Reset: VBUS and VCONN off, vSafe0V, back on, a new
   * contract; the Type-C side keeps the attach. */
  BoostOff = Board.BoostOffAt;
  PdQueue(1U, 5U, 0U, 0U, 0);
  Board.PdNextId = 0U;
  Run(3000);
  CHECK(Tc.Pd.HardResetsReceived == 1U && Board.BoostOffAt != BoostOff && Vbus());
  CHECK(Board.VconnOffs == 1U && Board.VconnOns == 2U && Board.VconnPin == 2U);
  CHECK(Tc.Pd.Contract.Valid && Board.PdAccepts == 2U && Board.PdPsRdys == 2U);
  CHECK(Tc.State == UsbTcSourcing && !Tc.Detaches && Tc.Attaches == 1U && !Tc.Faults);
  CHECK(Tc.VconnOns == 2U && Tc.VconnOffs == 1U);
  /* Detach: PD stops, its alerts are cleared, reception and every field go
   * back, VBUS and VCONN are off. */
  Board.Partner = PartnerNone;
  CHECK(RunUntil(UsbTcIdle, 3000));
  CHECK(!Tc.PdOn && Tc.Pd.State == UsbPdOff && Tc.Detaches == 1U);
  CHECK(SinkPresentation() && Board.Tcpc[0x2f] == 0x07U && !Vbus() && VconnOff());
  CHECK((Board.Tcpc[0x10] & 0x7cU) == 0U && !(Board.Tcpc[0x11] & 0x04U));
  CHECK(Tc.VconnOns == Tc.VconnOffs);

  /* A PD 2.0 sink: Rp 3.0 A as well, revision 2.0 kept. */
  Setup();
  Board.Partner = PartnerSink2;
  Board.PdRev = 1U;
  CHECK(RunUntil(UsbTcSourcing, 5000));
  Run(1500);
  CHECK(Tc.Pd.Contract.Valid && Tc.Pd.Revision == 1U && Board.Tcpc[0x1a] == 0x25U);
  CHECK(Board.Tcpc[0x2f] == 0x21U && (Board.Tcpc[0x19] & 0x01U) == 0x01U);
  /* D0 exit while PD runs: everything back within the budget. */
  CHECK(UsbTcStop(&Tc, 3000) == 0 && SinkPresentation() && !Vbus() && !Tc.PdOn);
  CHECK(Board.Tcpc[0x2f] == 0x07U && !(Board.Tcpc[0x19] & 0x01U));

  /* A sink without PD: the stock number of Source_Capabilities, then
   * Type-C only, with VBUS and the default Rp kept. */
  Setup();
  Board.Partner = PartnerSink1;
  CHECK(RunUntil(UsbTcSourcing, 5000));
  Run(10000);
  CHECK(Tc.Pd.State == UsbPdSrcDisabled && Tc.Pd.CapsSent >= 50U && !Tc.Pd.HardResetsSent);
  CHECK(Tc.State == UsbTcSourcing && Vbus() && Board.Tcpc[0x1a] == 0x05U && !Tc.Detaches);

  /* A partner that goes quiet after its contract: Hard Resets, then the
   * stock error recovery, which lets the port go and attaches again. */
  Setup();
  Board.Partner = PartnerSink1;
  Board.PdRev = 2U;
  CHECK(RunUntil(UsbTcSourcing, 5000));
  Run(1500);
  CHECK(Tc.Pd.Contract.Valid);
  Attaches = Tc.Attaches;
  /* Its Get_Source_Cap is the last thing it sends; the answer fails. */
  Board.PdMute = 1U;
  PdQueue(1U, 0U, 7U, 0U, 0);
  Run(40000);
  CHECK(Tc.PdRecoveries >= 1U && (Tc.LastError >> 24) == UsbTcAtPd);
  CHECK(Tc.Pd.HardResetsSent >= 3U && Tc.Attaches > Attaches && Tc.Detaches == 0U);
  CHECK(UsbTcStop(&Tc, 3000) == 0 && SinkPresentation() && !Vbus());

  CHECK(!Board.ChargerWrites && !Board.PinWrites);
  PdIo = 0;
}

static void
TestOwnedAccessories(void)
{
  MTK_CHARGER_INPUT Input;

  PdIo = 1;
  Setup();
  Board.Partner = PartnerAudio;
  Board.ExternalVbus = 1U;
  CHECK(RunUntil(UsbTcAccessory, USB_TC_IDLE_PROBE_MS + 1000U));
  UsbTcInput(&Tc, &Input);
  CHECK(Input.Kind == MtkChargerInputVbusOnly && Input.VoltageMv == 5000U);
  CHECK(Input.Flags == MTK_CHARGER_INPUT_DATA_ACTIVE);
  CHECK(Owner.Sample.State == MtkChargerVbusOff && Vbus() && !Tc.PdOn);
  CHECK(!Board.ChargerWrites && !Board.PinWrites && !Board.PdTransmits);
  CHECK(UsbTcStop(&Tc, 3000U) == 0 && SinkPresentation());

  Setup();
  Board.Partner = PartnerDebug;
  CHECK(RunUntil(UsbTcSourcing, USB_TC_IDLE_PROBE_MS + 1000U));
  CHECK(Owner.Sample.State == MtkChargerVbusOn && Vbus() && !Tc.PdOn);
  CHECK(!Board.ChargerWrites && !Board.PinWrites && !Board.PdTransmits);
  CHECK(UsbTcStop(&Tc, 3000U) == 0 && SinkPresentation() && !Vbus());
  CHECK(Owner.Sample.State == MtkChargerVbusOff);

  /* Clear a non-default Rp left by a prior PD source without adopting it. */
  Setup();
  Board.Tcpc[0x1a] = 0x25U;
  CHECK(RunUntil(UsbTcIdle, 1000U) && SinkPresentation());
  CHECK(!Vbus() && !Board.ChargerWrites && !Board.PinWrites);
  PdIo = 0;
}

int
main(void)
{
  TestHotplug();
  TestInherited();
  TestFaults();
  TestPowerUp();
  TestVconn();
  TestLateRd();
  TestRxRetry();
  TestAccessories();
  TestOwnedAccessories();
  TestPd();
  printf("USB-C source host test: %u checks passed (hot-plug, inherited source, "
         "charger, boost overload, bus faults, TCPC start-up, VCONN partners, "
         "late Rd, RX retry, audio and debug accessories, USB PD)\n", Checks);
  return 0;
}
