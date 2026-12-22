/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_GPIO_HARDWARE_H
#define MTK_GPIO_HARDWARE_H
#include <stdint.h>
#define MG_PINS 188U
#define MG_TOTAL_PINS 189U
#define MG_IRQ_PINS 126U
#define MG_PMIC_IRQ_PIN 188U
#define MG_PMIC_IRQ_BANK 5U
#define MG_PMIC_IRQ_NUMBER 28U
#define MG_PMIC_EINT_BANK 4U
#define MG_PMIC_EINT_BIT (1U<<9)
#define MG_BANKS 6U
#define MG_EINT_BANKS 5U /* Physical ports; logical bank 5 uses port 4. */
#define MG_MMIO_LENGTH 0x1000U
#define MG_SPACES 8U
#define MG_CONN_PIN_FIELDS 8U
/* EINT0..31 have a hardware debouncer (stock legacy map: debounce for i<32). */
#define MG_DEBOUNCE_EINTS 32U
#include "PinMap.h"
/* Same values as the documented GpioClx pull configuration constants. */
typedef enum { MgPullDefault, MgPullUp, MgPullDown, MgPullNone } MG_PULL;
/* GPIO/EINT MMIO and bank serialization belong to the caller. */
typedef enum { MgOk, MgInvalid, MgNotReady, MgBusy, MgUnsupported, MgIoError } MG_STATUS;
typedef struct {
  void *Context;
  MG_STATUS (*Read)(void *,unsigned,unsigned,uint32_t *);
  MG_STATUS (*Write)(void *,unsigned,unsigned,uint32_t);
} MG_IO;
typedef struct {
  uint8_t Mode,Direction,Output,Kind,Saved,IrqSaved,Sensitivity,Polarity,Pad,IoAlias,Pull;
  uint8_t SavedDrive; /* function pins: inherited raw drive + 1, 0 = drive untouched */
  uint8_t SharedIndex,SharedTarget;
  /* Registers in force at suspend. */
  uint8_t ContextMode,ContextDirection,ContextOutput,ContextPad,ContextSchmitt,ContextDrive;
  uint8_t ContextRsel,ContextEh,ContextSensitivity,ContextPolarity;
  /* Inherited EINT debounce byte of an owned line below MG_DEBOUNCE_EINTS. */
  uint8_t Debounce,DebounceSaved;
} MG_PIN;
typedef struct {
  MG_FIELD Field;
  uint8_t Baseline,Target,Users,Valid;
} MG_SHARED_FIELD;
/* Logical pin 188 is an EINT-only route for the PMIC parent. It has no GPIO
 * pad, direction, output latch, or entry in Pin[]. */
typedef struct {
  uint8_t Saved,Sensitivity,Polarity,FrameworkMasked,Quarantined;
} MG_VIRTUAL_IRQ;
typedef struct {
  MG_IO Io;
  uint32_t Signature,Owned[MG_BANKS];
  MG_PIN Pin[MG_PINS];
  MG_SHARED_FIELD Shared[MG_PINS];
  MG_VIRTUAL_IRQ PmicInterrupt;
  uint32_t ConnPinBaseline[MG_CONN_PIN_FIELDS],ConnPinContext[MG_CONN_PIN_FIELDS];
  uint32_t RuntimeUnmasked[MG_EINT_BANKS]; /* owned lines that were unmasked at suspend */
  unsigned SharedCount;
  int Active,Suspended,ConnPinsOwned;
} MG_CORE;
MG_STATUS MgInitialize(MG_CORE *,const MG_IO *);
MG_STATUS MgStart(MG_CORE *);
MG_STATUS MgStop(MG_CORE *);
/* Caller guarantees powered MMIO for both transitions. Suspend keeps the
 * owned lines of the wake set that are unmasked at run time armed and masks the
 * other owned lines. Resume restores pads, triggers and masks, whether the
 * registers were retained or reset by a firmware boot (S4, fast startup). */
MG_STATUS MgSuspend(MG_CORE *,const uint32_t [MG_BANKS]);
MG_STATUS MgResume(MG_CORE *);
/* MgMask for a core that is not active (stopped or suspended): masks the owned
 * lines of a logical bank, and MgResume leaves them masked. Lines that are not
 * owned are masked already. The caller guarantees mapped MMIO and that no
 * other call into this core runs. */
MG_STATUS MgMaskStopped(MG_CORE *,unsigned,uint32_t);
/* MT6789 board LNA pins 25/26 only. The caller owns GPS/RF power and serializes
 * this core. Acquire is read-only; release with MgDisconnect(...,0). Stop also
 * restores the inherited pin state. Quiesce/release before GPIO suspend. */
typedef enum { MgGpsLnaOff, MgGpsLnaDsp, MgGpsLnaOn } MG_GPS_LNA_STATE;
MG_STATUS MgGpsLnaAcquire(MG_CORE *,unsigned);
MG_STATUS MgGpsLnaSet(MG_CORE *,unsigned,MG_GPS_LNA_STATE);
/* Board CONN GPIO68 and GPIO177–185. Serialize with ordinary pin changes.
 * MgStop ends a lease that was not released and writes the fields back as
 * acquired. */
int MgConnPinsOwns(const MG_CORE *,unsigned);
MG_STATUS MgConnPinsAcquire(MG_CORE *);
MG_STATUS MgConnPinsRead(MG_CORE *,unsigned,unsigned,uint32_t *);
MG_STATUS MgConnPinsWrite(MG_CORE *,unsigned,unsigned,uint32_t);
MG_STATUS MgConnPinsRelease(MG_CORE *);
/* GpioClx pin muxing (MsftFunctionConfig). Function 1..7 is the raw mux
 * value; 0 is GPIO and belongs to MgConnect. Drive -1 keeps the pad drive,
 * else raw 0..7, accepted only for a drive field no other pin shares. The pad
 * is configured while still a GPIO input, then muxed. Disconnect, Stop and a
 * failed connect restore the inherited mux, pad, latch and drive. */
#define MG_HEADSET_KIND 6U
MG_STATUS MgHeadsetBegin(MG_CORE *);
MG_STATUS MgHeadsetMic(MG_CORE *,unsigned);
MG_STATUS MgHeadsetEnd(MG_CORE *);
#define MG_FUNCTION_KIND 5U
MG_STATUS MgConnectFunction(MG_CORE *,unsigned,unsigned,MG_PULL,int);
MG_STATUS MgDisconnectFunction(MG_CORE *,unsigned);
MG_STATUS MgConnect(MG_CORE *,unsigned,int);
MG_STATUS MgConnectEx(MG_CORE *,unsigned,int,MG_PULL);
/* Initial is -1 to keep the latch, or the first output level (0 or 1). */
MG_STATUS MgConnectWithLevel(MG_CORE *,unsigned,int,MG_PULL,int Initial);
MG_STATUS MgDisconnect(MG_CORE *,unsigned,int);
MG_STATUS MgDisconnectInputOutput(MG_CORE *,unsigned,int);
MG_STATUS MgDisableInterrupt(MG_CORE *,unsigned);
MG_STATUS MgEnable(MG_CORE *,unsigned,int,int);
MG_STATUS MgEnableEx(MG_CORE *,unsigned,int,int,MG_PULL);
MG_STATUS MgConfigureInterrupt(MG_CORE *,unsigned,int,int);
MG_STATUS MgMask(MG_CORE *,unsigned,uint32_t);
MG_STATUS MgAck(MG_CORE *,unsigned,uint32_t);
MG_STATUS MgUnmask(MG_CORE *,unsigned);
MG_STATUS MgPmicQuarantine(MG_CORE *,int Hold);
MG_STATUS MgQuery(MG_CORE *,unsigned,uint32_t,uint32_t *,uint32_t *);
MG_STATUS MgRead(MG_CORE *,unsigned,int,uint32_t *);
MG_STATUS MgWrite(MG_CORE *,unsigned,uint32_t,uint32_t);
uint32_t MgValidMask(unsigned);
/* Read-only view of one interrupt line for diagnostics: EINT status, raw
 * status, mask, sensitivity, polarity and domain bits; for a line with a pad
 * also the GPIO input level, the pinmux, the pull and input-enable fields and,
 * below MG_DEBOUNCE_EINTS, the EINT debounce enable. Never writes MMIO and
 * never changes core state, including on a read failure. The caller
 * guarantees powered, mapped MMIO. */
#define MG_SNAPSHOT_PENDING 0x01U /* EINT STA */
#define MG_SNAPSHOT_MASKED 0x02U  /* EINT MASK */
#define MG_SNAPSHOT_LEVEL 0x04U   /* EINT SENS: level, else edge */
#define MG_SNAPSHOT_HIGH 0x08U    /* EINT POL: high/rising, else low/falling */
#define MG_SNAPSHOT_INPUT 0x10U   /* GPIO DIN level */
#define MG_SNAPSHOT_NO_PAD 0x20U  /* PMIC EINT route: no GPIO pad, no DIN */
#define MG_SNAPSHOT_DOMAIN 0x40U  /* EINT DOMAIN: routed to this processor */
#define MG_SNAPSHOT_VALID 0x80U   /* every read succeeded */
#define MG_SNAPSHOT_RAW 0x100U    /* EINT RAW_STAT */
#define MG_SNAPSHOT_DEBOUNCE 0x200U /* EINT debounce enabled (EINT0..31) */
#define MG_SNAPSHOT_PULL_UP 0x400U  /* pad pull-up enabled */
#define MG_SNAPSHOT_PULL_DOWN 0x800U /* pad pull-down enabled */
#define MG_SNAPSHOT_INPUT_ENABLED 0x1000U /* pad input buffer (IES) enabled */
#define MG_SNAPSHOT_GPIO_MODE 0x2000U /* pinmux is GPIO (mode 0) */
MG_STATUS MgSnapshotInterrupt(MG_CORE *,unsigned,uint32_t *);
#endif
