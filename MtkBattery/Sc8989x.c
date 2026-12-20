/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * SouthChip SC89890H charger, chip layer: a port of
 * drivers/power/supply/sc8989x_charger.c ("sc8989x:<line>") with the stock
 * device tree values ("DT <property>"). See Sc8989x.h.
 */
#include "Sc8989x.h"

/* Part numbers the driver accepts, sc8989x:36-41, :1204-1205. */
#define PN_SC89890H 0x04 /* SC89890H_PN_NUM and SC89895_PN_NUM */
#define PN_SC8950   0x02 /* SC8950_PN_NUM */
#define PN_SC89890W 0x07 /* SC89890W_PN_NUM */

#define TRACK_300 3 /* SC8989X_TRACK_300 of enum vindpm_track, sc8989x:43-48 */

/* The hidden registers and their key, sc8989x:52-60. */
#define REG_KEY     0x7D /* SC8989X_REG7D */
#define KEY1        0x48 /* SC8989X_KEY1 */
#define KEY2        0x54 /* SC8989X_KEY2 */
#define KEY3        0x53 /* SC8989X_KEY3 */
#define KEY4        0x38 /* SC8989X_KEY4 */
#define REG_ADC_EN  0x87 /* SC8989X_ADC_EN */
#define REG_DPDM3   0x88 /* SC8989X_DPDM3 */
#define DPDM3_VALUE 0xF9 /* SC8989X_PRIVATE */

#define MAX_REG_NUM 0x14 /* sc8989x:62 */
#define BC12_VINDPM 5000 /* SC8989X_BC12_VINDPM, mV, sc8989x:65 */

/* enum sc8989x_vbus_stat, sc8989x:67-76. */
#define VBUS_STAT_NO_INPUT 0
#define VBUS_STAT_SDP      1
#define VBUS_STAT_CDP      2
#define VBUS_STAT_DCP      3
#define VBUS_STAT_HVDCP    4
#define VBUS_STAT_UNKOWN   5
#define VBUS_STAT_NONSTAND 6
#define VBUS_STAT_OTG      7

/* enum sc8989x_chg_stat, sc8989x:78-83. */
#define CHG_STAT_NOT_CHARGE  0
#define CHG_STAT_PRE_CHARGE  1
#define CHG_STAT_FAST_CHARGE 2
#define CHG_STAT_CHARGE_DONE 3

/* BC1.2 and the USB host role, sc8989x:928-930. */
#define BC12_AFTER_HOST_MS 600 /* SC8989X_BC12_AFTER_HOST_MS */
#define BC12_HOST_WAIT_MS  100 /* SC8989X_BC12_HOST_WAIT_MS */
#define BC12_HOST_WAITS    10  /* SC8989X_BC12_HOST_WAITS */

/* The stock device tree node sc8989x@6A, in the order sc8989x_init_device()
 * writes the values (sc8989x:2080-2101). They are register codes. */
#define DT_ICO_EN       0    /* DT sc,sc8989x,ico-en = <0> */
#define DT_HVDCP_EN     0    /* DT sc,sc8989x,hvdcp-en = <0> */
#define DT_AUTO_DPDM_EN 0    /* DT sc,sc8989x,auto-dpdm-en = <0> */
#define DT_VSYS_MIN     5    /* DT sc,sc8989x,vsys-min = <5> */
#define DT_VBATMIN_SEL  0    /* DT sc,sc8989x,vbatmin-sel = <0> */
#define DT_ITRICK       3    /* DT sc,sc8989x,itrick = <3> */
#define DT_ITERM        3    /* DT sc,sc8989x,iterm = <3> */
#define DT_VBAT_CV      0x26 /* DT sc,sc8989x,vbat-cv = <0x26>: 3840 + 38 * 16 = 4448 mV */
#define DT_VBAT_LOW     1    /* DT sc,sc8989x,vbat-low = <1> */
#define DT_VRECHG       0    /* DT sc,sc8989x,vrechg = <0> */
#define DT_EN_TERM      1    /* DT sc,sc8989x,en-term = <1> */
#define DT_STAT_DIS     0    /* DT sc,sc8989x,stat-dis = <0> */
#define DT_WD_TIME      0    /* DT sc,sc8989x,wd-time = <0>: watchdog off */
#define DT_EN_TIMER     0    /* DT sc,sc8989x,en-timer = <0>: safety timer off */
#define DT_CHARGE_TIMER 2    /* DT sc,sc8989x,charge-timer = <2> */
#define DT_BAT_COMP     0    /* DT sc,sc8989x,bat-comp = <0> */
#define DT_VCLAMP       0    /* DT sc,sc8989x,vclamp = <0> */
#define DT_VOTG         0x0C /* DT sc,sc8989x,votg = <0x0c>: 3900 + 12 * 100 = 5100 mV */
#define DT_IBOOST       3    /* DT sc,sc8989x,iboost = <3>: sc8989x_iboost[3] = 1400 mA (sc8989x:257-259) */
#define DT_VINDPM       0x12 /* DT sc,sc8989x,vindpm = <0x12>: 2600 + 18 * 100 = 4400 mV */
/* DT sc,sc8989x,force_vindpm is in the node and is not read by the driver
 * (sc8989x:2021-2042), so it is not written. */

/* enum sc8989x_fields and sc8989x_reg_fields[], sc8989x:93-122, :290-386. */
enum {
  F_EN_HIZ, F_EN_ILIM, F_IINDPM,
  F_DP_DRIVE, F_DM_DRIVE, F_VINDPM_OS,
  F_CONV_START, F_CONV_RATE, F_BOOST_FRE, F_ICO_EN, F_HVDCP_EN, F_FORCE_DPDM,
  F_AUTO_DPDM_EN,
  F_FORCE_DSEL, F_WD_RST, F_OTG_CFG, F_CHG_CFG, F_VSYS_MIN, F_VBATMIN_SEL,
  F_EN_PUMPX, F_ICC,
  F_ITC, F_ITERM,
  F_CV, F_VBAT_LOW, F_VRECHG,
  F_EN_ITERM, F_STAT_DIS, F_TWD, F_EN_TIMER, F_TCHG, F_JEITA_ISET,
  F_BAT_COMP, F_VCLAMP, F_TJREG,
  F_FORCE_ICO, F_TMR2X_EN, F_BATFET_DIS, F_JETTA_VSET_WARM, F_BATFET_DLY,
  F_BATFET_RST_EN, F_PUMPX_UP, F_PUMPX_DN,
  F_V_OTG, F_PFM_OTG_DIS, F_IBOOST_LIM,
  F_VBUS_STAT, F_CHG_STAT, F_PG_STAT, F_VSYS_STAT,
  F_BAT_FAULT,
  F_FORCE_VINDPM, F_VINDPM,
  F_ADC_VBAT,
  F_ADC_VSYS,
  F_VBUS_GD, F_ADC_VBUS,
  F_ADC_ICC,
  F_VINDPM_STAT, F_IINDPM_STAT,
  F_REG_RST, F_ICO_STAT, F_PN, F_NTC_PROFILE, F_DEV_VERSION,
  F_VBAT_REG_LSB,
  F_ADC_IBUS,
  F_DP3P3V_DM0V_EN,
  F_IIC_OPTION,
  F_VINDPM_TRACK,
  F_MAX_FIELDS
};

typedef struct {
  uint8_t Reg;
  uint8_t Lsb;
  uint8_t Msb;
} FIELD;

static const FIELD Fields[F_MAX_FIELDS] = {
  /* reg00 */
  [F_EN_HIZ] = {0x00, 7, 7},
  [F_EN_ILIM] = {0x00, 6, 6},
  [F_IINDPM] = {0x00, 0, 5},
  /* reg01 */
  [F_DP_DRIVE] = {0x01, 5, 7},
  [F_DM_DRIVE] = {0x01, 2, 4},
  [F_VINDPM_OS] = {0x01, 0, 0},
  /* reg02 */
  [F_CONV_START] = {0x02, 7, 7},
  [F_CONV_RATE] = {0x02, 6, 6},
  [F_BOOST_FRE] = {0x02, 5, 5},
  [F_ICO_EN] = {0x02, 4, 4},
  [F_HVDCP_EN] = {0x02, 3, 3},
  [F_FORCE_DPDM] = {0x02, 1, 1},
  [F_AUTO_DPDM_EN] = {0x02, 0, 0},
  /* reg03 */
  [F_FORCE_DSEL] = {0x03, 7, 7},
  [F_WD_RST] = {0x03, 6, 6},
  [F_OTG_CFG] = {0x03, 5, 5},
  [F_CHG_CFG] = {0x03, 4, 4},
  [F_VSYS_MIN] = {0x03, 1, 3},
  [F_VBATMIN_SEL] = {0x03, 0, 0},
  /* reg04 */
  [F_EN_PUMPX] = {0x04, 7, 7},
  [F_ICC] = {0x04, 0, 6},
  /* reg05 */
  [F_ITC] = {0x05, 4, 7},
  [F_ITERM] = {0x05, 0, 3},
  /* reg06 */
  [F_CV] = {0x06, 2, 7},
  [F_VBAT_LOW] = {0x06, 1, 1},
  [F_VRECHG] = {0x06, 0, 0},
  /* reg07 */
  [F_EN_ITERM] = {0x07, 7, 7},
  [F_STAT_DIS] = {0x07, 6, 6},
  [F_TWD] = {0x07, 4, 5},
  [F_EN_TIMER] = {0x07, 3, 3},
  [F_TCHG] = {0x07, 1, 2},
  [F_JEITA_ISET] = {0x07, 0, 0},
  /* reg08 */
  [F_BAT_COMP] = {0x08, 5, 7},
  [F_VCLAMP] = {0x08, 2, 4},
  [F_TJREG] = {0x08, 0, 1},
  /* reg09 */
  [F_FORCE_ICO] = {0x09, 7, 7},
  [F_TMR2X_EN] = {0x09, 6, 6},
  [F_BATFET_DIS] = {0x09, 5, 5},
  [F_JETTA_VSET_WARM] = {0x09, 4, 4},
  [F_BATFET_DLY] = {0x09, 3, 3},
  [F_BATFET_RST_EN] = {0x09, 2, 2},
  [F_PUMPX_UP] = {0x09, 1, 1},
  [F_PUMPX_DN] = {0x09, 0, 0},
  /* reg0A */
  [F_V_OTG] = {0x0A, 4, 7},
  [F_PFM_OTG_DIS] = {0x0A, 3, 3},
  [F_IBOOST_LIM] = {0x0A, 0, 2},
  /* reg0B */
  [F_VBUS_STAT] = {0x0B, 5, 7},
  [F_CHG_STAT] = {0x0B, 3, 4},
  [F_PG_STAT] = {0x0B, 2, 2},
  [F_VSYS_STAT] = {0x0B, 0, 0},
  /* reg0C */
  [F_BAT_FAULT] = {0x0C, 3, 3},
  /* reg0D */
  [F_FORCE_VINDPM] = {0x0D, 7, 7},
  [F_VINDPM] = {0x0D, 0, 6},
  /* reg0E */
  [F_ADC_VBAT] = {0x0E, 0, 6},
  /* reg0F */
  [F_ADC_VSYS] = {0x0F, 0, 6},
  /* reg11 */
  [F_VBUS_GD] = {0x11, 7, 7},
  [F_ADC_VBUS] = {0x11, 0, 6},
  /* reg12 */
  [F_ADC_ICC] = {0x12, 0, 6},
  /* reg13 */
  [F_VINDPM_STAT] = {0x13, 7, 7},
  [F_IINDPM_STAT] = {0x13, 6, 6},
  /* reg14 */
  [F_REG_RST] = {0x14, 7, 7},
  [F_ICO_STAT] = {0x14, 6, 6},
  [F_PN] = {0x14, 3, 5},
  [F_NTC_PROFILE] = {0x14, 2, 2},
  [F_DEV_VERSION] = {0x14, 0, 1},
  /* reg40 */
  [F_VBAT_REG_LSB] = {0x40, 6, 6},
  /* reg86 */
  [F_ADC_IBUS] = {0x86, 1, 7},
  /* reg83 */
  [F_DP3P3V_DM0V_EN] = {0x83, 5, 5},
  /* reg82 */
  [F_IIC_OPTION] = {0x82, 0, 1},
  /* reg85 */
  [F_VINDPM_TRACK] = {0x85, 1, 2},
};

/*
 * sc8989x_reg_range_ary[], sc8989x:273-287: the ranges a ported function
 * converts through, {min, max, step, offset}. round_up is false in every row.
 * The rows nothing here converts through are not carried: IBOOST (a table),
 * ITRICK, ITERM, VBAT, VSYS, VOTG; the device tree gives those as register
 * codes, and their setters have no caller among the loaded modules.
 */
enum {
  R_IINDPM, R_ICHG, R_VBAT_REG, R_VINDPM, R_VBUS, R_IBUS, R_ICC, R_MAX
};

typedef struct {
  uint32_t Min;
  uint32_t Max;
  uint32_t Step;
  uint32_t Offset;
} RANGE;

static const RANGE Ranges[R_MAX] = {
  [R_IINDPM] = {100, 3250, 50, 100},     /* mA */
  [R_ICHG] = {0, 5040, 60, 0},           /* mA */
  [R_VBAT_REG] = {3840, 4848, 16, 3840}, /* mV */
  [R_VINDPM] = {3900, 15300, 100, 2600}, /* mV */
  [R_VBUS] = {2600, 15300, 100, 2600},   /* mV */
  [R_IBUS] = {0, 6350, 50, 0},           /* mA */
  [R_ICC] = {0, 6350, 50, 0},            /* mA */
};

/* val2reg(), sc8989x:446-475, the branch for a range without a table. */
static uint8_t
Val2Reg(int Id, uint32_t Val)
{
  const RANGE *Range = &Ranges[Id];

  if (Val <= Range->Min) {
    return (uint8_t)((Range->Min - Range->Offset) / Range->Step);
  }
  if (Val >= Range->Max) {
    return (uint8_t)((Range->Max - Range->Offset) / Range->Step);
  }
  return (uint8_t)((Val - Range->Offset) / Range->Step);
}

/* reg2val(), sc8989x:477-483, the same branch. */
static uint32_t
Reg2Val(int Id, uint8_t Reg)
{
  const RANGE *Range = &Ranges[Id];

  return Range->Offset + Range->Step * Reg;
}

/* sc8989x_regmap_read(), sc8989x:415-432: the value is stored on success only. */
static int
RegRead(SC8989X *Chip, uint8_t Reg, int *Val)
{
  uint8_t Byte = 0;
  int Ret = Chip->Io.Read(Chip->Io.Context, Reg, &Byte);

  if (Ret != 0) {
    return Ret;
  }
  *Val = Byte;
  return 0;
}

/*
 * sc8989x_regmap_write(), sc8989x:393-413: a write to REG02 while the chip
 * still runs a BC1.2 detection (FORCE_DPDM reads 1) must not restart it, so
 * bit 1 is cleared from such a write. The Linux test is "(read result & 2)":
 * a failed read counts as set too, because both errors the I2C driver returns,
 * -ENXIO and -ETIMEDOUT (i2c-mt65xx.c:2392, :1953, :2380), have bit 1 set.
 */
static int
RegWrite(SC8989X *Chip, uint8_t Reg, uint8_t Val)
{
  if (Reg == 0x02) {
    uint8_t Now = 0;

    if (Chip->Io.Read(Chip->Io.Context, Reg, &Now) != 0 || (Now & 0x02) != 0) {
      Val &= 0xFD;
    }
  }
  return Chip->Io.Write(Chip->Io.Context, Reg, Val);
}

static uint8_t
FieldMask(const FIELD *Field)
{
  return (uint8_t)(((1u << (Field->Msb - Field->Lsb + 1)) - 1u) << Field->Lsb);
}

/* sc8989x_field_read(), sc8989x:486-497 (regmap_field_read). */
static int
FieldRead(SC8989X *Chip, int Id, int *Val)
{
  const FIELD *Field = &Fields[Id];
  int Reg = 0;
  int Ret = RegRead(Chip, Field->Reg, &Reg);

  if (Ret != 0) {
    return Ret;
  }
  *Val = (Reg & FieldMask(Field)) >> Field->Lsb;
  return 0;
}

/*
 * sc8989x_field_write(), sc8989x:499-510 (regmap_field_write): read the
 * register and write it back only when the field changes
 * (drivers/base/regmap/regmap.c:3265-3276).
 */
static int
FieldWrite(SC8989X *Chip, int Id, int Val)
{
  const FIELD *Field = &Fields[Id];
  uint8_t Mask = FieldMask(Field);
  int Orig = 0;
  uint8_t Tmp;
  int Ret = RegRead(Chip, Field->Reg, &Orig);

  if (Ret != 0) {
    return Ret;
  }
  Tmp = (uint8_t)((Orig & ~Mask) | (((unsigned)Val << Field->Lsb) & Mask));
  if (Tmp != (uint8_t)Orig) {
    Ret = RegWrite(Chip, Field->Reg, Tmp);
  }
  return Ret;
}

/* The Linux delayed works. */
static void
WorkSchedule(SC8989X *Chip, SC8989X_WORK *Work, uint32_t DelayMs)
{
  /* schedule_delayed_work(): nothing while the work is pending */
  if (Work->Pending) {
    return;
  }
  Work->Pending = 1;
  Work->DueMs = Chip->Io.NowMs(Chip->Io.Context) + DelayMs;
}

static void
WorkMod(SC8989X *Chip, SC8989X_WORK *Work, uint32_t DelayMs)
{
  /* mod_delayed_work(): the new time replaces a pending one */
  Work->Pending = 1;
  Work->DueMs = Chip->Io.NowMs(Chip->Io.Context) + DelayMs;
}

static void
WorkCancel(SC8989X_WORK *Work)
{
  /* cancel_delayed_work_sync() */
  Work->Pending = 0;
}

/* sc8989x_set_key(), sc8989x:513-519. */
static int
SetKey(SC8989X *Chip)
{
  (void)RegWrite(Chip, REG_KEY, KEY1);
  (void)RegWrite(Chip, REG_KEY, KEY2);
  (void)RegWrite(Chip, REG_KEY, KEY3);
  return RegWrite(Chip, REG_KEY, KEY4);
}

/* sc8989x_get_key_status(), sc8989x:521-533: the value, negative on error. */
static int
GetKeyStatus(SC8989X *Chip)
{
  int Val = 0;

  if (RegRead(Chip, REG_KEY, &Val) != 0) {
    return -1;
  }
  return Val;
}

/* sc8989x_set_wa(), sc8989x:535-550. */
static int
SetWa(SC8989X *Chip)
{
  int Val = 0;

  if (RegRead(Chip, REG_DPDM3, &Val) != 0) {
    (void)SetKey(Chip);
  }
  (void)RegWrite(Chip, REG_DPDM3, DPDM3_VALUE);
  return SetKey(Chip);
}

/* sc8989x_set_iic_option(), sc8989x:552-567. */
static int
SetIicOption(SC8989X *Chip)
{
  int Val = 0;

  if (FieldRead(Chip, F_IIC_OPTION, &Val) != 0) {
    (void)SetKey(Chip);
  }
  (void)FieldWrite(Chip, F_IIC_OPTION, 0);
  return SetKey(Chip);
}

/* sc8989x_adc_ibus_en(), sc8989x:569-586. */
static int
AdcIbusEn(SC8989X *Chip, int En)
{
  int Val = 0;

  if (RegRead(Chip, REG_ADC_EN, &Val) != 0) {
    (void)SetKey(Chip);
  }
  (void)RegRead(Chip, REG_ADC_EN, &Val);
  Val = En ? (Val | 0x04) : (Val & ~0x04);
  (void)RegWrite(Chip, REG_ADC_EN, (uint8_t)Val);
  return SetKey(Chip);
}

/* sc8989x_get_adc_ibus(), sc8989x:588-628. */
static int
GetAdcIbus(SC8989X *Chip, int *Val)
{
  int Ret;
  int Reg = 0;
  int ChgStat = 0;
  int Unlocked;

  (void)FieldRead(Chip, F_CHG_STAT, &ChgStat);

  /* one shot conversion */
  (void)FieldWrite(Chip, F_CONV_RATE, 0);
  (void)FieldWrite(Chip, F_CONV_START, 1);
  Chip->Io.SleepMs(Chip->Io.Context, 25);

  /* ADC_IBUS (0x86) is behind the 0x7D key: unlock first; the key write at
   * the end locks again. */
  Unlocked = GetKeyStatus(Chip) == 0;
  if (Unlocked) {
    (void)SetKey(Chip);
  }
  Ret = FieldRead(Chip, F_ADC_IBUS, &Reg);
  if (Ret != 0 && !Unlocked) {
    /* the key state was unknown: unlock and read again */
    (void)SetKey(Chip);
    (void)FieldRead(Chip, F_ADC_IBUS, &Reg);
  }
  *Val = (int)Reg2Val(R_IBUS, (uint8_t)Reg);

  /* back to continuous conversion */
  (void)FieldWrite(Chip, F_CONV_RATE, 1);
  if (!ChgStat) {
    *Val = 0;
  }
  (void)SetKey(Chip);
  return 0;
}

/* __sc8989x_get_adc(), sc8989x:640-683, for the channels sc8989x_get_vbus(),
 * sc8989x_get_ibus() and sc8989x_get_ibat() ask for. */
typedef enum {
  AdcVbus, /* SC8989X_ADC_VBUS */
  AdcIcc,  /* SC8989X_ADC_ICC */
  AdcIbus, /* SC8989X_ADC_IBUS */
} ADC_CHANNEL;

static int
GetAdcRaw(SC8989X *Chip, ADC_CHANNEL Chan, int *Val)
{
  int RegVal = 0;
  int Continuous = 0;

  (void)FieldRead(Chip, F_CONV_RATE, &Continuous); /* sc8989x_adc_continuous(), :647 */
  Chip->Io.SleepMs(Chip->Io.Context, 20);         /* :648 */
  if (Chan == AdcIbus) {
    (void)GetAdcIbus(Chip, Val);
    return 0;
  }
  if (FieldRead(Chip, Chan == AdcVbus ? F_ADC_VBUS : F_ADC_ICC, &RegVal) != 0) {
    return SC8989X_EINVAL;
  }
  *Val = (int)Reg2Val(Chan == AdcVbus ? R_VBUS : R_ICC, (uint8_t)RegVal);
  return 0;
}

/* sc8989x_set_hiz(), sc8989x:685-690. */
static int
SetHiz(SC8989X *Chip, int Enable)
{
  return FieldWrite(Chip, F_EN_HIZ, Enable ? 1 : 0);
}

/* sc8989x_set_iindpm(), sc8989x:692-699. */
static int
SetIindpm(SC8989X *Chip, int MilliAmps)
{
  int RegVal = Val2Reg(R_IINDPM, (uint32_t)MilliAmps);

  (void)FieldWrite(Chip, F_EN_ILIM, 0);
  return FieldWrite(Chip, F_IINDPM, RegVal);
}

/* sc8989x_set_dpdm_hiz(), sc8989x:716-720. */
static int
SetDpdmHiz(SC8989X *Chip)
{
  (void)FieldWrite(Chip, F_DP_DRIVE, 0);
  return FieldWrite(Chip, F_DM_DRIVE, 0);
}

/* sc8989x_set_chg_enable(), sc8989x:727-737. */
static int
SetChgEnable(SC8989X *Chip, int Enable)
{
  (void)SetHiz(Chip, 0);
  /* the charge enable pin is active low */
  (void)Chip->Io.SetPin(Chip->Io.Context, Sc8989xPinChargeEnable, Enable ? 0 : 1);
  return FieldWrite(Chip, F_CHG_CFG, Enable ? 1 : 0);
}

/* sc8989x_set_otg_enable(), sc8989x:766-774. */
static int
SetOtgEnable(SC8989X *Chip, int Enable)
{
  (void)Chip->Io.SetPin(Chip->Io.Context, Sc8989xPinOtgEnable, Enable ? 1 : 0);
  return FieldWrite(Chip, F_OTG_CFG, Enable ? 1 : 0);
}

/* sc8989x_set_ichg(), sc8989x:783-788. */
static int
SetIchg(SC8989X *Chip, int MilliAmps)
{
  return FieldWrite(Chip, F_ICC, Val2Reg(R_ICHG, (uint32_t)MilliAmps));
}

/* sc8989x_set_vindpm(), sc8989x:868-884. */
static int
SetVindpm(SC8989X *Chip, int MilliVolts)
{
  if (MilliVolts == 0 && Chip->Bc12Detect) {
    MilliVolts = BC12_VINDPM;
  } else {
    Chip->Vindpm = MilliVolts;
  }
  (void)FieldWrite(Chip, F_FORCE_VINDPM, 1);
  return FieldWrite(Chip, F_VINDPM, Val2Reg(R_VINDPM, (uint32_t)MilliVolts));
}

/* sc8989x_set_vindpm_track(), sc8989x:1231-1246. */
static int
SetVindpmTrack(SC8989X *Chip, int Track)
{
  int Val = 0;

  /* unlock the hidden registers unless they already are */
  if (GetKeyStatus(Chip) == 0) {
    (void)SetKey(Chip);
  }
  (void)FieldWrite(Chip, F_VINDPM_TRACK, Track);
  (void)FieldRead(Chip, F_VINDPM_TRACK, &Val);
  return SetKey(Chip);
}

/* sc8989x_bc12_held_by_host(), sc8989x:1016-1028. The role source that does
 * not exist yet counts as not host; the UsbHostRole callback reports that. */
static int
Bc12HeldByHost(SC8989X *Chip)
{
  int Host = Chip->Io.UsbHostRole(Chip->Io.Context) > 0;

  if (Host) {
    Chip->Bc12Pending = 1;
  }
  return Host;
}

/* sc8989x_bc12_after_host_skip(), sc8989x:1054-1081. */
static int
Bc12AfterHostSkip(SC8989X *Chip)
{
  int Skip = 0;

  if (!Chip->Bc12AfterHost) {
    return 0;
  }
  if (!Chip->Bc12Pending || Chip->Io.UsbDeviceRole(Chip->Io.Context) > 0) {
    Chip->Bc12AfterHost = 0;
    Chip->Bc12Pending = 0;
    Skip = 1;
  } else if (!Chip->Io.UsbIsDevice(Chip->Io.Context) &&
             Chip->Bc12HostWaits++ < BC12_HOST_WAITS) {
    WorkMod(Chip, &Chip->ForceDetectWork, BC12_HOST_WAIT_MS);
    Skip = 1;
  } else {
    Chip->Bc12AfterHost = 0;
  }
  return Skip;
}

/* sc8989x_set_type_without_bc12(), sc8989x:1090-1098. */
static void
SetTypeWithoutBc12(SC8989X *Chip)
{
  if (Chip->Bc12Valid) {
    return;
  }
  Chip->PsyUsbType = Sc8989xUsbDcp;
  Chip->ChgType = Sc8989xSupplyUsbDcp;
  Chip->PsyType = Sc8989xSupplyUsbDcp;
}

/* sc8989x_force_dpdm(), sc8989x:1100-1146. */
static int
ForceDpdm(SC8989X *Chip)
{
  int Ret;
  int HvdcpEn = 0;
  uint8_t Val = 0;

  /* a detection queued just before the charger went away */
  if (!Chip->VbusGood) {
    return 0;
  }
  if (Bc12HeldByHost(Chip)) {
    SetTypeWithoutBc12(Chip);
    Chip->SupplyChanged = 1;
    return 0;
  }
  Chip->Bc12Pending = 0; /* sc8989x_clear_bc12_pending() */

  Chip->Io.DetectInit(Chip->Io.Context);
  Chip->Io.SleepMs(Chip->Io.Context, 20);

  if (Chip->Bc12Detect) {
    return SC8989X_EBUSY;
  }
  Chip->Bc12Detect = 1;

  /* HVDCP detection makes BC1.2 take longer */
  Ret = FieldRead(Chip, F_HVDCP_EN, &HvdcpEn);
  WorkSchedule(Chip, &Chip->Bc12TimeoutWork, HvdcpEn ? 3400 : 900);

  /* Raw access, not through the REG02 rule: this is the write that starts
   * the detection (sc8989x:1141-1142). When the read fails Linux writes the
   * error code's bits; there is no such value here, so nothing is written. */
  if (Chip->Io.Read(Chip->Io.Context, 0x02, &Val) == 0) {
    (void)Chip->Io.Write(Chip->Io.Context, 0x02, (uint8_t)(Val | 0x02));
  }
  Chip->PowerGood = 0;
  return Ret;
}

/* sc8989x_get_charger_type(), sc8989x:1819-1908. The pr_swap branch
 * (:1824-1829) needs a write of 7 to the ONLINE property, which no loaded
 * module makes (mtk_chg_type_det.c:85 writes the attach state 0..6). */
static int
GetChargerType(SC8989X *Chip)
{
  int Ret;
  int RegVal = 0;

  Ret = FieldRead(Chip, F_PG_STAT, &RegVal);
  if (Ret == 0 && RegVal == 0) {
    Chip->PsyUsbType = Sc8989xUsbUnknown;
    Chip->ChgType = Sc8989xSupplyUnknown;
    Chip->PsyType = Sc8989xSupplyUsb;
    goto Release;
  }

  if (!Chip->Bc12Valid && Bc12HeldByHost(Chip)) {
    SetTypeWithoutBc12(Chip);
    goto Release;
  }

  Ret = FieldRead(Chip, F_VBUS_STAT, &RegVal);
  if (Ret != 0) {
    goto Release;
  }

  switch (RegVal) {
    case VBUS_STAT_NO_INPUT:
      Chip->PsyUsbType = Sc8989xUsbUnknown;
      Chip->ChgType = Sc8989xSupplyUnknown;
      Chip->PsyType = Sc8989xSupplyUsb;
      return Ret;
    case VBUS_STAT_SDP:
      Chip->PsyUsbType = Sc8989xUsbSdp;
      Chip->ChgType = Sc8989xSupplyUsb;
      Chip->PsyType = Sc8989xSupplyUsb;
      break;
    case VBUS_STAT_CDP:
      Chip->PsyUsbType = Sc8989xUsbCdp;
      Chip->ChgType = Sc8989xSupplyUsbCdp;
      Chip->PsyType = Sc8989xSupplyUsbCdp;
      break;
    case VBUS_STAT_DCP:
    case VBUS_STAT_HVDCP:
      Chip->PsyUsbType = Sc8989xUsbDcp;
      Chip->ChgType = Sc8989xSupplyUsbDcp;
      (void)SetIindpm(Chip, 2000);
      Chip->PsyType = Sc8989xSupplyUsbDcp;
      break;
    case VBUS_STAT_UNKOWN:
      Chip->PsyUsbType = Sc8989xUsbDcp;
      Chip->ChgType = Sc8989xSupplyUsbDcp;
      Chip->PsyType = Sc8989xSupplyUsbDcp;
      if (Chip->ForceDetectCount < 2) {
        WorkSchedule(Chip, &Chip->ForceDetectWork, 100);
        return Ret;
      }
      break;
    case VBUS_STAT_NONSTAND:
      Chip->PsyUsbType = Sc8989xUsbDcp;
      Chip->ChgType = Sc8989xSupplyUsbDcp;
      Chip->PsyType = Sc8989xSupplyUsbDcp;
      break;
    default:
      Chip->PsyUsbType = Sc8989xUsbUnknown;
      Chip->ChgType = Sc8989xSupplyUnknown;
      Chip->PsyType = Sc8989xSupplyUsb;
      break;
  }

  if (Chip->ChgType != Sc8989xSupplyUnknown) {
    Chip->Bc12Valid = 1;
    Chip->Bc12Pending = 0;
  }

Release:
  Chip->Io.DetectRelease(Chip->Io.Context);
  return Ret;
}

/* sc8989x_inserted_irq(), sc8989x:1910-1924. */
static void
InsertedIrq(SC8989X *Chip)
{
  (void)SetVindpmTrack(Chip, TRACK_300);
  (void)SetVindpm(Chip, 4600);
  Chip->ForceDetectCount = 0;
  if (!DT_AUTO_DPDM_EN) {
    WorkSchedule(Chip, &Chip->ForceDetectWork, 100);
  }
}

/* sc8989x_removed_irq(), sc8989x:1926-1947. */
static void
RemovedIrq(SC8989X *Chip)
{
  Chip->Bc12Pending = 0;
  Chip->Bc12AfterHost = 0;
  WorkCancel(&Chip->ForceDetectWork);
  WorkCancel(&Chip->Bc12TimeoutWork);
  Chip->Bc12Detect = 0;
  Chip->ForceDpdmRetried = 0;
  Chip->Bc12Valid = 0;

  (void)SetDpdmHiz(Chip);
  (void)SetIindpm(Chip, 500);
  (void)SetIchg(Chip, 500);
}

/* sc8989x_force_detection_dwork_handler(), sc8989x:1745-1761. */
static void
ForceDetectionWork(SC8989X *Chip)
{
  if (Bc12AfterHostSkip(Chip)) {
    return;
  }
  if (ForceDpdm(Chip) != 0) {
    return;
  }
  Chip->ForceDetectCount++;
}

/* sc8989x_bc12_timeout_dwork_handler(), sc8989x:1768-1792: BC1.2 did not
 * report a result in time; if the chip still reports no input and no power
 * good while FORCE_DPDM is set, the detection runs once more. */
static void
Bc12TimeoutWork(SC8989X *Chip)
{
  int VbusStat = 0;
  int Force = 0;
  int PgStat = 0;

  (void)FieldRead(Chip, F_VBUS_STAT, &VbusStat);
  (void)FieldRead(Chip, F_PG_STAT, &PgStat);
  (void)RegRead(Chip, 0x02, &Force);
  Force &= 0x02;

  Chip->Bc12Detect = 0;

  if (Force && !VbusStat && !PgStat && !Chip->ForceDpdmRetried) {
    (void)ForceDpdm(Chip);
    Chip->ForceDpdmRetried = 1;
  }
}

/* sc8989x_dump_register(), sc8989x:1215-1229: reads REG00..REG14. */
int
Sc8989xDumpRegisters(SC8989X *Chip)
{
  int I;
  int Val = 0;

  for (I = 0; I <= MAX_REG_NUM; I++) {
    int Ret = RegRead(Chip, (uint8_t)I, &Val);

    if (Ret != 0) {
      return Ret;
    }
  }
  return 0;
}

/* sc8989x_init_device(), sc8989x:2072-2139. */
static int
InitDevice(SC8989X *Chip)
{
  static const struct {
    uint8_t Field;
    uint8_t Value;
  } Props[] = {
    {F_ICO_EN, DT_ICO_EN},
    {F_HVDCP_EN, DT_HVDCP_EN},
    {F_AUTO_DPDM_EN, DT_AUTO_DPDM_EN},
    {F_VSYS_MIN, DT_VSYS_MIN},
    {F_VBATMIN_SEL, DT_VBATMIN_SEL},
    {F_ITC, DT_ITRICK},
    {F_ITERM, DT_ITERM},
    {F_CV, DT_VBAT_CV},
    {F_VBAT_LOW, DT_VBAT_LOW},
    {F_VRECHG, DT_VRECHG},
    {F_EN_ITERM, DT_EN_TERM},
    {F_STAT_DIS, DT_STAT_DIS},
    {F_TWD, DT_WD_TIME},
    {F_EN_TIMER, DT_EN_TIMER},
    {F_TCHG, DT_CHARGE_TIMER},
    {F_BAT_COMP, DT_BAT_COMP},
    {F_VCLAMP, DT_VCLAMP},
    {F_V_OTG, DT_VOTG},
    {F_IBOOST_LIM, DT_IBOOST},
    {F_VINDPM, DT_VINDPM},
  };
  unsigned I;

  /* both pins low: charging enabled (active low), OTG off (:2103-2119) */
  (void)Chip->Io.SetPin(Chip->Io.Context, Sc8989xPinChargeEnable, 0);
  (void)Chip->Io.SetPin(Chip->Io.Context, Sc8989xPinOtgEnable, 0);

  (void)FieldWrite(Chip, F_REG_RST, 1); /* :2122 */

  for (I = 0; I < sizeof(Props) / sizeof(Props[0]); I++) {
    (void)FieldWrite(Chip, Props[I].Field, Props[I].Value); /* :2124-2127 */
  }

  (void)FieldWrite(Chip, F_CONV_RATE, 1); /* continuous ADC conversion, :2130 */
  (void)AdcIbusEn(Chip, 1);               /* :2131 */
  (void)SetWa(Chip);                      /* :2132 */
  (void)SetIindpm(Chip, 500);             /* :2133 */
  (void)SetIchg(Chip, 500);               /* :2134 */
  (void)SetIicOption(Chip);               /* :2135 */

  return Sc8989xDumpRegisters(Chip);      /* :2137-2138 */
}

int
Sc8989xProbe(SC8989X *Chip, const SC8989X_IO *Io)
{
  static const SC8989X Zero;
  int Val = 0;
  int Ret;

  if (!Chip || !Io || !Io->Read || !Io->Write || !Io->SetPin || !Io->SleepMs ||
      !Io->NowMs || !Io->DetectInit || !Io->DetectRelease || !Io->UsbHostRole ||
      !Io->UsbDeviceRole || !Io->UsbIsDevice) {
    return SC8989X_EINVAL;
  }
  *Chip = Zero;                     /* devm_kzalloc(), sc8989x:2498 */
  Chip->Io = *Io;
  Chip->PsyType = Sc8989xSupplyUsb; /* sc8989x_psy_desc.type, sc8989x:2408 */

  /* sc8989x_detect_device(), sc8989x:1197-1213 */
  Ret = FieldRead(Chip, F_PN, &Val);
  if (Ret != 0 || !(Val == PN_SC89890H || Val == PN_SC8950 || Val == PN_SC89890W)) {
    return SC8989X_ENODEV;
  }
  Chip->DevId = (uint8_t)Val;

  return InitDevice(Chip);
}

void
Sc8989xDetermineInitialStatus(SC8989X *Chip)
{
  Sc8989xInterrupt(Chip);
  (void)Sc8989xDumpRegisters(Chip); /* sc8989x:2592 */
}

/* sc8989x_irq_handler(), sc8989x:1949-2010. The hiz_cut_flag return at
 * :1959-1962 is not carried: the flag is set by the enable_hz op alone, and
 * no loaded module calls it (only mtk_pe5_hal.c does). */
void
Sc8989xInterrupt(SC8989X *Chip)
{
  int RegVal = 0;
  int TruePowerGood = 0;
  int PrevVbusGd;

  (void)FieldRead(Chip, F_VBUS_GD, &RegVal);
  if (FieldRead(Chip, F_PG_STAT, &TruePowerGood) != 0) {
    return;
  }

  PrevVbusGd = Chip->VbusGood;
  Chip->VbusGood = !!RegVal;

  if (!PrevVbusGd && Chip->VbusGood) {
    if (DT_AUTO_DPDM_EN && !Bc12HeldByHost(Chip)) {
      Chip->Io.DetectInit(Chip->Io.Context);
    }
    InsertedIrq(Chip);
    Chip->TrueOnline = Chip->VbusGood;
  } else if (PrevVbusGd && !Chip->VbusGood) {
    RemovedIrq(Chip);
    (void)GetChargerType(Chip);
    Chip->TrueOnline = Chip->VbusGood;
  }

  /* power good rose: BC1.2 finished */
  if (!Chip->PowerGood && TruePowerGood) {
    WorkCancel(&Chip->Bc12TimeoutWork);
    Chip->Bc12Detect = 0;
    Chip->ForceDpdmRetried = 0;
    (void)SetVindpm(Chip, Chip->Vindpm);
    (void)GetChargerType(Chip);
  }
  Chip->PowerGood = TruePowerGood;

  Chip->SupplyChanged = 1;          /* power_supply_changed(sc->psy), :2006 */
  (void)Sc8989xDumpRegisters(Chip); /* :2008 */
}

int
Sc8989xNextWorkMs(const SC8989X *Chip, uint64_t *DueMs)
{
  const SC8989X_WORK *Force = &Chip->ForceDetectWork;
  const SC8989X_WORK *Timeout = &Chip->Bc12TimeoutWork;

  if (Force->Pending && (!Timeout->Pending || Force->DueMs <= Timeout->DueMs)) {
    *DueMs = Force->DueMs;
    return 1;
  }
  if (Timeout->Pending) {
    *DueMs = Timeout->DueMs;
    return 1;
  }
  return 0;
}

void
Sc8989xRunDueWork(SC8989X *Chip)
{
  for (;;) {
    uint64_t Now = Chip->Io.NowMs(Chip->Io.Context);
    SC8989X_WORK *Force = &Chip->ForceDetectWork;
    SC8989X_WORK *Timeout = &Chip->Bc12TimeoutWork;
    int ForceDue = Force->Pending && Force->DueMs <= Now;
    int TimeoutDue = Timeout->Pending && Timeout->DueMs <= Now;

    /* A work stops being pending when its handler starts, so the handler
     * can queue it again. */
    if (ForceDue && (!TimeoutDue || Force->DueMs <= Timeout->DueMs)) {
      Force->Pending = 0;
      ForceDetectionWork(Chip);
    } else if (TimeoutDue) {
      Timeout->Pending = 0;
      Bc12TimeoutWork(Chip);
    } else {
      break;
    }
  }
}

/* sc8989x_extcon_dwork_handler(), sc8989x:1030-1047: when the role source
 * is found with the port in host role, BC1.2 is owed for when it ends. */
void
Sc8989xUsbRoleSourceFound(SC8989X *Chip)
{
  if (Chip->Io.UsbHostRole(Chip->Io.Context) > 0) {
    Chip->Bc12Pending = 1;
  }
}

/* sc8989x_usb_host_notifier(), sc8989x:934-965. */
void
Sc8989xUsbHostChanged(SC8989X *Chip, int HostActive)
{
  if (HostActive) {
    if (Chip->VbusGood) {
      Chip->Bc12Pending = 1;
    }
  } else if (Chip->Bc12Pending && Chip->VbusGood) {
    Chip->ForceDetectCount = 0;
    Chip->Bc12AfterHost = 1;
    Chip->Bc12HostWaits = 0;
    WorkMod(Chip, &Chip->ForceDetectWork, BC12_AFTER_HOST_MS);
  }
}

void
Sc8989xShutdown(SC8989X *Chip)
{
  (void)FieldWrite(Chip, F_REG_RST, 1);
}

/* sc8989x_plug_out(), sc8989x:1258-1270. sc8989x_plug_in() does nothing
 * (:1249-1256), so there is no plug-in entry. */
int
Sc8989xPlugOut(SC8989X *Chip)
{
  return SetChgEnable(Chip, 0);
}

/* sc8989x_is_enabled() / sc8989x_check_chg_enabled(), sc8989x:739-751, :1272-1282. */
int
Sc8989xIsEnabled(SC8989X *Chip, int *Enabled)
{
  int RegVal = 0;
  int Ret = FieldRead(Chip, F_CHG_CFG, &RegVal);

  if (Ret != 0) {
    return Ret;
  }
  *Enabled = !!RegVal;
  return 0;
}

/* sc8989x_enable(), sc8989x:1284-1298. */
int
Sc8989xEnable(SC8989X *Chip, int Enable)
{
  int Enabled = 0;

  (void)Sc8989xIsEnabled(Chip, &Enabled); /* :1290 */
  return SetChgEnable(Chip, Enable);
}

/* sc8989x_set_charging_current(), sc8989x:1314-1321. */
int
Sc8989xSetChargingCurrent(SC8989X *Chip, uint32_t MicroAmps)
{
  return SetIchg(Chip, (int)(MicroAmps / 1000));
}

/* sc8989x_get_charging_current() / sc8989x_get_ichg(), sc8989x:790-802, :1300-1312. */
int
Sc8989xGetChargingCurrent(SC8989X *Chip, uint32_t *MicroAmps)
{
  int RegVal = 0;
  int Ret = FieldRead(Chip, F_ICC, &RegVal);

  if (Ret == 0) {
    *MicroAmps = Reg2Val(R_ICHG, (uint8_t)RegVal) * 1000;
  }
  return Ret;
}

/* sc8989x_set_input_current(), sc8989x:1339-1346. */
int
Sc8989xSetInputCurrent(SC8989X *Chip, uint32_t MicroAmps)
{
  return SetIindpm(Chip, (int)(MicroAmps / 1000));
}

/* sc8989x_get_input_current() / sc8989x_get_iindpm(), sc8989x:701-714, :1323-1337. */
int
Sc8989xGetInputCurrent(SC8989X *Chip, uint32_t *MicroAmps)
{
  int RegVal = 0;
  int Ret = FieldRead(Chip, F_IINDPM, &RegVal);

  if (Ret == 0) {
    *MicroAmps = Reg2Val(R_IINDPM, (uint8_t)RegVal) * 1000;
  }
  return Ret;
}

/* sc8989x_set_constant_voltage() / sc8989x_set_vbat(), sc8989x:846-851, :1364-1371. */
int
Sc8989xSetConstantVoltage(SC8989X *Chip, uint32_t MicroVolts)
{
  return FieldWrite(Chip, F_CV, Val2Reg(R_VBAT_REG, MicroVolts / 1000));
}

/* sc8989x_get_constant_voltage() / sc8989x_get_vbat(), sc8989x:853-866, :1348-1362. */
int
Sc8989xGetConstantVoltage(SC8989X *Chip, uint32_t *MicroVolts)
{
  int RegVal = 0;
  int Ret = FieldRead(Chip, F_CV, &RegVal);

  if (Ret == 0) {
    *MicroVolts = Reg2Val(R_VBAT_REG, (uint8_t)RegVal) * 1000;
  }
  return Ret;
}

/* sc8989x_kick_wdt() / sc8989x_reset_wdt(), sc8989x:722-725, :1373-1379. */
int
Sc8989xKickWdt(SC8989X *Chip)
{
  return FieldWrite(Chip, F_WD_RST, 1);
}

/* sc8989x_set_ivl(), sc8989x:1381-1388. */
int
Sc8989xSetMivr(SC8989X *Chip, uint32_t MicroVolts)
{
  return SetVindpm(Chip, (int)(MicroVolts / 1000));
}

/* sc8989x_get_ivl() / sc8989x_get_vindpm(), sc8989x:886-897, :1390-1400. */
int
Sc8989xGetMivr(SC8989X *Chip, uint32_t *MicroVolts)
{
  int RegVal = 0;
  int Ret = FieldRead(Chip, F_VINDPM, &RegVal);

  if (Ret == 0) {
    *MicroVolts = Reg2Val(R_VINDPM, (uint8_t)RegVal) * 1000;
  }
  return Ret;
}

/* sc8989x_is_charging_done() / sc8989x_check_charge_done(), sc8989x:1183-1195, :1402-1411. */
int
Sc8989xIsChargingDone(SC8989X *Chip, int *Done)
{
  int RegVal = 0;
  int Ret = FieldRead(Chip, F_CHG_STAT, &RegVal);

  if (Ret != 0) {
    return Ret;
  }
  *Done = RegVal == CHG_STAT_CHARGE_DONE;
  return 0;
}

/* sc8989x_get_min_ichg(), sc8989x:1413-1420. */
int
Sc8989xGetMinChargingCurrent(SC8989X *Chip, uint32_t *MicroAmps)
{
  (void)Chip;
  *MicroAmps = 60 * 1000;
  return 0;
}

/* sc8989x_set_safety_timer() / sc8989x_set_safet_timer(), sc8989x:824-829, :1582-1589. */
int
Sc8989xEnableSafetyTimer(SC8989X *Chip, int Enable)
{
  return FieldWrite(Chip, F_EN_TIMER, Enable ? 1 : 0);
}

/* sc8989x_is_safety_timer_enabled() / sc8989x_check_safet_timer(), sc8989x:831-844, :1591-1596. */
int
Sc8989xIsSafetyTimerEnabled(SC8989X *Chip, int *Enabled)
{
  int RegVal = 0;
  int Ret = FieldRead(Chip, F_EN_TIMER, &RegVal);

  if (Ret != 0) {
    return Ret;
  }
  *Enabled = RegVal ? 1 : 0;
  return 0;
}

/* sc8989x_get_vbus(), sc8989x:1660-1669: 0 when the read fails. */
int
Sc8989xGetVbus(SC8989X *Chip, uint32_t *MicroVolts)
{
  int Val = 0;

  (void)GetAdcRaw(Chip, AdcVbus, &Val);
  *MicroVolts = (uint32_t)Val * 1000;
  return 0;
}

/* sc8989x_get_ibus(), sc8989x:1671-1680. */
int
Sc8989xGetIbus(SC8989X *Chip, uint32_t *MicroAmps)
{
  int Val = 0;

  (void)GetAdcRaw(Chip, AdcIbus, &Val);
  *MicroAmps = (uint32_t)Val * 1000;
  return 0;
}

/* sc8989x_get_ibat(), sc8989x:1682-1691: the ICC value as read, in mA. */
int
Sc8989xGetIbat(SC8989X *Chip, uint32_t *Raw)
{
  int Val = 0;

  (void)GetAdcRaw(Chip, AdcIcc, &Val);
  *Raw = (uint32_t)Val;
  return 0;
}

/* sc8989x_do_event(), sc8989x:1606-1623. */
int
Sc8989xDoEvent(SC8989X *Chip, SC8989X_EVENT Event)
{
  switch (Event) {
    case Sc8989xEventFull:
    case Sc8989xEventRecharge:
    case Sc8989xEventDischarge:
      Chip->SupplyChanged = 1;
      break;
    default:
      break;
  }
  return 0;
}

/* sc8989x_set_otg(), sc8989x:1566-1580: charging stops before the boost
 * converter takes VBUS. sc8989x_boost_enable / _disable call it (:2436-2452). */
int
Sc8989xSetOtg(SC8989X *Chip, int Enable)
{
  int Ret = 0;

  if (Enable) {
    Ret = SetChgEnable(Chip, 0);
  }
  Ret |= SetOtgEnable(Chip, Enable);
  return Ret;
}

/* sc8989x_boost_is_enabled() / sc8989x_check_otg_enabled(), sc8989x:753-764,
 * :2454-2461: 1 or 0, or the read error. */
int
Sc8989xOtgEnabled(SC8989X *Chip)
{
  int RegVal = 0;
  int Ret = FieldRead(Chip, F_OTG_CFG, &RegVal);

  if (Ret != 0) {
    return Ret;
  }
  return !!RegVal;
}

/* POWER_SUPPLY_PROP_ONLINE, sc8989x:2282-2283. */
int
Sc8989xOnline(const SC8989X *Chip)
{
  return Chip->VbusGood;
}

/* POWER_SUPPLY_PROP_STATUS: sc8989x_get_charge_stat(), sc8989x:1148-1181. */
int
Sc8989xChargeStatus(SC8989X *Chip, SC8989X_STATUS *Status)
{
  int ChgStat = 0;
  int VbusStat = 0;
  int BatOvStat = 0;
  int Ret;

  Ret = FieldRead(Chip, F_CHG_STAT, &ChgStat);
  if (Ret != 0) {
    return Ret;
  }
  Ret = FieldRead(Chip, F_VBUS_STAT, &VbusStat);
  if (Ret != 0) {
    return Ret;
  }
  (void)FieldRead(Chip, F_BAT_FAULT, &BatOvStat); /* :1162 */

  if (VbusStat == VBUS_STAT_OTG) {
    *Status = Sc8989xStatusDischarging;
    return 0;
  }
  switch (ChgStat) {
    case CHG_STAT_NOT_CHARGE:
      *Status = Sc8989xStatusNotCharging;
      break;
    case CHG_STAT_PRE_CHARGE:
    case CHG_STAT_FAST_CHARGE:
      *Status = Sc8989xStatusCharging;
      break;
    case CHG_STAT_CHARGE_DONE:
      *Status = Sc8989xStatusFull;
      break;
    default:
      *Status = Sc8989xStatusUnknown;
      break;
  }
  return 0;
}

/* POWER_SUPPLY_PROP_USB_TYPE, sc8989x:2323-2324. */
int
Sc8989xUsbType(const SC8989X *Chip)
{
  return Chip->PsyUsbType;
}

/* POWER_SUPPLY_PROP_TYPE, sc8989x:2348-2349. */
int
Sc8989xSupplyType(const SC8989X *Chip)
{
  return Chip->PsyType;
}
