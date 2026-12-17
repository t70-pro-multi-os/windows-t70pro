/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_WINDOWS_CHARGER_CORE_H
#define MTK_WINDOWS_CHARGER_CORE_H
/*
 * SC89890H charging policy of the T70 Pro, after the stock sc8989x_charger,
 * mtk_basic_charger and mtk_pd drivers. No OS calls: the driver supplies the
 * register, pin and clock callbacks, and the host test runs the same code.
 */
#include <stdint.h>
#include <MtkChargerInterface.h>

#define MTK_CHARGER_CORE_REGISTERS 0x15U
/* Defer VSYS to a later polling tick after D0 or an ADC restart. */
#define MTK_BATTERY_TIMER_TICK_MS 2000U

typedef struct {
  void *Context;
  int (*Read)(void *Context, uint8_t Register, uint8_t *Value);   /* 0 = success */
  int (*Write)(void *Context, uint8_t Register, uint8_t Value);
  /* GPIO48, the active-low charge enable. */
  int (*WriteEnablePin)(void *Context, uint8_t PhysicalValue);
  int (*DelayMs)(void *Context, uint32_t Milliseconds);
  uint64_t (*NowMs)(void *Context);
} MTK_CHARGER_CORE_IO;

typedef struct {
  int32_t TemperatureDeciC;
  int32_t BatteryVoltageMv;
  int32_t UiPercent;          /* -1 when unknown */
  uint8_t TemperatureValid;
  uint8_t BatteryVoltageValid;
  uint8_t InputValid;         /* a port client reported Input */
  uint8_t OtgActive;          /* boost core not idle: kick the watchdog only */
  uint8_t CoolingReduction;    /* 100 minus the Windows passive performance percentage */
  MTK_CHARGER_INPUT Input;
} MTK_CHARGER_CORE_INPUTS;

typedef enum {
  MtkChargerCoreOffline = 0,
  MtkChargerCoreCharging,
  MtkChargerCoreDone,
  MtkChargerCoreNotCharging,
  MtkChargerCoreBoosting,
  MtkChargerCoreFault
} MTK_CHARGER_CORE_STATE;

/* Why the limits are what they are (diagnostics). */
#define MTK_CHARGER_LIMIT_NO_INPUT        0x0001U
#define MTK_CHARGER_LIMIT_UNKNOWN_SOURCE  0x0002U /* no BC1.2 class, or VBUS only */
#define MTK_CHARGER_LIMIT_TEMPERATURE     0x0004U /* outside -9..60 C: stopped */
#define MTK_CHARGER_LIMIT_NO_TEMPERATURE  0x0008U
#define MTK_CHARGER_LIMIT_JEITA_CV        0x0010U
#define MTK_CHARGER_LIMIT_VBUS_OVP        0x0020U
#define MTK_CHARGER_LIMIT_HARD_RESET      0x0040U
#define MTK_CHARGER_LIMIT_PD              0x0080U
#define MTK_CHARGER_LIMIT_PD_HIGH_SOC     0x0100U
#define MTK_CHARGER_LIMIT_RP              0x0200U
#define MTK_CHARGER_LIMIT_BC12            0x0400U
#define MTK_CHARGER_LIMIT_FALLBACK        0x0800U
#define MTK_CHARGER_LIMIT_SKIN            0x2000U /* SKN0 passive cooling */
#define MTK_CHARGER_LIMIT_HELD            0x1000U /* PD request pending */

typedef struct {
  uint32_t InputMa;
  uint32_t ChargeMa;
  uint32_t CvMv;
  uint32_t VindpmMv;
  uint8_t ChargeEnable;
  uint8_t Reserved[3];
  uint32_t Limits;            /* MTK_CHARGER_LIMIT_* */
} MTK_CHARGER_CORE_TARGET;

typedef struct {
  uint8_t Regs[MTK_CHARGER_CORE_REGISTERS];
  uint8_t Valid;
  uint8_t VbusPresent;
  uint8_t Bc12;               /* MTK_CHARGER_BC12 the chip found */
  uint8_t Bc12Attempts;
  uint8_t Bc12Done;
  uint8_t TemperatureStop;
  uint8_t ColdCv;
  uint8_t HotCv;
  uint8_t OvpStop;
  uint8_t Fault0C;            /* REG0C as last read (latched faults) */
  uint8_t State;              /* MTK_CHARGER_CORE_STATE */
  uint8_t PinLevel;           /* GPIO48 level last written, 0xFF unknown */
  uint8_t HaveTarget;
  uint8_t SinkIsolationOwned;  /* BAT0 set Hi-Z during a role transition */
  uint8_t Bc12UnknownResults; /* completed VBUS_STAT=5, excluding transport failures */
  MTK_CHARGER_CORE_TARGET Target;
  MTK_CHARGER_CORE_TARGET Contract; /* accepted PD target before transient thermal limits */
  uint32_t VbusMv;
  uint32_t VsysMv;
  uint32_t VbatMv;
  uint32_t ChargeCurrentMa;
  uint32_t Kicks;
  uint32_t Polls;
  uint32_t ReadFailures;
  uint32_t WriteFailures;
  uint32_t VerifyFailures;
  uint32_t Bc12Runs;
  uint64_t InsertedMs;
  uint64_t Bc12LastAttemptMs;
  uint64_t VsysWaitStartMs;
  uint8_t VsysWaiting;
} MTK_CHARGER_CORE;

typedef enum {
  MtkChargerCoreOk = 0,
  MtkChargerCoreInvalid,
  MtkChargerCoreIoError,      /* register read failed: nothing written, no kick */
  MtkChargerCoreUnsupported,  /* not an SC89890H */
  MtkChargerCoreVerifyError,  /* written values did not read back: no kick */
  MtkChargerCoreDataNotReady, /* charger can still own the USB data pins */
  MtkChargerCoreBoostUnowned  /* the hardware may source VBUS without an owner */
} MTK_CHARGER_CORE_RESULT;

void MtkChargerCoreInitialize(MTK_CHARGER_CORE *Core);
/* Invalidate the previous source even if the charger still sees residual VBUS. */
void MtkChargerCoreForgetSource(MTK_CHARGER_CORE *Core);
/* Stock limits for the inputs. Pure: no hardware. */
void MtkChargerCorePolicy(MTK_CHARGER_CORE *Core, const MTK_CHARGER_CORE_INPUTS *Inputs,
                          MTK_CHARGER_CORE_TARGET *Target);
/* One charging cycle: read, classify (BC1.2 when allowed), program, verify,
 * kick the watchdog. With OtgActive only the kick is written. A source
 * indicated by the hardware without an owner defers charger writes. */
MTK_CHARGER_CORE_RESULT MtkChargerCorePoll(MTK_CHARGER_CORE *Core, const MTK_CHARGER_CORE_IO *Io,
                                           const MTK_CHARGER_CORE_INPUTS *Inputs);
/* Read REG00-REG14 into Core->Regs (no writes). */
MTK_CHARGER_CORE_RESULT MtkChargerCoreSample(MTK_CHARGER_CORE *Core, const MTK_CHARGER_CORE_IO *Io);
/* Disable DP/DM detection and programmed DAC drive on a qualified sink.
 * Serialize with polling and require a fresh read-back before USB connect. */
MTK_CHARGER_CORE_RESULT MtkChargerCorePrepareDataLines(MTK_CHARGER_CORE *Core,
                                                     const MTK_CHARGER_CORE_IO *Io);
/* Assert and verify SC89890H input Hi-Z while BAT0 owns a non-sourcing port. */
MTK_CHARGER_CORE_RESULT MtkChargerCoreSuspendInput(MTK_CHARGER_CORE *Core,
                                                 const MTK_CHARGER_CORE_IO *Io);
MTK_CHARGER_CORE_RESULT MtkChargerCoreRestoreInput(MTK_CHARGER_CORE *Core,
                                                 const MTK_CHARGER_CORE_IO *Io);
uint8_t MtkChargerCorePartSupported(uint8_t Reg14);
uint8_t MtkChargerCoreMaySourceVbus(uint8_t Reg03, uint8_t Reg0B);

#endif
