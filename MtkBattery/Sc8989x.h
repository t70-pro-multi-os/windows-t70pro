/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * SouthChip SC89890H charger, chip layer.
 *
 * A port of the Linux driver this tablet runs,
 * drivers/power/supply/sc8989x_charger.c (cited as "sc8989x:<line>"), with the
 * values of the stock device tree node sc8989x@6A (cited as "DT <property>").
 * What that driver does not do is not done here.
 *
 * Pure logic over a callback table. The caller serializes every entry point;
 * Linux runs them from the interrupt thread, the work queue and the charger
 * thread under extcon_lock / bc_detect_lock / charger_lock.
 */
#ifndef MTK_WINDOWS_SC8989X_H
#define MTK_WINDOWS_SC8989X_H

#include <stdint.h>

/* Errors the Linux driver returns by itself; I/O errors pass through as the
 * callback returned them. */
#define SC8989X_EBUSY  (-16) /* -EBUSY, sc8989x:1131 */
#define SC8989X_ENODEV (-19) /* -ENODEV, sc8989x:2524 */
#define SC8989X_EINVAL (-22) /* -EINVAL, sc8989x:682; also a missing callback */

typedef enum {
  Sc8989xPinChargeEnable = 0, /* DT sc,sc8989x,en-gpio = GPIO48, active low (sc8989x:732) */
  Sc8989xPinOtgEnable = 1,    /* DT sc,sc8989x,otg-gpio = GPIO86 */
} SC8989X_PIN;

/* enum power_supply_type, the values the driver assigns. */
typedef enum {
  Sc8989xSupplyUnknown = 0, /* POWER_SUPPLY_TYPE_UNKNOWN */
  Sc8989xSupplyUsb,         /* POWER_SUPPLY_TYPE_USB */
  Sc8989xSupplyUsbDcp,      /* POWER_SUPPLY_TYPE_USB_DCP */
  Sc8989xSupplyUsbCdp,      /* POWER_SUPPLY_TYPE_USB_CDP */
} SC8989X_SUPPLY_TYPE;

/* enum power_supply_usb_type, the values the driver assigns. */
typedef enum {
  Sc8989xUsbUnknown = 0, /* POWER_SUPPLY_USB_TYPE_UNKNOWN */
  Sc8989xUsbSdp,         /* POWER_SUPPLY_USB_TYPE_SDP */
  Sc8989xUsbDcp,         /* POWER_SUPPLY_USB_TYPE_DCP */
  Sc8989xUsbCdp,         /* POWER_SUPPLY_USB_TYPE_CDP */
} SC8989X_USB_TYPE;

/* POWER_SUPPLY_STATUS_*, as sc8989x_get_charge_stat() returns them. */
typedef enum {
  Sc8989xStatusUnknown = 0,
  Sc8989xStatusCharging,
  Sc8989xStatusDischarging,
  Sc8989xStatusNotCharging,
  Sc8989xStatusFull,
} SC8989X_STATUS;

/* EVENT_FULL / EVENT_RECHARGE / EVENT_DISCHARGE of charger_class.h, the three
 * sc8989x_do_event() acts on (sc8989x:1612-1620). */
typedef enum {
  Sc8989xEventFull = 0,
  Sc8989xEventRecharge,
  Sc8989xEventDischarge,
} SC8989X_EVENT;

typedef struct {
  void *Context;
  /* i2c_smbus_read_byte_data / i2c_smbus_write_byte_data; 0 = success. */
  int (*Read)(void *Context, uint8_t Register, uint8_t *Value);
  int (*Write)(void *Context, uint8_t Register, uint8_t Value);
  /* gpio_direction_output(); the Linux driver ignores its result. */
  int (*SetPin)(void *Context, SC8989X_PIN Pin, uint8_t Level);
  void (*SleepMs)(void *Context, uint32_t Milliseconds); /* msleep() */
  uint64_t (*NowMs)(void *Context);                      /* clock of the delayed works */
  /* The USB side, exactly where the Linux driver calls it. */
  void (*DetectInit)(void *Context);    /* Charger_Detect_Init(), sc8989x:1123, :1979 */
  void (*DetectRelease)(void *Context); /* Charger_Detect_Release(), sc8989x:1902 */
  int (*UsbHostRole)(void *Context);    /* extcon_get_state(edev, EXTCON_USB_HOST) > 0, sc8989x:1022 */
  int (*UsbDeviceRole)(void *Context);  /* extcon_get_state(edev, EXTCON_USB) > 0, sc8989x:1063 */
  int (*UsbIsDevice)(void *Context);    /* mt_usb_is_device(), sc8989x:1069 */
} SC8989X_IO;

/* A Linux delayed work: pending until its time, then run once. */
typedef struct {
  uint8_t Pending;
  uint64_t DueMs;
} SC8989X_WORK;

/* The members of struct sc8989x_chip the driver uses (sc8989x:205-255). */
typedef struct {
  SC8989X_IO Io;
  uint8_t DevId;            /* dev_id */
  int ChgType;              /* chg_type, SC8989X_SUPPLY_TYPE */
  int PsyUsbType;           /* psy_usb_type, SC8989X_USB_TYPE */
  int PsyType;              /* psy_desc.type, SC8989X_SUPPLY_TYPE */
  int ForceDetectCount;     /* force_detect_count */
  int PowerGood;            /* power_good */
  int TrueOnline;           /* true_online */
  int VbusGood;             /* vbus_good */
  uint8_t Bc12Detect;       /* bc12_detect */
  uint8_t ForceDpdmRetried; /* force_dpdm_retried */
  int Vindpm;               /* vindpm, mV */
  uint8_t Bc12Pending;      /* bc12_pending */
  uint8_t Bc12AfterHost;    /* bc12_after_host */
  int Bc12HostWaits;        /* bc12_host_waits */
  uint8_t Bc12Valid;        /* bc12_valid */
  SC8989X_WORK ForceDetectWork; /* force_detect_dwork */
  SC8989X_WORK Bc12TimeoutWork; /* bc12_timeout_dwork */
  /* power_supply_changed(sc->psy) was called (sc8989x:1118, :1616, :2006).
   * The owner acts on it as the supplied power supplies do, then clears it. */
  uint8_t SupplyChanged;
} SC8989X;

/* sc8989x_charger_probe(): detect the part, reset the state, sc8989x_init_device(). */
int Sc8989xProbe(SC8989X *Chip, const SC8989X_IO *Io);
/* determine_initial_status(), sc8989x:2176-2179: one run of the interrupt
 * handler, and the register dump probe makes after it (sc8989x:2591-2592). */
void Sc8989xDetermineInitialStatus(SC8989X *Chip);
/* sc8989x_irq_handler(), sc8989x:1949-2010 (falling edge of DT sc,intr-gpio = GPIO12). */
void Sc8989xInterrupt(SC8989X *Chip);
/* The delayed works: the earliest pending deadline (returns 0 when none), and
 * running the ones whose time has come. */
int Sc8989xNextWorkMs(const SC8989X *Chip, uint64_t *DueMs);
void Sc8989xRunDueWork(SC8989X *Chip);
/* sc8989x_extcon_dwork_handler(), sc8989x:1030-1047: the USB role source exists. */
void Sc8989xUsbRoleSourceFound(SC8989X *Chip);
/* sc8989x_usb_host_notifier(), sc8989x:934-965: the host role started or ended. */
void Sc8989xUsbHostChanged(SC8989X *Chip, int HostActive);
/* sc8989x_charger_shutdown() / remove, sc8989x:2617, :2628: REG_RST. */
void Sc8989xShutdown(SC8989X *Chip);

/* struct charger_ops, the ones a loaded module calls (sc8989x:1693-1738). */
int Sc8989xPlugOut(SC8989X *Chip);
int Sc8989xEnable(SC8989X *Chip, int Enable);
int Sc8989xIsEnabled(SC8989X *Chip, int *Enabled);
int Sc8989xSetChargingCurrent(SC8989X *Chip, uint32_t MicroAmps);
int Sc8989xGetChargingCurrent(SC8989X *Chip, uint32_t *MicroAmps);
int Sc8989xSetInputCurrent(SC8989X *Chip, uint32_t MicroAmps);
int Sc8989xGetInputCurrent(SC8989X *Chip, uint32_t *MicroAmps);
int Sc8989xSetConstantVoltage(SC8989X *Chip, uint32_t MicroVolts);
int Sc8989xGetConstantVoltage(SC8989X *Chip, uint32_t *MicroVolts);
int Sc8989xKickWdt(SC8989X *Chip);
int Sc8989xSetMivr(SC8989X *Chip, uint32_t MicroVolts);
int Sc8989xGetMivr(SC8989X *Chip, uint32_t *MicroVolts);
int Sc8989xIsChargingDone(SC8989X *Chip, int *Done);
int Sc8989xGetMinChargingCurrent(SC8989X *Chip, uint32_t *MicroAmps);
int Sc8989xDumpRegisters(SC8989X *Chip);
int Sc8989xEnableSafetyTimer(SC8989X *Chip, int Enable);
int Sc8989xIsSafetyTimerEnabled(SC8989X *Chip, int *Enabled);
int Sc8989xGetVbus(SC8989X *Chip, uint32_t *MicroVolts);
int Sc8989xGetIbus(SC8989X *Chip, uint32_t *MicroAmps);
int Sc8989xGetIbat(SC8989X *Chip, uint32_t *Raw);
int Sc8989xDoEvent(SC8989X *Chip, SC8989X_EVENT Event);

/* The usb-otg-vbus regulator, sc8989x:2435-2467. */
int Sc8989xSetOtg(SC8989X *Chip, int Enable);
int Sc8989xOtgEnabled(SC8989X *Chip);

/* The "primary_chg" power supply as the charger manager and the battery
 * manager read it, sc8989x:2282-2292, :2323-2324, :2348-2349. */
int Sc8989xOnline(const SC8989X *Chip);
int Sc8989xChargeStatus(SC8989X *Chip, SC8989X_STATUS *Status);
int Sc8989xUsbType(const SC8989X *Chip);
int Sc8989xSupplyType(const SC8989X *Chip);

#endif
