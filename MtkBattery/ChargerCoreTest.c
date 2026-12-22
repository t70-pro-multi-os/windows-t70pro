/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host test of the SC89890H charging policy against a register model. */
#include "ChargerCore.h"
#include <stdio.h>
#include <string.h>

static unsigned Checks;
#define CHECK(Condition) do { \
  ++Checks; \
  if (!(Condition)) { \
    fprintf(stderr, "charger core check failed at line %d: %s\n", __LINE__, #Condition); \
    return __LINE__; \
  } \
} while (0)

typedef struct {
  uint8_t Regs[MTK_CHARGER_CORE_REGISTERS];
  uint8_t Pin;
  unsigned Writes;
  unsigned Kicks;
  unsigned PinWrites;
  int FailPin;
  int FailReads;
  int StuckRegister;     /* writes to it are ignored, -1 none */
  int FailDetection, TimeoutDetection, FrozenClock;
  unsigned DetectionDelays, LastStatusLag;
  int Bc12Polls;         /* reads of REG02 until detection completes */
  uint8_t Bc12Result;    /* VBUS_STAT the detection reports */
  unsigned Bc12Starts;
  unsigned AdcStarts;
  int DetachOnWrite;
  uint8_t Private[0x100]; /* REG 0x15 and above: zero and read-only while locked */
  uint8_t Unlocked, KeyIndex;
  unsigned PrivateWrites, LockedWrites;
  uint64_t Now;
} CHIP;

static int ChipRead(void *Context, uint8_t Register, uint8_t *Value) {
  CHIP *C = Context;
  if (C->FailReads) return 1;
  if (Register >= MTK_CHARGER_CORE_REGISTERS) {
    *Value = Register == 0x7DU ? C->Unlocked : C->Unlocked ? C->Private[Register] : 0;
    return 0;
  }
  if (Register == 0x02U && (C->Regs[2] & 0x02U) && C->Bc12Polls > 0 && --C->Bc12Polls == 0) {
    C->Regs[2] &= (uint8_t)~0x02U;
    C->Regs[0x0B] = (uint8_t)((C->Bc12Result << 5) | 0x04U | (C->Regs[0x0B] & 0x18U));
  }
  if (Register == 0x0BU && C->Bc12Starts && !C->Bc12Polls) {
    C->Now += C->LastStatusLag;
    C->LastStatusLag = 0;
  }
  *Value = C->Regs[Register];
  return 0;
}
static int ChipWrite(void *Context, uint8_t Register, uint8_t Value) {
  static const uint8_t Key[] = { 0x48U, 0x54U, 0x53U, 0x38U };
  CHIP *C = Context;
  if (Register == 0x7DU) {
    C->KeyIndex = Value == Key[C->KeyIndex] ? C->KeyIndex + 1U : 0U;
    if (C->KeyIndex == sizeof(Key)) {
      C->KeyIndex = 0;
      C->Unlocked = !C->Unlocked;
    }
    return 0;
  }
  if (Register >= MTK_CHARGER_CORE_REGISTERS) {
    if (!C->Unlocked) C->LockedWrites++;
    else { C->Private[Register] = Value; C->PrivateWrites++; }
    return 0;
  }
  C->Writes++;
  if ((int)Register == C->StuckRegister) return 0;
  if (C->DetachOnWrite) {
    C->Regs[0x0B] = 0;
    C->Regs[0x11] = 0;
  }
  if (Register == 0x03U && (Value & 0x40U)) { C->Kicks++; Value &= (uint8_t)~0x40U; }
  if (Register == 0x02U) {
    if (Value & 0x02U) {
      C->Bc12Starts++;
      C->Bc12Polls = C->TimeoutDetection ? 0 : 4;
    }
    if (Value & 0x80U) C->AdcStarts++;
    /* An in-flight detection only clears as a hardware completion. */
    Value |= C->Regs[2] & 0x02U;
  }
  C->Regs[Register] = Value;
  return 0;
}
static int ChipPin(void *Context, uint8_t Value) {
  CHIP *C = Context;
  if (C->FailPin) return 1;
  C->Pin = Value; C->PinWrites++; return 0;
}
static int ChipDelay(void *Context, uint32_t Ms) {
  CHIP *C = Context;
  /* Guard a broken implementation so the frozen-clock test also terminates. */
  if (Ms == 50 && ++C->DetectionDelays > 40 && C->FrozenClock) return 1;
  if (!C->FrozenClock) C->Now += Ms;
  return C->FailDetection;
}
static uint64_t ChipNow(void *Context) { return ((CHIP *)Context)->Now; }

static void ChipReset(CHIP *C) {
  memset(C, 0, sizeof(*C));
  C->StuckRegister = -1;
  C->Pin = 0;
  /* Power-on defaults that matter here; part code 4 (SC89890H). */
  C->Regs[0x00] = 0x08; C->Regs[0x02] = 0x3D; C->Regs[0x03] = 0x1A; C->Regs[0x04] = 0x20;
  C->Regs[0x05] = 0x13; C->Regs[0x06] = 0x5E; C->Regs[0x07] = 0x9D; C->Regs[0x08] = 0x03;
  C->Regs[0x0A] = 0x73; C->Regs[0x0D] = 0x12; C->Regs[0x0E] = 0x50; C->Regs[0x0F] = 0x50;
  C->Regs[0x14] = 0x20;
  C->Private[0x82] = 0x43; C->Private[0x85] = 0x51;
}
static void Plug(CHIP *C, unsigned VbusMv) {
  C->Regs[0x0B] = (uint8_t)((C->Regs[0x0B] & 0x18U) | 0x04U);
  C->Regs[0x11] = (uint8_t)(0x80U | ((VbusMv - 2600U) / 100U));
}
static void Unplug(CHIP *C) { C->Regs[0x0B] &= 0x18U; C->Regs[0x11] = 0; }
static unsigned InputMa(const CHIP *C) { return 100U + 50U * (C->Regs[0] & 0x3FU); }
static unsigned ChargeMa(const CHIP *C) { return 60U * (C->Regs[4] & 0x7FU); }
static unsigned CvMv(const CHIP *C) { return 3840U + 16U * (C->Regs[6] >> 2); }
static unsigned VindpmMv(const CHIP *C) { return 2600U + 100U * (C->Regs[0x0D] & 0x7FU); }

static MTK_CHARGER_CORE_INPUTS Typec(uint8_t Kind, uint8_t Rp, uint8_t Flags) {
  MTK_CHARGER_CORE_INPUTS I;
  memset(&I, 0, sizeof(I));
  I.TemperatureDeciC = 250; I.TemperatureValid = 1;
  I.BatteryVoltageMv = 4200; I.BatteryVoltageValid = 1;
  I.UiPercent = 50;
  I.InputValid = 1;
  I.Input.Size = sizeof(I.Input);
  I.Input.Kind = Kind; I.Input.Rp = Rp; I.Input.Flags = Flags;
  I.Input.VoltageMv = 5000; I.Input.CurrentMa = Rp == MtkChargerRp3000 ? 3000 :
                                                 Rp == MtkChargerRp1500 ? 1500 : 500;
  return I;
}

static int TestDataLines(void) {
  MTK_CHARGER_CORE Core;
  CHIP Chip;
  MTK_CHARGER_CORE_IO Io = {&Chip, ChipRead, ChipWrite, ChipPin, ChipDelay, ChipNow};

  ChipReset(&Chip);
  MtkChargerCoreInitialize(&Core);
  Plug(&Chip, 5000);
  Chip.Regs[0x0B] |= 0x20U; /* SDP, source detection completed */
  Chip.Regs[1] = 0xA9U;
  Chip.Regs[2] = 0xBDU;
  Chip.Regs[3] = 0xDAU;
  CHECK(MtkChargerCorePrepareDataLines(&Core, &Io) == MtkChargerCoreOk);
  CHECK(Chip.Regs[1] == 1 && Chip.Regs[2] == 0x34U && Chip.Regs[3] == 0x1AU);
  CHECK(Chip.Writes == 3 && !Chip.PinWrites && !Chip.Kicks && !Chip.Bc12Starts && !Chip.AdcStarts);
  CHECK(MtkChargerCorePrepareDataLines(&Core, &Io) == MtkChargerCoreOk && Chip.Writes == 3);

  for (unsigned Case = 0; Case < 6; ++Case) {
    ChipReset(&Chip);
    MtkChargerCoreInitialize(&Core);
    Plug(&Chip, 5000);
    switch (Case) {
    case 0: Chip.Regs[0x0B] = 0; break;          /* VBUS comparator only */
    case 1: Chip.Regs[0x0B] |= 3U << 5; break;  /* DCP owns DSEL */
    case 2: Chip.Regs[0x0B] |= 4U << 5; break;  /* HVDCP owns DSEL */
    case 3: Chip.Regs[0x0B] |= 7U << 5; break;  /* source mode */
    case 4: Chip.Regs[3] |= 0x20U; break;       /* boost request */
    case 5: Chip.Regs[2] |= 0x02U; break;       /* ongoing forced detection */
    }
    CHECK(MtkChargerCorePrepareDataLines(&Core, &Io) == MtkChargerCoreDataNotReady);
    CHECK(!Chip.Writes && !Chip.PinWrites);
  }

  ChipReset(&Chip);
  Plug(&Chip, 5000);
  Chip.Regs[0x14] = 0;
  CHECK(MtkChargerCorePrepareDataLines(&Core, &Io) == MtkChargerCoreUnsupported && !Chip.Writes);
  Chip.Regs[0x14] = 0x20;
  Chip.FailReads = 1;
  CHECK(MtkChargerCorePrepareDataLines(&Core, &Io) == MtkChargerCoreIoError && !Chip.Writes);
  Chip.FailReads = 0;
  Chip.StuckRegister = 2;
  CHECK(MtkChargerCorePrepareDataLines(&Core, &Io) == MtkChargerCoreVerifyError);
  Chip.StuckRegister = -1;
  Chip.DetachOnWrite = 1;
  CHECK(MtkChargerCorePrepareDataLines(&Core, &Io) == MtkChargerCoreDataNotReady);

  /* Normal charge programming cannot retrigger sampled REG02 commands. */
  ChipReset(&Chip);
  MtkChargerCoreInitialize(&Core);
  Plug(&Chip, 5000);
  Chip.Regs[2] |= 0x82U;
  MTK_CHARGER_CORE_INPUTS In =
    Typec(MtkChargerInputTypec, MtkChargerRpDefault, MTK_CHARGER_INPUT_DATA_ACTIVE);
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk);
  CHECK(!Chip.Bc12Starts && !Chip.AdcStarts && (Chip.Regs[2] & 0x5BU) == 0x42U);
  CHECK(InputMa(&Chip) == 500 && !Core.Bc12Runs);
  return 0;
}

static int TestUnownedBoost(void)
{
  MTK_CHARGER_CORE Core;
  CHIP Chip;
  MTK_CHARGER_CORE_IO Io = {&Chip, ChipRead, ChipWrite, ChipPin, ChipDelay, ChipNow};
  const MTK_CHARGER_CORE_INPUTS In =
    Typec(MtkChargerInputTypec, MtkChargerRpDefault, MTK_CHARGER_INPUT_DATA_ACTIVE);

  for (unsigned SourceStatus = 0; SourceStatus < 2; ++SourceStatus) {
    ChipReset(&Chip);
    MtkChargerCoreInitialize(&Core);
    Plug(&Chip, 5000);
    Chip.Pin = 1;
    if (SourceStatus) Chip.Regs[0x0B] = 0xE0U;
    else Chip.Regs[0x03] |= 0x20U;

    /* Only the power-on watchdog (40 s) goes off: it would end the boost. */
    CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreBoostUnowned);
    CHECK(Chip.Writes == 1 && Chip.Regs[7] == 0x8DU);
    CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreBoostUnowned);
    CHECK(Chip.Writes == 1 && !Chip.PinWrites && !Chip.Kicks && Chip.Pin == 1);
    CHECK(Core.State == MtkChargerCoreBoosting && !Core.HaveTarget && !Core.VbusPresent);
    CHECK(MtkChargerCoreSuspendInput(&Core, &Io) == MtkChargerCoreBoostUnowned);
    CHECK(Chip.Writes == 1 && !Core.SinkIsolationOwned);

    Chip.Regs[0x03] &= (uint8_t)~0x20U;
    Plug(&Chip, 5000);
    CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk);
    CHECK(Core.VbusPresent && Chip.Pin == 0 && !Chip.Kicks);
  }
  return 0;
}

int main(void) {
  MTK_CHARGER_CORE Core;
  MTK_CHARGER_CORE_INPUTS In;
  MTK_CHARGER_CORE_TARGET T;
  CHIP Chip;
  MTK_CHARGER_CORE_IO Io = {&Chip, ChipRead, ChipWrite, ChipPin, ChipDelay, ChipNow};
  unsigned Writes;

  CHECK(TestDataLines() == 0);
  CHECK(TestUnownedBoost() == 0);

  /* The first poll can enable continuous conversion. It must not use
   * the value left in REG0F before that write as a current VSYS sample. */
  ChipReset(&Chip);
  MtkChargerCoreInitialize(&Core);
  Plug(&Chip, 5000);
  In = Typec(MtkChargerInputTypec, MtkChargerRpDefault, MTK_CHARGER_INPUT_DATA_ACTIVE);
  CHECK(!(Chip.Regs[2] & 0x40) && Chip.Regs[0x0f] == 0x50);
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk);
  CHECK((Chip.Regs[2] & 0x40) && Core.VsysMv == 0);
  Chip.Regs[0x0f] = 0x40;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk && Core.VsysMv == 0);
  Chip.Now += MTK_BATTERY_TIMER_TICK_MS - 1;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk && Core.VsysMv == 0);
  Chip.Now++;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk && Core.VsysMv == 3584);
  Chip.Regs[2] &= (uint8_t)~0x40U;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk && Core.VsysMv == 0);
  Chip.Now = 1; /* a backward clock cannot expire the hold */
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk && Core.VsysMv == 0);
  Chip.Now += MTK_BATTERY_TIMER_TICK_MS;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk && Core.VsysMv == 3584);

  /* Four 50 ms polls plus the last status transfer. Accept the deadline
   * itself, but never classify a result delivered one millisecond late. */
  for (unsigned Lag = 700; Lag <= 701; Lag++) {
    ChipReset(&Chip);
    MtkChargerCoreInitialize(&Core);
    Plug(&Chip, 5000);
    In = Typec(MtkChargerInputTypec, MtkChargerRpDefault, 0);
    Chip.Bc12Result = 3;
    Chip.LastStatusLag = Lag;
    CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk);
    CHECK(Chip.DetectionDelays == 4 && !Chip.LastStatusLag);
    CHECK(Core.Bc12Done == (Lag == 700));
    CHECK(InputMa(&Chip) == (Lag == 700 ? 2050U : 500U));
    if (Lag == 701) {
      CHECK(!Core.Bc12UnknownResults && Core.Bc12 == MtkChargerBc12Unknown);
      CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk);
      CHECK(Core.Bc12Done && Chip.Bc12Starts == 2);
    }
  }
  ChipReset(&Chip);
  MtkChargerCoreInitialize(&Core);
  Plug(&Chip, 5000);
  In = Typec(MtkChargerInputTypec, MtkChargerRpDefault, 0);
  Chip.FrozenClock = Chip.TimeoutDetection = 1;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk);
  CHECK(Chip.DetectionDelays == 18 && !Core.Bc12Done && !Core.Bc12UnknownResults);
  CHECK(Chip.Bc12Starts == 1 && InputMa(&Chip) == 500);
  /* Detection errors must not become the stock completed-unknown fallback. */
  for (unsigned Failure = 0; Failure < 5; ++Failure) {
    ChipReset(&Chip);
    MtkChargerCoreInitialize(&Core);
    Plug(&Chip, 5000);
    In = Typec(MtkChargerInputTypec, MtkChargerRpDefault, 0);
    Chip.FailDetection = Failure == 0;
    Chip.TimeoutDetection = Failure == 1;
    Chip.Bc12Result = Failure == 2 ? 0 : Failure == 3 ? 7 : 5;
    if (Failure == 4) Chip.FailDetection = 1;
    if (Failure == 3) {
      /* VBUS_STAT changed to OTG during BC1.2. No charger writes follow
       * the watchdog and the two detection writes once source evidence arrives. */
      CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreBoostUnowned);
      CHECK(!Core.Bc12Done && Core.Bc12Runs == 1 && !Core.VbusPresent);
      CHECK(Chip.Writes == 3 && !Chip.PinWrites && !Chip.Kicks);
      CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreBoostUnowned);
      CHECK(Chip.Writes == 3 && !Chip.PinWrites && !Chip.Kicks && Core.Bc12Runs == 1);
      continue;
    }
    for (unsigned Poll = 0; Poll < 4; ++Poll) {
      CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk);
      CHECK(!Core.Bc12Done && InputMa(&Chip) == 500 && ChargeMa(&Chip) == 480);
      CHECK(Core.VbusPresent);
      CHECK(VindpmMv(&Chip) == 4600 && Core.Bc12Attempts <= 2);
      if (Failure == 4) Chip.FailDetection = 0;
    }
    /* The source stays at the USB default until it is plugged in again. A
     * pending trigger forbids a second run. */
    CHECK(Core.Bc12Runs == (Failure == 1 ? 1U : 2U));
    if (Failure == 1) continue;
    Chip.FailDetection = 0;
    Chip.Bc12Result = 2;
    Chip.Now += 3600000;
    CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk && !Core.Bc12Done);
    Unplug(&Chip);
    CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk && Core.Bc12Runs == 2);
    Plug(&Chip, 5000);
    CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk && Core.Bc12Runs == 3);
    CHECK(Core.Bc12Done && Core.Bc12 == MtkChargerBc12Cdp && InputMa(&Chip) == 1500);
  }

  /* The stock private settings: once per insertion, locked again after. */
  for (unsigned Inherited = 0; Inherited < 2; ++Inherited) {
    ChipReset(&Chip);
    MtkChargerCoreInitialize(&Core);
    Chip.Unlocked = (uint8_t)Inherited;
    In = Typec(MtkChargerInputTypec, MtkChargerRpDefault, MTK_CHARGER_INPUT_DATA_ACTIVE);
    CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk && !Chip.PrivateWrites);
    Plug(&Chip, 5000);
    CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk);
    CHECK(Chip.Private[0x88] == 0xF9 && Chip.Private[0x82] == 0x40 && Chip.Private[0x85] == 0x57);
    CHECK(!Chip.Unlocked && !Chip.KeyIndex && !Chip.LockedWrites && Chip.PrivateWrites == 3);
    CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk);
    Unplug(&Chip);
    CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk);
    Plug(&Chip, 5000);
    CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk);
    CHECK(!Chip.Unlocked && !Chip.LockedWrites && Chip.PrivateWrites == 3);
  }
  In = Typec(MtkChargerInputTypec, MtkChargerRpDefault, 0);
  /* Retry once after a failed start. Reset and detach can arrive with VBUS high. */
  ChipReset(&Chip);
  MtkChargerCoreInitialize(&Core);
  Plug(&Chip, 5000);
  Chip.FailDetection = 1;
  Chip.Bc12Result = 3;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk && InputMa(&Chip) == 500);
  Chip.FailDetection = 0;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk && InputMa(&Chip) == 2050);
  CHECK(Chip.Bc12Starts == 1 && Core.Bc12Done);
  In.Input.Kind = MtkChargerInputNone;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk && !Core.Bc12Done);
  In = Typec(MtkChargerInputTypec, MtkChargerRpDefault, 0);
  In.Input.Bc12 = MtkChargerBc12Sdp;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk && InputMa(&Chip) == 500);
  In.Input.Bc12 = MtkChargerBc12Unknown;
  In.Input.Flags = MTK_CHARGER_INPUT_HARD_RESET;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk && Chip.Bc12Starts == 1);
  CHECK(Core.Target.Limits & MTK_CHARGER_LIMIT_HARD_RESET);
  In = Typec(MtkChargerInputTypec, MtkChargerRp3000, MTK_CHARGER_INPUT_DATA_ACTIVE);
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk && InputMa(&Chip) == 3000);
  In = Typec(MtkChargerInputPdFixed, MtkChargerRpDefault, MTK_CHARGER_INPUT_REQUESTING);
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk && InputMa(&Chip) == 500);
  CHECK(!(Core.Target.Limits & MTK_CHARGER_LIMIT_HELD));

  /* A failed register snapshot can hide removal, even if VBUS is high
   * on both valid samples and the new port client owns the data lines. */
  In = Typec(MtkChargerInputTypec, MtkChargerRpDefault, 0);
  Chip.Bc12Result = 2;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk && Core.Bc12Done);
  CHECK(InputMa(&Chip) == 1500);
  Chip.FailReads = 1;
  Writes = Chip.Writes;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreIoError && Chip.Writes == Writes);
  CHECK(!Core.HaveTarget && !Core.Bc12Done);
  Chip.FailReads = 0;
  Plug(&Chip, 5000);
  In.Input.Flags = MTK_CHARGER_INPUT_DATA_ACTIVE;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk && InputMa(&Chip) == 500);

  /* A contract transition keeps the charge baseline. A battery
   * temperature stop is released by a valid in-range reading. */
  ChipReset(&Chip);
  MtkChargerCoreInitialize(&Core);
  Plug(&Chip, 9000);
  In = Typec(MtkChargerInputPdFixed, MtkChargerRpDefault, MTK_CHARGER_INPUT_DATA_ACTIVE);
  In.Input.VoltageMv = 9000;
  In.Input.CurrentMa = 2000;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk && ChargeMa(&Chip) == 3600);
  In.Input.Flags |= MTK_CHARGER_INPUT_REQUESTING;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk);
  CHECK(InputMa(&Chip) == 2000 && VindpmMv(&Chip) == 7800 && ChargeMa(&Chip) == 3600 && !Chip.Pin);
  In.TemperatureDeciC = 600;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk && Chip.Pin && Core.TemperatureStop);
  In.TemperatureDeciC = 250;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk && !Chip.Pin && ChargeMa(&Chip) == 3600);

  /* The vendor's charger-cooler on the board thermistor: 2.5 A (2460 mA in
   * 60 mA steps) from 67 C, no charge and the lowest input from 82 C, each until
   * 2 C below. A failed reading changes nothing. */
  {
    static const struct { int32_t MilliC; uint8_t Valid; uint16_t Charge, Input; } Board[] = {
      { 66999, 1, 3600, 2000 }, { 67000, 1, 2460, 2000 }, { 65000, 1, 2460, 2000 }, { 64999, 1, 3600, 2000 },
      { 81999, 1, 2460, 2000 }, { 82000, 1, 0, 100 }, { 25000, 0, 0, 100 }, { 80000, 1, 0, 100 },
      { 79999, 1, 2460, 2000 }, { 25000, 0, 2460, 2000 }, { 25000, 1, 3600, 2000 }, { 90000, 1, 0, 100 },
      { 25000, 1, 3600, 2000 }
    };
    for (unsigned Index = 0; Index < sizeof(Board) / sizeof(Board[0]); ++Index) {
      In.BoardMilliC = Board[Index].MilliC;
      In.BoardValid = Board[Index].Valid;
      CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk && InputMa(&Chip) == Board[Index].Input);
      CHECK(Chip.Pin == !Board[Index].Charge && Core.Target.ChargeEnable == !!Board[Index].Charge);
      CHECK(!Board[Index].Charge || ChargeMa(&Chip) == Board[Index].Charge);
      CHECK(!(Core.Target.Limits & MTK_CHARGER_LIMIT_BOARD) == (Board[Index].Charge == 3600));
      CHECK(VindpmMv(&Chip) == 7800);
    }
    /* A smaller charge current stays. */
    In.BoardMilliC = 70000;
    In.UiPercent = 95;
    In.Input.Flags &= (uint8_t)~MTK_CHARGER_INPUT_REQUESTING;
    CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk && ChargeMa(&Chip) == 2040);
  }

  /* GPIO failure while the chip still permits charging: try the
   * independent CHG_CFG stop and surface a failed readback. */
  for (unsigned Stuck = 0; Stuck < 2; ++Stuck) {
    ChipReset(&Chip);
    MtkChargerCoreInitialize(&Core);
    Plug(&Chip, 5000);
    In = Typec(MtkChargerInputTypec, MtkChargerRpDefault, MTK_CHARGER_INPUT_DATA_ACTIVE);
    In.TemperatureDeciC = 600;
    Chip.FailPin = 1;
    Chip.StuckRegister = Stuck ? 3 : -1;
    CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreIoError);
    CHECK(Chip.Writes == 2 && Chip.Kicks == 0 && !Core.HaveTarget); /* REG07 TWD, REG03 */
    CHECK(Chip.Regs[3] == (Stuck ? 0x1a : 0x0a) && Core.VerifyFailures == Stuck);
    Chip.StuckRegister = -1;
    Chip.FailPin = 0;
    CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk && Chip.Pin == 1);
    CHECK(Core.TemperatureStop && !Core.Target.ChargeEnable);
  }

  /* A part that is not an SC89890H is never written. */
  ChipReset(&Chip); Chip.Regs[0x14] = 0x08;
  MtkChargerCoreInitialize(&Core);
  In = Typec(MtkChargerInputNone, MtkChargerRpNone, 0);
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreUnsupported);
  CHECK(Chip.Writes == 0 && Chip.PinWrites == 0 && Core.State == MtkChargerCoreFault);
  /* A bus failure writes nothing and does not kick. */
  ChipReset(&Chip); Chip.FailReads = 1;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreIoError);
  CHECK(Chip.Writes == 0 && Chip.Kicks == 0);

  /* Unplugged: stock init values, 100 mA input and watchdog off. */
  ChipReset(&Chip);
  MtkChargerCoreInitialize(&Core);
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk);
  CHECK(Core.State == MtkChargerCoreOffline && !Chip.Kicks);
  CHECK(InputMa(&Chip) == 100 && CvMv(&Chip) == 4400 && VindpmMv(&Chip) == 4600);
  CHECK((Chip.Regs[0] & 0xC0U) == 0 && (Chip.Regs[0x0D] & 0x80U));
  CHECK(Chip.Regs[0x05] == 0x33 && (Chip.Regs[0x06] & 3U) == 2U);
  CHECK((Chip.Regs[0x07] & 0xFEU) == 0x84 && (Chip.Regs[0x07] & 1U) == 1U);
  CHECK((Chip.Regs[0x08] & 0xFCU) == 0 && (Chip.Regs[0x08] & 3U) == 3U);
  CHECK((Chip.Regs[0x02] & 0x59U) == 0x40 && (Chip.Regs[0x02] & 0xA6U) == 0x24U);
  CHECK((Chip.Regs[0x03] & 0x1FU) == 0x1A && Chip.Pin == 0);
  CHECK(Chip.Regs[0x0A] == 0x73);
  Writes = Chip.Writes;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk);
  CHECK(Chip.Writes == Writes && !Chip.Kicks);

  /* A power-good input with CHG_STAT zero is online but not charging. */
  Plug(&Chip, 5000);
  In = Typec(MtkChargerInputVbusOnly, MtkChargerRpNone, MTK_CHARGER_INPUT_DATA_ACTIVE);
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk);
  CHECK(Core.State == MtkChargerCoreNotCharging);
  Chip.Regs[0x0B] |= 0x10U; /* fast charge */
  /* DCP found by the chip's BC1.2 with idle data lines: 2050 / 2040 mA. */
  Plug(&Chip, 5000); Chip.Bc12Result = 3;
  In = Typec(MtkChargerInputTypec, MtkChargerRpDefault, 0);
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk);
  CHECK(Chip.Bc12Starts == 1 && Core.Bc12 == MtkChargerBc12Dcp);
  CHECK(InputMa(&Chip) == 2050 && ChargeMa(&Chip) == 2040 && Core.State == MtkChargerCoreCharging);
  CHECK(VindpmMv(&Chip) == 4600 && (Chip.Regs[0x02] & 0x02U) == 0);
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk && Chip.Bc12Starts == 1);
  /* Dynamic input voltage limit from the battery voltage. */
  In.BatteryVoltageMv = 3800;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk && VindpmMv(&Chip) == 4200);
  In.BatteryVoltageMv = 4000;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk && VindpmMv(&Chip) == 4400);
  In.BatteryVoltageMv = 4200;
  /* Charge termination. */
  Chip.Regs[0x0B] |= 0x18U;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk && Core.State == MtkChargerCoreDone);
  Chip.Regs[0x0B] &= (uint8_t)~0x18U;

  /* Unplug and replug: unknown twice, then the DCP limits, as stock. */
  Unplug(&Chip);
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk && InputMa(&Chip) == 100);
  Plug(&Chip, 5000); Chip.Bc12Result = 5;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk);
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk);
  CHECK(Chip.Bc12Starts == 3 && Core.Bc12Done && Core.Bc12 == MtkChargerBc12Unknown);
  CHECK(InputMa(&Chip) == 2050 && ChargeMa(&Chip) == 2040);
  CHECK((Core.Target.Limits & (MTK_CHARGER_LIMIT_UNKNOWN_SOURCE | MTK_CHARGER_LIMIT_BC12)) ==
        (MTK_CHARGER_LIMIT_UNKNOWN_SOURCE | MTK_CHARGER_LIMIT_BC12));
  /* Non-standard adapters get the DCP limits as well. */
  Unplug(&Chip);
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk);
  Plug(&Chip, 5000); Chip.Bc12Result = 6;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk && Core.Bc12 == MtkChargerBc12NonStandard);
  CHECK(InputMa(&Chip) == 2050 && ChargeMa(&Chip) == 2040);
  /* Rp 3000 at 5 V lifts a non-SDP/CDP source to 3 A, Rp 1500 to 1.5 A / 2 A. */
  In = Typec(MtkChargerInputTypec, MtkChargerRp3000, 0);
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk);
  CHECK(InputMa(&Chip) == 3000 && ChargeMa(&Chip) == 3000);
  In = Typec(MtkChargerInputTypec, MtkChargerRp1500, 0);
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk);
  CHECK(InputMa(&Chip) == 1500 && ChargeMa(&Chip) == 1980);

  /* The host has D+/D-: no detection. The type VBUS_STAT holds counts, but an
   * unknown adapter (5) only once the detection was repeated. An advertised
   * current replaces the DCP and USB default limits, not those of SDP and CDP
   * (is_typec_adapter). */
  Unplug(&Chip);
  In = Typec(MtkChargerInputTypec, MtkChargerRpDefault, MTK_CHARGER_INPUT_DATA_ACTIVE);
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk);
  Plug(&Chip, 5000); Chip.Bc12Result = 1;
  static const struct { uint8_t Stat; uint16_t Default, Rp1500, Charge1500, Rp3000, Charge3000; } Host[] = {
    { 0, 500, 1500, 1980, 3000, 3000 }, { 5, 500, 1500, 1980, 3000, 3000 },
    { 3, 2050, 1500, 1980, 3000, 3000 }, { 4, 2050, 1500, 1980, 3000, 3000 },
    { 6, 2050, 1500, 1980, 3000, 3000 }, { 1, 500, 500, 480, 500, 480 }, { 2, 1500, 1500, 1500, 1500, 1500 }
  };
  for (unsigned Index = 0; Index < sizeof(Host) / sizeof(Host[0]); ++Index) {
    Chip.Regs[0x0B] = (uint8_t)((Chip.Regs[0x0B] & 0x1FU) | (Host[Index].Stat << 5));
    In.Input.Rp = MtkChargerRpDefault;
    CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk && InputMa(&Chip) == Host[Index].Default);
    CHECK(Chip.Bc12Starts == 4 && Core.Bc12 == MtkChargerBc12Unknown && VindpmMv(&Chip) == 4600);
    CHECK(!(Core.Target.Limits & MTK_CHARGER_LIMIT_UNKNOWN_SOURCE) == (Host[Index].Stat - 1U < 4U));
    In.Input.Rp = MtkChargerRp1500;
    CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk);
    CHECK(InputMa(&Chip) == Host[Index].Rp1500 && ChargeMa(&Chip) == Host[Index].Charge1500);
    In.Input.Rp = MtkChargerRp3000;
    CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk);
    CHECK(InputMa(&Chip) == Host[Index].Rp3000 && ChargeMa(&Chip) == Host[Index].Charge3000);
  }
  Plug(&Chip, 5000);
  In.InputValid = 0;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk && InputMa(&Chip) == 500);
  CHECK(Chip.Bc12Starts == 4 && (Core.Target.Limits & MTK_CHARGER_LIMIT_UNKNOWN_SOURCE));
  /* A BC1.2 result from the port client wins: SDP stays at 500 mA. */
  In = Typec(MtkChargerInputTypec, MtkChargerRpDefault, MTK_CHARGER_INPUT_DATA_ACTIVE);
  In.Input.Bc12 = MtkChargerBc12Sdp;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk && InputMa(&Chip) == 500);
  CHECK(Chip.Bc12Starts == 4);

  /* PD 9 V 2 A: input 2 A, charge 3.6 A, MIVR 7.8 V; from 90 % the basic
   * limits with the dynamic MIVR on the same contract. */
  In = Typec(MtkChargerInputPdFixed, MtkChargerRp3000, MTK_CHARGER_INPUT_DATA_ACTIVE);
  In.Input.VoltageMv = 9000; In.Input.CurrentMa = 2000;
  Plug(&Chip, 9000);
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk);
  CHECK(InputMa(&Chip) == 2000 && ChargeMa(&Chip) == 3600 && VindpmMv(&Chip) == 7800);
  In.UiPercent = 90;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk);
  CHECK(InputMa(&Chip) == 2000 && ChargeMa(&Chip) == 2040 && VindpmMv(&Chip) == 4600);
  In.Input.Flags |= MTK_CHARGER_INPUT_REQUESTING;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk);
  CHECK(Core.Target.Limits & MTK_CHARGER_LIMIT_HELD);
  Plug(&Chip, 5000);
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk);
  CHECK(!(Core.Target.Limits & MTK_CHARGER_LIMIT_HELD) && InputMa(&Chip) == 500);
  Plug(&Chip, 9000);
  In.Input.Flags = MTK_CHARGER_INPUT_DATA_ACTIVE;
  In.UiPercent = 50;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk && VindpmMv(&Chip) == 7800);
  /* A stale high-voltage contract cannot set a 7.8 V floor on a 5 V
   * input, including while a new PDO request is in progress. */
  Plug(&Chip, 5000);
  In.Input.Flags |= MTK_CHARGER_INPUT_REQUESTING;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk);
  CHECK(!(Core.Target.Limits & (MTK_CHARGER_LIMIT_PD | MTK_CHARGER_LIMIT_HELD)));
  CHECK(InputMa(&Chip) == 500 && ChargeMa(&Chip) == 480 && VindpmMv(&Chip) == 4600);
  In.Input.Flags = MTK_CHARGER_INPUT_DATA_ACTIVE;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk);
  CHECK(InputMa(&Chip) == 500 && VindpmMv(&Chip) == 4600);
  Chip.Regs[0x11] = 0x80; /* Power good without a measured voltage. */
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk);
  CHECK(InputMa(&Chip) == 500 && VindpmMv(&Chip) == 4600);
  Plug(&Chip, 9000);
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk);
  CHECK(InputMa(&Chip) == 2000 && VindpmMv(&Chip) == 7800);
  In.Input.CurrentMa = 3000; In.Input.VoltageMv = 5000; Plug(&Chip, 5000);
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk);
  CHECK(InputMa(&Chip) == 2100 && VindpmMv(&Chip) == 4600);
  In.UiPercent = 92;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk);
  CHECK(InputMa(&Chip) == 2050 && ChargeMa(&Chip) == 2040);
  /* A request in flight holds the limits; a hard reset drops to 500 mA. */
  In.Input.Flags |= MTK_CHARGER_INPUT_REQUESTING; In.Input.CurrentMa = 500;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk && InputMa(&Chip) == 2050);
  /* Holding the PD contract must still apply new protection limits. */
  Plug(&Chip, 10600);
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk);
  CHECK(Chip.Pin == 1 && (Core.Target.Limits & MTK_CHARGER_LIMIT_VBUS_OVP));
  Plug(&Chip, 5000);
  In.Input.Flags = MTK_CHARGER_INPUT_HARD_RESET;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk);
  CHECK(InputMa(&Chip) == 500 && ChargeMa(&Chip) == 480);
  /* PPS is never requested; if it shows up, USB default. So is a PD report
   * without a usable voltage and current. */
  In = Typec(MtkChargerInputPdPps, MtkChargerRp3000, MTK_CHARGER_INPUT_DATA_ACTIVE);
  In.Input.CurrentMa = 3000;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk && InputMa(&Chip) == 500);
  In = Typec(MtkChargerInputPdFixed, MtkChargerRp3000, MTK_CHARGER_INPUT_DATA_ACTIVE);
  In.Input.VoltageMv = 9000; In.Input.CurrentMa = 0;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk && InputMa(&Chip) == 500);

  /* Temperature protection also applies during fixed PD renegotiation. */
  In = Typec(MtkChargerInputPdFixed, MtkChargerRpDefault, MTK_CHARGER_INPUT_REQUESTING);
  In.TemperatureDeciC = 600;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk);
  CHECK(Chip.Pin == 1 && (Core.Target.Limits & MTK_CHARGER_LIMIT_TEMPERATURE));
  /* Temperature window. The CV is the stock one throughout. */
  In = Typec(MtkChargerInputTypec, MtkChargerRp3000, MTK_CHARGER_INPUT_DATA_ACTIVE);
  In.TemperatureDeciC = 600;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk);
  CHECK(Chip.Pin == 1 && (Chip.Regs[3] & 0x10U) == 0 && Core.State == MtkChargerCoreNotCharging);
  CHECK(CvMv(&Chip) == 4400);
  In.TemperatureValid = 0;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk);
  CHECK(Chip.Pin == 1 && !Core.Target.ChargeEnable && Core.TemperatureStop);
  In.TemperatureValid = 1;
  In.TemperatureDeciC = 585;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk && Chip.Pin == 1);
  In.TemperatureDeciC = 575;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk);
  CHECK(Chip.Pin == 0 && (Chip.Regs[3] & 0x10U) && CvMv(&Chip) == 4400);
  In.TemperatureDeciC = -95;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk && Chip.Pin == 1);
  In.TemperatureValid = 0;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk && Chip.Pin == 1);
  In.TemperatureValid = 1;
  In.TemperatureDeciC = -75;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk && Chip.Pin == 1);
  In.TemperatureDeciC = -65;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk && Chip.Pin == 0 && CvMv(&Chip) == 4400);
  In.TemperatureValid = 0;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk);
  CHECK(InputMa(&Chip) == 500 && ChargeMa(&Chip) == 480 && CvMv(&Chip) == 4400 && Chip.Pin == 0);
  In.TemperatureValid = 1;

  /* VBUS over 10.5 V stops charging. */
  Plug(&Chip, 10600);
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk && Chip.Pin == 1);
  CHECK(Core.Target.Limits & MTK_CHARGER_LIMIT_VBUS_OVP);
  Plug(&Chip, 5000);
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk && Chip.Pin == 0);
  CHECK(!(Core.Target.Limits & MTK_CHARGER_LIMIT_VBUS_OVP));

  /* Reporting the active boost leaves the charger registers alone. */
  Writes = Chip.Writes;
  In.OtgActive = 1;
  Chip.Regs[0x03] |= 0x20U;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk);
  CHECK(Chip.Writes == Writes && Core.State == MtkChargerCoreBoosting && !Core.VbusPresent);
  /* A boost that was on before the first charging cycle. */
  ChipReset(&Chip);
  Chip.Regs[0x03] |= 0x20U;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk && Core.State == MtkChargerCoreBoosting);
  CHECK(Chip.Writes == 1 && Chip.Regs[7] == 0x8DU && !Chip.PinWrites);
  In.OtgActive = 0;

  /* A chip at its power-on defaults (watchdog 40 s): the next cycle programs
   * the stock values again, with the watchdog off. */
  ChipReset(&Chip); Plug(&Chip, 5000);
  CHECK((Chip.Regs[0x07] & 0x30U) == 0x10U);
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk);
  CHECK(InputMa(&Chip) == 3000 && (Chip.Regs[0x07] & 0x30U) == 0U);
  /* A value that does not hold: safe limits, no kick. */
  Chip.StuckRegister = 0x04; Chip.Regs[4] = 0x20;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreVerifyError);
  CHECK(!Chip.Kicks && InputMa(&Chip) == 500 && Core.State == MtkChargerCoreFault);
  CHECK(Core.Target.Limits & MTK_CHARGER_LIMIT_FALLBACK);

  /* An accessory that supplies VBUS (VbusOnly): 500 mA, no BC1.2. */
  ChipReset(&Chip);
  MtkChargerCoreInitialize(&Core);
  Plug(&Chip, 5000); Chip.Bc12Result = 3;
  In = Typec(MtkChargerInputVbusOnly, MtkChargerRpNone, 0);
  In.Input.Bc12 = MtkChargerBc12Dcp;
  CHECK(MtkChargerCorePoll(&Core, &Io, &In) == MtkChargerCoreOk);
  CHECK(Chip.Bc12Starts == 0 && InputMa(&Chip) == 500 && ChargeMa(&Chip) == 480);
  CHECK(Core.State == MtkChargerCoreNotCharging);

  /* Both VBUS-only and a missing port client use the USB default. */
  MtkChargerCoreInitialize(&Core);
  Core.VbusPresent = 1; Core.VbusMv = 5000;
  In = Typec(MtkChargerInputVbusOnly, MtkChargerRpNone, 0);
  MtkChargerCorePolicy(&Core, &In, &T);
  CHECK(T.InputMa == 500 && T.ChargeMa == 500 && T.ChargeEnable);
  In.InputValid = 0;
  MtkChargerCorePolicy(&Core, &In, &T);
  CHECK(T.InputMa == 500 && T.ChargeMa == 500);
  In = Typec(MtkChargerInputTypec, MtkChargerRpDefault, 0);
  In.Input.Bc12 = MtkChargerBc12NonStandard;
  MtkChargerCorePolicy(&Core, &In, &T);
  CHECK(T.InputMa == 2050 && T.ChargeMa == 2050);
  In.Input.Rp = MtkChargerRp1500;
  MtkChargerCorePolicy(&Core, &In, &T);
  CHECK(T.InputMa == 1500 && T.ChargeMa == 2000 && (T.Limits & MTK_CHARGER_LIMIT_RP));
  In = Typec(MtkChargerInputTypec, MtkChargerRpDefault, 0);
  In.Input.Bc12 = MtkChargerBc12Cdp;
  MtkChargerCorePolicy(&Core, &In, &T);
  CHECK(T.InputMa == 1500 && T.ChargeMa == 1500);
  In.Input.Rp = MtkChargerRp3000;
  MtkChargerCorePolicy(&Core, &In, &T);
  CHECK(T.InputMa == 1500 && T.ChargeMa == 1500 && !(T.Limits & MTK_CHARGER_LIMIT_RP));
  In.Input.Bc12 = MtkChargerBc12Sdp;
  MtkChargerCorePolicy(&Core, &In, &T);
  CHECK(T.InputMa == 500 && T.ChargeMa == 500);
  In = Typec(MtkChargerInputTypec, MtkChargerRpNone, MTK_CHARGER_INPUT_SOURCING);
  MtkChargerCorePolicy(&Core, &In, &T);
  CHECK(T.InputMa == 100 && (T.Limits & MTK_CHARGER_LIMIT_NO_INPUT));

  /* Leave inherited isolation alone. Restore only our own verified changes. */
  ChipReset(&Chip);
  MtkChargerCoreInitialize(&Core);
  Chip.Regs[0] = 0xC2;
  CHECK(MtkChargerCoreSuspendInput(&Core, &Io) == MtkChargerCoreOk);
  CHECK(MtkChargerCoreRestoreInput(&Core, &Io) == MtkChargerCoreOk && Chip.Writes == 0);
  Chip.Regs[0] = 0x42;
  CHECK(MtkChargerCoreSuspendInput(&Core, &Io) == MtkChargerCoreOk && Core.SinkIsolationOwned);
  Writes = Chip.Writes;
  Chip.FailReads = 1;
  CHECK(MtkChargerCoreRestoreInput(&Core, &Io) == MtkChargerCoreIoError);
  Chip.FailReads = 0;
  Chip.Regs[0x14] = 0;
  CHECK(MtkChargerCoreRestoreInput(&Core, &Io) == MtkChargerCoreUnsupported);
  Chip.Regs[0x14] = 0x20;
  Chip.Regs[3] |= 0x20;
  CHECK(MtkChargerCoreRestoreInput(&Core, &Io) == MtkChargerCoreInvalid);
  Chip.Regs[3] &= ~0x20;
  Chip.Regs[0x0B] = 0xE0;
  CHECK(MtkChargerCoreRestoreInput(&Core, &Io) == MtkChargerCoreInvalid);
  CHECK(Chip.Writes == Writes && Core.SinkIsolationOwned);
  Chip.Regs[0x0B] = 4;
  Chip.StuckRegister = 0;
  CHECK(MtkChargerCoreRestoreInput(&Core, &Io) == MtkChargerCoreVerifyError);
  CHECK(Core.SinkIsolationOwned && Chip.Regs[0] == 0xC2);
  Chip.StuckRegister = -1;
  CHECK(MtkChargerCoreRestoreInput(&Core, &Io) == MtkChargerCoreOk);
  CHECK(!Core.SinkIsolationOwned && Chip.Regs[0] == 0x42 && Chip.PinWrites == 0);
  Chip.Regs[0] = 0x26;
  CHECK(MtkChargerCoreSuspendInput(&Core, &Io) == MtkChargerCoreOk);
  CHECK(MtkChargerCoreRestoreInput(&Core, &Io) == MtkChargerCoreOk && InputMa(&Chip) == 500);

  printf("MtkChargerCoreTest passed, checks=%u\n", Checks);
  return 0;
}
