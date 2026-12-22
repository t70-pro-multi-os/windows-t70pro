/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * SC89890H charging policy, at stock parity with:
 *  - sc8989x_charger.c (init values, charge enable, BC1.2 force detection);
 *  - mtk_basic_charger.c (SDP 500/500, CDP 1500/1500, DCP 2050/2050 mA, with
 *    a completed unknown or non-standard BC1.2 result taken as DCP,
 *    Type-C Rp 3000 and 1500 overrides, dynamic input voltage
 *    limit, battery temperature window, VBUS over-voltage stop);
 *  - mtk_pd.c (fixed PDOs, input min(PDO, 2100 mA), charge 3600 mA, input
 *    voltage limit PDO - 1.2 V but at least 4.6 V, basic limits from 90 %);
 *  - the vendor's thermal daemon (/vendor/etc/thermal/thermal.conf, section
 *    charger-cooler, applied through charger_cooling.c): the charge current by
 *    the board thermistor;
 *  - the Type-C audio accessory sink: VBUS from the port without a Type-C
 *    source (VbusOnly) at 5 V / 500 mA.
 * The I2C watchdog is off, as stock sets it (device tree
 * sc,sc8989x,wd-time = <0>, written to TWD by sc8989x_init_device). The
 * SC89890H datasheet, 10.5 "Host Mode and Default Mode": when the watchdog
 * expires "the device returns to default mode and all registers are reset to
 * default values except IINDPM, VINDPM, VINDPM_OS" and the BATFET bits; its
 * register table marks VBAT_REG (default 4.208 V), ICC, CHG_CONFIG and
 * OTG_CONFIG as reset by the watchdog. With TWD disabled there is no timer
 * to service (SC89890H datasheet, REG03 WD_RST and REG07 TWD).
 * The CV is the stock 4.4 V at every temperature: the stock device tree has
 * no enable_sw_jeita, so mtk_charger.c applies only the -9..60 C window. A
 * lower CV for some of the polls would end the charge early, because the chip
 * starts a new cycle only below VREG - VRECHG after termination (SC89890H
 * datasheet 10.7.1.1 "Autonomous Charging Cycle").
 * The Windows owner also handles these conditions:
 *  - without a battery temperature: 500 mA input and 480 mA charge, because
 *    the temperature window cannot be applied blind;
 *  - no full register reset at start, so a boost that is already running
 *    is not cut.
 * BC1.2 drives D+/D-, so it runs only for a Type-C source without PD while
 * the port's data lines are idle. While the USB host has them (the cover hub),
 * a type VBUS_STAT already holds counts, as sc8989x_get_charger_type() reads
 * it. Without a detected type or an advertised current a source gives the USB
 * default 500 mA (SC89890H datasheet 10.3.3; Windows component guidelines,
 * "Battery and charging", USB charging). The same goes for a source without a
 * port client, a PPS contract, which stock never requests, and a PD report
 * without a usable voltage and current.
 */
#include "ChargerCore.h"
#include <stddef.h>

#define REG_INPUT     0x00U
#define REG00_EN_HIZ  0x80U
#define REG_DPDM      0x01U
#define REG_CONTROL2  0x02U
#define REG_CONTROL3  0x03U
#define REG_CHARGE    0x04U
#define REG_TERM      0x05U
#define REG_VOLTAGE   0x06U
#define REG_TIMER     0x07U
#define REG_COMP      0x08U
#define REG_STATUS    0x0BU
#define REG_FAULT     0x0CU
#define REG_VINDPM    0x0DU
#define REG_VBAT_ADC  0x0EU
#define REG_VSYS_ADC  0x0FU
#define REG_VBUS_ADC  0x11U
#define REG_ICHG_ADC  0x12U
#define REG_PART      0x14U
#define REG_KEY       0x7DU /* reads 0 while the private registers are locked */

#define REG01_DAC_MASK   0xFCU /* DP_DAC and DM_DAC */
#define REG02_AUTO_DPDM  0x01U
#define REG02_FORCE_DPDM 0x02U
#define REG02_HVDCP_EN   0x08U
#define REG02_CONTINUOUS 0x40U
#define REG02_CONV_START 0x80U
#define REG02_OWNED      0x59U /* CONV_RATE, ICO_EN, HVDCP_EN, AUTO_DPDM */
#define REG02_VALUE      REG02_CONTINUOUS /* continuous ADC, the rest off */
#define REG03_FORCE_DSEL 0x80U
#define REG03_WD_RST     0x40U
#define REG03_OTG_CFG    0x20U
#define REG03_CHG_CFG    0x10U
#define REG03_OWNED      0x1FU /* CHG_CFG, SYS_MIN, VBATMIN_SEL */
#define REG03_SYS_MIN    0x0AU /* 3.5 V */
#define REG05_VALUE      0x33U /* precharge 240 mA, termination 210 mA */
#define REG06_FLAGS      0x02U /* VBAT_LOW 3.0 V, recharge 100 mV below CV */
#define REG07_TWD        0x30U
#define REG07_OWNED      0xFEU
#define REG07_VALUE      0x84U /* EN_TERM, watchdog off (TWD 0), safety timer off, TCHG 12 h */
#define REG08_OWNED      0xFCU /* IR compensation and clamp off */
#define REG0B_PG         0x04U
#define REG11_VBUS_GD    0x80U

#define SC_PART_MASK 0x94U
#define BC12_VINDPM_MV 5000U
#define BC12_TIMEOUT_MS 900U
#define BC12_POLL_MS 50U
#define BC12_MAX_POLLS ((BC12_TIMEOUT_MS + BC12_POLL_MS - 1U) / BC12_POLL_MS)

#define CV_STOCK_MV 4400U
#define USB_DEFAULT_MA 500U
#define UNPLUGGED_INPUT_MA 100U
#define VBUS_OVP_MV 10500U
#define VBUS_5V_MAX_MV 5500U

uint8_t
MtkChargerCorePartSupported (
  uint8_t Reg14
  )
{
  return (uint8_t)((SC_PART_MASK & (1U << ((Reg14 >> 3) & 7U))) != 0U);
}

void
MtkChargerCoreInitialize (
  MTK_CHARGER_CORE *Core
  )
{
  if (Core != NULL) {
    *Core = (MTK_CHARGER_CORE){0};
    Core->PinLevel = 0xFF;
  }
}

static uint32_t Min32(uint32_t A, uint32_t B) { return A < B ? A : B; }

static uint8_t
InputCode (uint32_t Ma)
{
  if (Ma < 100U) Ma = 100U;
  if (Ma > 3250U) Ma = 3250U;
  return (uint8_t)((Ma - 100U) / 50U);
}

void
MtkChargerCoreForgetSource (MTK_CHARGER_CORE *Core)
{
  Core->Bc12 = MtkChargerBc12Unknown;
  Core->Bc12Attempts = 0;
  Core->Bc12UnknownResults = 0;
  Core->Bc12Done = 0;
  Core->HaveTarget = 0;
}

static uint8_t
ChargeCode (uint32_t Ma)
{
  if (Ma > 5040U) Ma = 5040U;
  return (uint8_t)(Ma / 60U);
}

static uint8_t
CvCode (uint32_t Mv)
{
  if (Mv < 3840U) Mv = 3840U;
  if (Mv > 4400U) Mv = 4400U;   /* never above the stock CV */
  return (uint8_t)((Mv - 3840U) / 16U);
}

static uint8_t
VindpmCode (uint32_t Mv)
{
  if (Mv < 3900U) Mv = 3900U;
  if (Mv > 15300U) Mv = 15300U;
  return (uint8_t)((Mv - 2600U) / 100U);
}

/* REG0B VBUS_STAT, as sc8989x_get_charger_type() reads it. */
static uint8_t
SourceType (uint8_t Status)
{
  switch (Status >> 5) {
  case 1: return MtkChargerBc12Sdp;
  case 2: return MtkChargerBc12Cdp;
  case 3: case 4: return MtkChargerBc12Dcp;
  case 6: return MtkChargerBc12NonStandard;
  default: return MtkChargerBc12Unknown; /* none, unknown adapter, OTG */
  }
}

static void
ApplyProtection (
  MTK_CHARGER_CORE *Core,
  const MTK_CHARGER_CORE_INPUTS *Inputs,
  MTK_CHARGER_CORE_TARGET *T
  )
{
  /* Battery temperature window, -9..60 C with the stock 2 C hysteresis. */
  if (!Inputs->TemperatureValid) {
    T->InputMa = Min32(T->InputMa, USB_DEFAULT_MA);
    T->ChargeMa = Min32(T->ChargeMa, USB_DEFAULT_MA);
    T->Limits |= MTK_CHARGER_LIMIT_NO_TEMPERATURE;
  } else {
    int32_t Temp = Inputs->TemperatureDeciC;
    if (Core->TemperatureStop) {
      if (Temp >= -70 && Temp < 580) Core->TemperatureStop = 0;
    } else if (Temp < -90 || Temp >= 600) {
      Core->TemperatureStop = 1;
    }
  }
  /* Only a valid in-range reading releases a temperature stop. */
  if (Core->TemperatureStop) {
    T->ChargeEnable = 0;
    T->Limits |= MTK_CHARGER_LIMIT_TEMPERATURE;
  }

  /* charger-cooler on ap_ntc: 2500 mA from 67 C. Its 1600 mA from 82 C is
   * below every step of charger_cooling.c but the last: no charge and the
   * lowest input current. Each holds until 2 C below. */
  if (Inputs->BoardValid) {
    Core->BoardWarm = Inputs->BoardMilliC >= (Core->BoardWarm ? 65000 : 67000);
    Core->BoardHot = Inputs->BoardMilliC >= (Core->BoardHot ? 80000 : 82000);
  }
  if (Core->BoardWarm) {
    T->ChargeMa = Min32(T->ChargeMa, 2500U);
    T->Limits |= MTK_CHARGER_LIMIT_BOARD;
  }
  if (Core->BoardHot) {
    T->ChargeEnable = 0;
    T->InputMa = UNPLUGGED_INPUT_MA;
  }

  /* mtk_chg_check_vbus() with the device tree's vbus-sw-ovp-voltage. */
  if (Core->VbusMv > VBUS_OVP_MV) {
    T->ChargeEnable = 0;
    T->Limits |= MTK_CHARGER_LIMIT_VBUS_OVP;
  }
}

void
MtkChargerCorePolicy (
  MTK_CHARGER_CORE *Core,
  const MTK_CHARGER_CORE_INPUTS *Inputs,
  MTK_CHARGER_CORE_TARGET *Target
  )
{
  MTK_CHARGER_CORE_TARGET T = {0};
  const MTK_CHARGER_INPUT *In = &Inputs->Input;
  uint8_t Kind = Inputs->InputValid ? In->Kind : (uint8_t)MtkChargerInputVbusOnly;
  uint8_t Bc12 = (Inputs->InputValid && In->Bc12 != MtkChargerBc12Unknown) ? In->Bc12 : Core->Bc12;
  uint8_t Pd = 0;

  if (Bc12 == MtkChargerBc12Unknown && Inputs->InputValid &&
      (In->Flags & MTK_CHARGER_INPUT_DATA_ACTIVE))
    Bc12 = SourceType(Core->Regs[REG_STATUS]);

  /* A PD request in flight keeps the limits of the contract it replaces. */
  if (Inputs->InputValid && (In->Flags & MTK_CHARGER_INPUT_REQUESTING) && Core->HaveTarget &&
      Core->VbusPresent && Kind == MtkChargerInputPdFixed &&
      (Core->Target.Limits & MTK_CHARGER_LIMIT_PD) &&
      (Core->ContractMv <= VBUS_5V_MAX_MV || Core->VbusMv > VBUS_5V_MAX_MV) &&
      !(Core->Target.Limits & MTK_CHARGER_LIMIT_FALLBACK) &&
      !(In->Flags & (MTK_CHARGER_INPUT_SOURCING | MTK_CHARGER_INPUT_HARD_RESET))) {
    *Target = Core->Contract;
    Target->Limits |= MTK_CHARGER_LIMIT_HELD;
    ApplyProtection(Core, Inputs, Target);
    return;
  }

  T.CvMv = CV_STOCK_MV;
  T.ChargeEnable = 1;
  if (!Core->VbusPresent || (Inputs->InputValid && Kind == MtkChargerInputNone) ||
      (Inputs->InputValid && (In->Flags & MTK_CHARGER_INPUT_SOURCING))) {
    /* Stock plug-out: 100 mA input and 4.6 V, so the next source starts low. */
    T.InputMa = UNPLUGGED_INPUT_MA;
    T.ChargeMa = USB_DEFAULT_MA;
    T.VindpmMv = 4600U;
    T.Limits = MTK_CHARGER_LIMIT_NO_INPUT;
    ApplyProtection(Core, Inputs, &T);
    *Target = T;
    return;
  }

  /* BC1.2 classes (mtk_basic_charger). */
  switch (Bc12) {
  case MtkChargerBc12Sdp:
    T.InputMa = 500U; T.ChargeMa = 500U; T.Limits |= MTK_CHARGER_LIMIT_BC12;
    break;
  case MtkChargerBc12Cdp:
    T.InputMa = 1500U; T.ChargeMa = 1500U; T.Limits |= MTK_CHARGER_LIMIT_BC12;
    break;
  case MtkChargerBc12Dcp:
    T.InputMa = 2050U; T.ChargeMa = 2050U; T.Limits |= MTK_CHARGER_LIMIT_BC12;
    break;
  default:
    /* An unknown adapter is DCP in stock once the detection was repeated. */
    T.InputMa = 2050U; T.ChargeMa = 2050U;
    T.Limits |= MTK_CHARGER_LIMIT_BC12 | MTK_CHARGER_LIMIT_UNKNOWN_SOURCE;
    break;
  }

  if (Inputs->InputValid && (In->Flags & MTK_CHARGER_INPUT_HARD_RESET)) {
    T.InputMa = USB_DEFAULT_MA; T.ChargeMa = USB_DEFAULT_MA;
    T.Limits = MTK_CHARGER_LIMIT_HARD_RESET;
  } else if (Inputs->InputValid && ((In->Flags & MTK_CHARGER_INPUT_REQUESTING) ||
      Kind == MtkChargerInputPdPps ||
      (Kind == MtkChargerInputPdFixed && (In->VoltageMv < 5000U || In->CurrentMa == 0U ||
       (In->VoltageMv > VBUS_5V_MAX_MV && Core->VbusMv <= VBUS_5V_MAX_MV))))) {
    /* A port report can outlive its supply. Never program the high-voltage
     * input floor against a 5 V sample or an unavailable ADC reading. */
    T.InputMa = USB_DEFAULT_MA; T.ChargeMa = USB_DEFAULT_MA;
    T.Limits = MTK_CHARGER_LIMIT_UNKNOWN_SOURCE;
  } else if (Kind == MtkChargerInputVbusOnly ||
             (Kind == MtkChargerInputTypec && Bc12 == MtkChargerBc12Unknown &&
              !Core->Bc12Done && In->Rp <= MtkChargerRpDefault)) {
    T.InputMa = USB_DEFAULT_MA; T.ChargeMa = USB_DEFAULT_MA;
    T.Limits = MTK_CHARGER_LIMIT_UNKNOWN_SOURCE;
  } else if (Kind == MtkChargerInputPdFixed && In->VoltageMv >= 5000U && In->CurrentMa != 0U) {
    Pd = 1;
    if (Inputs->UiPercent >= 90) {
      /* mtk_pd stops at 90 %; the basic DCP limits apply on the same contract. */
      T.InputMa = Min32(In->CurrentMa, 2050U);
      T.ChargeMa = 2050U;
      T.Limits = MTK_CHARGER_LIMIT_PD | MTK_CHARGER_LIMIT_PD_HIGH_SOC;
    } else {
      T.InputMa = Min32(In->CurrentMa, 2100U);
      T.ChargeMa = 3600U;
      T.Limits = MTK_CHARGER_LIMIT_PD;
    }
  } else if (Kind == MtkChargerInputTypec && Bc12 != MtkChargerBc12Sdp &&
             Bc12 != MtkChargerBc12Cdp) {
    if (In->Rp == MtkChargerRp3000 && Core->VbusMv < 6500U) {
      T.InputMa = 3000U; T.ChargeMa = 3000U;
      T.Limits = (T.Limits & ~MTK_CHARGER_LIMIT_UNKNOWN_SOURCE) | MTK_CHARGER_LIMIT_RP;
    } else if (In->Rp == MtkChargerRp1500) {
      T.InputMa = 1500U; T.ChargeMa = 2000U;
      T.Limits = (T.Limits & ~MTK_CHARGER_LIMIT_UNKNOWN_SOURCE) | MTK_CHARGER_LIMIT_RP;
    }
  }

  /* Input voltage limit: mtk_pd while it runs, else the stock dynamic MIVR
   * (mtk_charger.c check_dynamic_mivr). */
  if (Pd && !(T.Limits & MTK_CHARGER_LIMIT_PD_HIGH_SOC)) {
    T.VindpmMv = In->VoltageMv > 5800U ? In->VoltageMv - 1200U : 4600U;
  } else {
    uint32_t Vbat = Inputs->BatteryVoltageValid ? (uint32_t)Inputs->BatteryVoltageMv : Core->VbatMv;
    T.VindpmMv = Vbat < 3900U ? 4200U : Vbat < 4100U ? 4400U : 4600U;
  }

  if (Pd) {
    Core->Contract = T;
    Core->ContractMv = In->VoltageMv;
  }
  ApplyProtection(Core, Inputs, &T);
  *Target = T;
}

uint8_t
MtkChargerCoreMaySourceVbus (uint8_t Reg03, uint8_t Reg0B)
{
  return (uint8_t)((Reg03 & REG03_OTG_CFG) != 0U || (Reg0B >> 5) == 7U);
}

static void
Decode (MTK_CHARGER_CORE *Core)
{
  const uint8_t *R = Core->Regs;

  Core->VbusMv = (R[REG_VBUS_ADC] & 0x7FU) ? 2600U + 100U * (R[REG_VBUS_ADC] & 0x7FU) : 0U;
  /* REG0F can still contain a pre-suspend result. Report zero (unknown)
   * until continuous conversions are running and a later tick samples it. */
  Core->VsysMv = !Core->VsysWaiting && (R[REG_CONTROL2] & REG02_CONTINUOUS) ?
    2304U + 20U * (R[REG_VSYS_ADC] & 0x7FU) : 0U;
  Core->VbatMv = 2304U + 20U * (R[REG_VBAT_ADC] & 0x7FU);
  Core->ChargeCurrentMa = 50U * (R[REG_ICHG_ADC] & 0x7FU);
  Core->Fault0C = R[REG_FAULT];
  /* Match ACAD.APST and ISON. A boost can make the VBUS ADC read good. */
  Core->VbusPresent = (uint8_t)(!MtkChargerCoreMaySourceVbus(R[REG_CONTROL3], R[REG_STATUS]) &&
    ((R[REG_STATUS] & REG0B_PG) != 0U || (R[REG_VBUS_ADC] & REG11_VBUS_GD) != 0U));
}

MTK_CHARGER_CORE_RESULT
MtkChargerCoreSample (
  MTK_CHARGER_CORE *Core,
  const MTK_CHARGER_CORE_IO *Io
  )
{
  uint8_t Regs[MTK_CHARGER_CORE_REGISTERS];
  uint8_t Index;

  if (Core == NULL || Io == NULL || Io->Read == NULL) {
    return MtkChargerCoreInvalid;
  }
  if (Core->VsysWaiting && Io->NowMs) {
    uint64_t Now = Io->NowMs(Io->Context);
    if (Now < Core->VsysWaitStartMs) Core->VsysWaitStartMs = Now;
    if (Now - Core->VsysWaitStartMs >= MTK_BATTERY_TIMER_TICK_MS) Core->VsysWaiting = 0;
  }
  for (Index = 0; Index < MTK_CHARGER_CORE_REGISTERS; ++Index) {
    if (Io->Read(Io->Context, Index, &Regs[Index]) != 0) {
      Core->ReadFailures++;
      Core->Valid = 0;
      return MtkChargerCoreIoError;
    }
  }
  for (Index = 0; Index < MTK_CHARGER_CORE_REGISTERS; ++Index) {
    Core->Regs[Index] = Regs[Index];
  }
  Core->Valid = 1;
  if (!MtkChargerCorePartSupported(Regs[REG_PART])) {
    return MtkChargerCoreUnsupported;
  }
  Decode(Core);
  return MtkChargerCoreOk;
}

static int
WriteMasked (
  MTK_CHARGER_CORE *Core,
  const MTK_CHARGER_CORE_IO *Io,
  uint8_t Register,
  uint8_t Mask,
  uint8_t Value,
  uint8_t *Changed
  )
{
  uint8_t Before = Core->Regs[Register];
  uint8_t Next = (uint8_t)((Before & (uint8_t)~Mask) | (Value & Mask));

  if (Next == Before) {
    return 0;
  }
  /* A sampled command bit is not part of the next register write. */
  if (Register == REG_CONTROL2) {
    Next &= (uint8_t)~((REG02_CONV_START | REG02_FORCE_DPDM) & (uint8_t)~Mask);
  } else if (Register == REG_CONTROL3) {
    Next &= (uint8_t)~(REG03_WD_RST & (uint8_t)~Mask);
  }
  int Failed = Io->Write(Io->Context, Register, Next);
  if (Register == REG_CONTROL2 && !(Core->Regs[Register] & REG02_CONTINUOUS) &&
      (Next & REG02_CONTINUOUS)) {
    /* Even a failed completion may have reached the charger. */
    Core->VsysWaiting = 1;
    Core->VsysWaitStartMs = Io->NowMs(Io->Context);
    Core->VsysMv = 0;
  }
  if (Failed) {
    Core->WriteFailures++;
    return 1;
  }
  Core->Regs[Register] = Next;
  *Changed = 1;
  return 0;
}

static int
DataSourceReady (uint8_t Status)
{
  uint8_t Source = (uint8_t)(Status >> 5);

  /* PG_STAT follows source detection. DSEL can stay high for DCP/HVDCP
   * after detection, even with FORCE_DSEL clear. 7 denotes local OTG. */
  return (Status & REG0B_PG) && Source != 3U && Source != 4U && Source != 7U;
}

MTK_CHARGER_CORE_RESULT
MtkChargerCorePrepareDataLines (
  MTK_CHARGER_CORE *Core,
  const MTK_CHARGER_CORE_IO *Io
  )
{
  static const uint8_t Registers[] = { REG_CONTROL2, REG_DPDM, REG_CONTROL3 };
  static const uint8_t ClearMasks[] = {
    REG02_AUTO_DPDM | REG02_HVDCP_EN, REG01_DAC_MASK, REG03_FORCE_DSEL
  };
  uint8_t Part, Status, Index, Value;
  uint8_t Changed = 0;

  if (Core == NULL || Io == NULL || Io->Read == NULL || Io->Write == NULL)
    return MtkChargerCoreInvalid;
  if (Io->Read(Io->Context, REG_PART, &Part) != 0 ||
      Io->Read(Io->Context, REG_STATUS, &Status) != 0) {
    Core->ReadFailures++;
    return MtkChargerCoreIoError;
  }
  if (!MtkChargerCorePartSupported(Part)) return MtkChargerCoreUnsupported;
  if (!DataSourceReady(Status)) return MtkChargerCoreDataNotReady;
  for (Index = 0; Index < sizeof(Registers); ++Index) {
    if (Io->Read(Io->Context, Registers[Index], &Value) != 0) {
      Core->ReadFailures++;
      return MtkChargerCoreIoError;
    }
    Core->Regs[Registers[Index]] = Value;
  }
  if ((Core->Regs[REG_CONTROL2] & REG02_FORCE_DPDM) ||
      (Core->Regs[REG_CONTROL3] & REG03_OTG_CFG))
    return MtkChargerCoreDataNotReady;

  for (Index = 0; Index < sizeof(Registers); ++Index) {
    if (WriteMasked(Core, Io, Registers[Index], ClearMasks[Index], 0, &Changed))
      return MtkChargerCoreIoError;
  }
  for (Index = 0; Index < sizeof(Registers); ++Index) {
    uint8_t Register = Registers[Index];
    if (Io->Read(Io->Context, Register, &Value) != 0) {
      Core->ReadFailures++;
      return MtkChargerCoreIoError;
    }
    Core->Regs[Register] = Value;
    if ((Register == REG_CONTROL2 && (Value & REG02_FORCE_DPDM)) ||
        (Register == REG_CONTROL3 && (Value & REG03_OTG_CFG)))
      return MtkChargerCoreDataNotReady;
    if (Value & ClearMasks[Index]) {
      Core->VerifyFailures++;
      return MtkChargerCoreVerifyError;
    }
  }
  if (Io->Read(Io->Context, REG_STATUS, &Status) != 0) {
    Core->ReadFailures++;
    return MtkChargerCoreIoError;
  }
  return DataSourceReady(Status) ? MtkChargerCoreOk : MtkChargerCoreDataNotReady;
}

/* Stock force detection: FORCE_DPDM with the input voltage limit raised to
 * 5 V, wait (bounded) for the result, repeat once on "unknown". */
static void
RunBc12 (
  MTK_CHARGER_CORE *Core,
  const MTK_CHARGER_CORE_IO *Io
  )
{
  uint64_t Start;
  uint8_t Value;
  uint8_t Changed = 0;
  uint8_t Stat = 0;

  Core->Bc12Runs++;
  Core->Bc12Attempts++;
  if (WriteMasked(Core, Io, REG_VINDPM, 0xFFU, (uint8_t)(0x80U | VindpmCode(BC12_VINDPM_MV)),
                  &Changed) != 0 ||
      Io->DelayMs(Io->Context, 20U) != 0 ||
      WriteMasked(Core, Io, REG_CONTROL2, REG02_FORCE_DPDM, REG02_FORCE_DPDM, &Changed) != 0) {
    return;
  }
  Start = Io->NowMs(Io->Context);
  /* A delayed wake or a slow SPB transaction may cross the conversion
   * deadline. Bound the loop even when the time source stops advancing. */
  for (uint32_t Poll = 0; Poll < BC12_MAX_POLLS; ++Poll) {
    if (Io->DelayMs(Io->Context, BC12_POLL_MS) != 0 ||
        Io->NowMs(Io->Context) - Start > BC12_TIMEOUT_MS ||
        Io->Read(Io->Context, REG_CONTROL2, &Value) != 0) {
      break;
    }
    Core->Regs[REG_CONTROL2] = Value;
    if (Io->NowMs(Io->Context) - Start > BC12_TIMEOUT_MS) break;
    if ((Value & REG02_FORCE_DPDM) == 0U &&
        Io->Read(Io->Context, REG_STATUS, &Value) == 0) {
      Core->Regs[REG_STATUS] = Value;
      Decode(Core);
      /* Retain fresh offline evidence, but never raise a source limit
       * from a late completion. */
      if (!Core->VbusPresent || Io->NowMs(Io->Context) - Start > BC12_TIMEOUT_MS) break;
      if ((Value & REG0B_PG) != 0U) {
        Stat = (uint8_t)(Value >> 5);
        break;
      }
    }
    if (Io->NowMs(Io->Context) - Start >= BC12_TIMEOUT_MS) {
      break;
    }
  }
  Core->Bc12 = SourceType((uint8_t)(Stat << 5));
  /* A failed trigger, a timed-out conversion, no input (0) and OTG (7)
   * are not the chip's completed unknown-source result (5). */
  if (Stat == 5U) Core->Bc12UnknownResults++;
  if (Core->Bc12 != MtkChargerBc12Unknown || Core->Bc12UnknownResults >= 2U) {
    Core->Bc12Done = 1;
  }
}

/* The private settings of the stock driver: DPDM3 and the I2C option from
 * sc8989x_init_device(), and VINDPM tracking at VBAT + 300 mV, which
 * sc8989x_inserted_irq() sets for every source. The key toggles the lock, so
 * the registers are locked again afterwards. */
static void
ProgramPrivate (
  MTK_CHARGER_CORE *Core,
  const MTK_CHARGER_CORE_IO *Io
  )
{
  static const uint8_t Key[] = { 0x48U, 0x54U, 0x53U, 0x38U };
  static const uint8_t Settings[][3] = { /* register, mask, value */
    { 0x88U, 0xFFU, 0xF9U }, { 0x82U, 0x03U, 0x00U }, { 0x85U, 0x06U, 0x06U }
  };
  uint8_t Value;
  unsigned Pass, Index;

  if (Io->Read(Io->Context, REG_KEY, &Value) != 0) {
    Core->ReadFailures++;
    return;
  }
  for (Pass = Value != 0U; Pass < 2U; ++Pass) {
    if (Pass == 1U) {
      for (Index = 0; Index < sizeof(Settings) / sizeof(Settings[0]); ++Index) {
        const uint8_t *S = Settings[Index];
        if (Io->Read(Io->Context, S[0], &Value) != 0) {
          Core->ReadFailures++;
        } else if ((Value & S[1]) != S[2] &&
                   Io->Write(Io->Context, S[0], (uint8_t)((Value & (uint8_t)~S[1]) | S[2])) != 0) {
          Core->WriteFailures++;
        }
      }
    }
    for (Index = 0; Index < sizeof(Key); ++Index) {
      if (Io->Write(Io->Context, REG_KEY, Key[Index]) != 0) {
        Core->WriteFailures++;
        return;
      }
    }
  }
}

static int
Program (
  MTK_CHARGER_CORE *Core,
  const MTK_CHARGER_CORE_IO *Io,
  const MTK_CHARGER_CORE_TARGET *T,
  uint8_t *Changed
  )
{
  uint8_t Cv = (uint8_t)((CvCode(T->CvMv) << 2) | REG06_FLAGS);

  /* Lower limits first, raise the charge enable last. */
  return WriteMasked(Core, Io, REG_TIMER, REG07_OWNED, REG07_VALUE, Changed) ||
    WriteMasked(Core, Io, REG_COMP, REG08_OWNED, 0U, Changed) ||
    WriteMasked(Core, Io, REG_TERM, 0xFFU, REG05_VALUE, Changed) ||
    WriteMasked(Core, Io, REG_VOLTAGE, 0xFFU, Cv, Changed) ||
    WriteMasked(Core, Io, REG_CHARGE, 0x7FU, ChargeCode(T->ChargeMa), Changed) ||
    WriteMasked(Core, Io, REG_INPUT, 0xFFU, InputCode(T->InputMa), Changed) ||
    WriteMasked(Core, Io, REG_VINDPM, 0xFFU, (uint8_t)(0x80U | VindpmCode(T->VindpmMv)), Changed) ||
    WriteMasked(Core, Io, REG_CONTROL2, REG02_OWNED, REG02_VALUE, Changed) ||
    WriteMasked(Core, Io, REG_CONTROL3, REG03_OWNED,
                (uint8_t)(REG03_SYS_MIN | (T->ChargeEnable ? REG03_CHG_CFG : 0U)), Changed);
}

static int
Verify (
  MTK_CHARGER_CORE *Core,
  const MTK_CHARGER_CORE_IO *Io
  )
{
  static const uint8_t Registers[] = {
    REG_INPUT, REG_CONTROL2, REG_CONTROL3, REG_CHARGE, REG_TERM, REG_VOLTAGE,
    REG_TIMER, REG_COMP, REG_VINDPM
  };
  static const uint8_t Masks[] = {
    0xFFU, REG02_OWNED, REG03_OWNED, 0x7FU, 0xFFU, 0xFFU, REG07_OWNED, REG08_OWNED, 0xFFU
  };
  uint8_t Index;
  uint8_t Value;

  for (Index = 0; Index < sizeof(Registers); ++Index) {
    if (Io->Read(Io->Context, Registers[Index], &Value) != 0) {
      Core->ReadFailures++;
      return 1;
    }
    if (((Value ^ Core->Regs[Registers[Index]]) & Masks[Index]) != 0U) {
      Core->VerifyFailures++;
      Core->Regs[Registers[Index]] = Value;
      return 1;
    }
  }
  return 0;
}

MTK_CHARGER_CORE_RESULT
MtkChargerCoreSuspendInput (
  MTK_CHARGER_CORE *Core,
  const MTK_CHARGER_CORE_IO *Io
  )
{
  uint8_t Control, Status, Before, After;

  if (Core == NULL || Io == NULL || Io->Read == NULL || Io->Write == NULL)
    return MtkChargerCoreInvalid;
  if (Io->Read(Io->Context, REG_CONTROL3, &Control) ||
      Io->Read(Io->Context, REG_STATUS, &Status) ||
      Io->Read(Io->Context, REG_INPUT, &Before)) {
    Core->ReadFailures++;
    return MtkChargerCoreIoError;
  }
  if (MtkChargerCoreMaySourceVbus(Control, Status)) {
    Core->Regs[REG_CONTROL3] = Control;
    Core->Regs[REG_STATUS] = Status;
    return MtkChargerCoreBoostUnowned;
  }
  After = Before;
  if (!(Before & REG00_EN_HIZ)) {
    /* A failed bus completion may still have changed the device. */
    Core->SinkIsolationOwned = 1;
    if (Io->Write(Io->Context, REG_INPUT, (uint8_t)(Before | REG00_EN_HIZ)) != 0) {
      Core->WriteFailures++;
      return MtkChargerCoreIoError;
    }
    if (Io->Read(Io->Context, REG_INPUT, &After) != 0 || After != (Before | REG00_EN_HIZ)) {
      Core->VerifyFailures++;
      return MtkChargerCoreVerifyError;
    }
  }
  Core->Regs[REG_INPUT] = After;
  return MtkChargerCoreOk;
}

/* Called only after the owner has excluded an active boost. Never restore
 * a negotiated current after the port has relinquished its contract. */
MTK_CHARGER_CORE_RESULT
MtkChargerCoreRestoreInput (
  MTK_CHARGER_CORE *Core,
  const MTK_CHARGER_CORE_IO *Io
  )
{
  uint8_t Part, Control, Status, Input, After;
  if (!Core || !Io || !Io->Read || !Io->Write) return MtkChargerCoreInvalid;
  if (!Core->SinkIsolationOwned) return MtkChargerCoreOk;
  if (Io->Read(Io->Context, REG_PART, &Part) ||
      Io->Read(Io->Context, REG_CONTROL3, &Control) ||
      Io->Read(Io->Context, REG_STATUS, &Status) ||
      Io->Read(Io->Context, REG_INPUT, &Input)) {
    Core->ReadFailures++;
    return MtkChargerCoreIoError;
  }
  if (!MtkChargerCorePartSupported(Part)) return MtkChargerCoreUnsupported;
  if (MtkChargerCoreMaySourceVbus(Control, Status)) return MtkChargerCoreInvalid;
  if (Input & REG00_EN_HIZ) {
    /* Keep EN_ILIM and any lower limit. Leave charge and thermal controls alone. */
    uint8_t Target = (uint8_t)((Input & 0x40U) | Min32(Input & 0x3FU, InputCode(USB_DEFAULT_MA)));
    if (Io->Write(Io->Context, REG_INPUT, Target)) {
      Core->WriteFailures++;
      return MtkChargerCoreIoError;
    }
    if (Io->Read(Io->Context, REG_INPUT, &After) || After != Target) {
      Core->VerifyFailures++;
      return MtkChargerCoreVerifyError;
    }
    Input = After;
  }
  Core->Regs[REG_INPUT] = Input;
  Core->SinkIsolationOwned = 0;
  Core->HaveTarget = 0;
  return MtkChargerCoreOk;
}

/* An inherited boost may still be running after a failed adoption. Its
 * control belongs to the boost owner. */
static MTK_CHARGER_CORE_RESULT
DeferForBoost (MTK_CHARGER_CORE *Core)
{
  MtkChargerCoreForgetSource(Core);
  Core->HaveTarget = 0;
  Core->PinLevel = 0xFF;
  Core->VbusPresent = 0;
  Core->State = MtkChargerCoreBoosting;
  return MtkChargerCoreBoostUnowned;
}

MTK_CHARGER_CORE_RESULT
MtkChargerCorePoll (
  MTK_CHARGER_CORE *Core,
  const MTK_CHARGER_CORE_IO *Io,
  const MTK_CHARGER_CORE_INPUTS *Inputs
  )
{
  MTK_CHARGER_CORE_TARGET Target;
  MTK_CHARGER_CORE_RESULT Result;
  uint8_t WasPresent;
  uint8_t Changed = 0;
  uint8_t ChgStat;

  if (Core == NULL || Io == NULL || Inputs == NULL || Io->Read == NULL ||
      Io->Write == NULL || Io->WriteEnablePin == NULL || Io->DelayMs == NULL ||
      Io->NowMs == NULL) {
    return MtkChargerCoreInvalid;
  }
  Core->Polls++;
  WasPresent = Core->VbusPresent;
  Result = MtkChargerCoreSample(Core, Io);
  if (Result != MtkChargerCoreOk) {
    /* An unreadable interval can hide a disconnect and a new source. */
    MtkChargerCoreForgetSource(Core);
    Core->State = MtkChargerCoreFault;
    return Result;
  }
  if (!WasPresent || !Core->VbusPresent || !Inputs->InputValid || Inputs->OtgActive ||
      Inputs->Input.Kind == MtkChargerInputNone || Inputs->Input.Kind == MtkChargerInputVbusOnly ||
      (Inputs->Input.Flags & (MTK_CHARGER_INPUT_SOURCING | MTK_CHARGER_INPUT_SUSPEND_SINK |
                              MTK_CHARGER_INPUT_HARD_RESET))) {
    MtkChargerCoreForgetSource(Core);
  }
  /* Also while a boost runs: an expiring watchdog clears OTG_CONFIG. */
  (void)WriteMasked(Core, Io, REG_TIMER, REG07_TWD, 0U, &Changed);
  if (Inputs->OtgActive) {
    Core->State = MtkChargerCoreBoosting;
    return MtkChargerCoreOk;
  }
  if (MtkChargerCoreMaySourceVbus(Core->Regs[REG_CONTROL3], Core->Regs[REG_STATUS]))
    return DeferForBoost(Core);
  if (Inputs->InputValid && (Inputs->Input.Flags & MTK_CHARGER_INPUT_SUSPEND_SINK)) {
    Result = MtkChargerCoreSuspendInput(Core, Io);
    if (Result == MtkChargerCoreBoostUnowned) return DeferForBoost(Core);
    if (Result != MtkChargerCoreOk) {
      Core->State = MtkChargerCoreFault;
      return Result;
    }
    Core->State = Core->VbusPresent ? MtkChargerCoreNotCharging : MtkChargerCoreOffline;
    return MtkChargerCoreOk;
  }

  if (Core->VbusPresent && !WasPresent) {
    ProgramPrivate(Core, Io);
  }
  /* BC1.2 drives D+/D-: only for a Type-C source without PD, with a port
   * client that says the data lines are idle and has no BC1.2 result. An
   * accessory (VbusOnly) may carry analog audio on those lines. */
  if (Core->VbusPresent && !Core->Bc12Done && Inputs->InputValid &&
      !(Core->Regs[REG_CONTROL2] & REG02_FORCE_DPDM) &&
      !(Inputs->Input.Flags & (MTK_CHARGER_INPUT_DATA_ACTIVE | MTK_CHARGER_INPUT_SOURCING |
                               MTK_CHARGER_INPUT_HARD_RESET | MTK_CHARGER_INPUT_REQUESTING)) &&
      (Inputs->Input.Kind == MtkChargerInputTypec) &&
      Inputs->Input.Bc12 == MtkChargerBc12Unknown && Core->Bc12Attempts < 2U) {
    RunBc12(Core, Io);
    if (MtkChargerCoreMaySourceVbus(Core->Regs[REG_CONTROL3], Core->Regs[REG_STATUS]))
      return DeferForBoost(Core);
  }

  MtkChargerCorePolicy(Core, Inputs, &Target);
  /* Charge enable pin (GPIO48, active low) follows CHG_CFG like stock. */
  if (Core->PinLevel != (uint8_t)(Target.ChargeEnable ? 0U : 1U)) {
    if (Io->WriteEnablePin(Io->Context, (uint8_t)(Target.ChargeEnable ? 0U : 1U)) != 0) {
      Core->WriteFailures++;
      /* A lost GPIO target must not prevent a stop through the other
       * control path. Only clear CHG_CFG on a confirmed sink; never set
       * any other control after a failed pin write. */
      if (!Target.ChargeEnable && Core->VbusPresent &&
          !(Core->Regs[REG_CONTROL3] & REG03_OTG_CFG) &&
          (Core->Regs[REG_CONTROL3] & REG03_CHG_CFG)) {
        uint8_t Control;
        if (!WriteMasked(Core, Io, REG_CONTROL3, REG03_CHG_CFG | REG03_WD_RST, 0U, &Changed)) {
          if (Io->Read(Io->Context, REG_CONTROL3, &Control)) Core->ReadFailures++;
          else {
            Core->Regs[REG_CONTROL3] = Control;
            if (Control & REG03_CHG_CFG) Core->VerifyFailures++;
          }
        }
      }
      Core->HaveTarget = 0;
      Core->PinLevel = 0xFF;
      Core->State = MtkChargerCoreFault;
      return MtkChargerCoreIoError;
    }
    Core->PinLevel = (uint8_t)(Target.ChargeEnable ? 0U : 1U);
  }
  if (Program(Core, Io, &Target, &Changed) != 0 || (Changed && Verify(Core, Io) != 0)) {
    /* Leave the USB default in place. */
    MTK_CHARGER_CORE_TARGET Safe = Target;
    uint8_t Ignored = 0;
    Safe.InputMa = Min32(Target.InputMa, USB_DEFAULT_MA);
    Safe.ChargeMa = Min32(Target.ChargeMa, USB_DEFAULT_MA);
    Safe.Limits |= MTK_CHARGER_LIMIT_FALLBACK;
    (void)WriteMasked(Core, Io, REG_CHARGE, 0x7FU, ChargeCode(Safe.ChargeMa), &Ignored);
    (void)WriteMasked(Core, Io, REG_INPUT, 0xFFU, InputCode(Safe.InputMa), &Ignored);
    Core->Target = Safe;
    Core->HaveTarget = 1;
    Core->State = MtkChargerCoreFault;
    return MtkChargerCoreVerifyError;
  }
  Core->SinkIsolationOwned = 0;
  Core->Target = Target;
  Core->HaveTarget = 1;
  ChgStat = (uint8_t)((Core->Regs[REG_STATUS] >> 3) & 3U);
  if (!Core->VbusPresent) {
    Core->State = MtkChargerCoreOffline;
  } else if (!Target.ChargeEnable || ChgStat == 0U) {
    Core->State = MtkChargerCoreNotCharging;
  } else if (ChgStat == 3U) {
    Core->State = MtkChargerCoreDone;
  } else {
    Core->State = MtkChargerCoreCharging;
  }
  return MtkChargerCoreOk;
}
