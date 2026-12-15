/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_MUSB_ROLE_CORE_H
#define MTK_MUSB_ROLE_CORE_H

#include <Library/MtkMusbPlatformCore.h>
#include <Library/MtkUsbHubCore.h>
#include <Library/MtkUsbPhyCore.h>

typedef enum {
  MtkMusbRoleUnknown = 0,
  MtkMusbRoleNeutral,
  MtkMusbRoleDevice,
  MtkMusbRoleHost,
  MtkMusbRoleFaulted
} MTK_MUSB_ROLE;

typedef enum {
  MtkMusbRoleNoRoute = 0,
  MtkMusbRoleDirectTypec,
  MtkMusbRolePogoHub
} MTK_MUSB_ROLE_ROUTE;

enum {
  MtkMusbRoleExclusive = 1U << 0,
  MtkMusbRoleClocksLive = 1U << 1,
  MtkMusbRoleOldStackDrained = 1U << 2,
  /* The owner identified an abandoned LK gadget and confirmed the T70
   * HSDMA/QMU mapping. This permits stopping its engines only. */
  MtkMusbRoleBootDevice = 1U << 3,
  MtkMusbRoleUfp = 1U << 4,
  MtkMusbRoleExternalVbus = 1U << 5,
  MtkMusbRoleBoostOff = 1U << 6,
  MtkMusbRoleDataLinesReleased = 1U << 7,
  MtkMusbRoleHostAuthorized = 1U << 8
};

typedef struct {
  uint32_t Flags;
  /* Indexed by MTK_USB_HUB_GPIO. Return pad levels, direction and mux from
   * the GPIO owner. This array never includes the charger GPIOs. */
  MTK_MUSB_PLATFORM_GPIO_SAMPLE Gpio[MtkUsbHubGpioCount];
} MTK_MUSB_ROLE_EVIDENCE;

typedef struct {
  MTK_MUSB_PLATFORM_IO Controller;
  uint64_t ControllerBase;
  MTK_USB_PHY_CORE *Phy;
  MTK_USB_PHY_HOST_TUNING HostTuning;
  void *Context;
  /* Fresh proof for Token. The old stack and interrupt callbacks are
   * drained, and the exclusive lease keeps the registers/PHY clocked until
   * Transition returns. Only the connector supplies UFP; only BAT0 supplies
   * external VBUS, boost-off and D+/D- release evidence. No policy writes. */
  int (*Sample)(void *Context, uint64_t Token, MTK_MUSB_ROLE_EVIDENCE *Evidence);
  int (*DelayUs)(void *Context, uint32_t Microseconds);
} MTK_MUSB_ROLE_IO;

typedef enum {
  MtkMusbRoleStageNone = 0,
  MtkMusbRoleStagePreflight,
  MtkMusbRoleStageDisconnect,
  MtkMusbRoleStageInterrupts,
  MtkMusbRoleStageEngines,
  MtkMusbRoleStageIdle,
  MtkMusbRoleStageNeutral,
  MtkMusbRoleStageSelect,
  MtkMusbRoleStageVerify
} MTK_MUSB_ROLE_STAGE;

typedef struct {
  MTK_MUSB_ROLE_IO Io;
  MTK_USB_PHY_MUSB_SESSION Session;
  MTK_MUSB_ROLE Role;
  MTK_MUSB_ROLE_STAGE Stage;
  MTK_MUSB_PLATFORM_IDLE_DIAGNOSTIC Idle;
  MTK_USB_PHY_STATUS PhyStatus;
} MTK_MUSB_ROLE_CORE;

/* Initialize while unowned. The caller initializes/powers the PHY using
 * its board configuration before Transition. Serialize all calls at
 * PASSIVE_LEVEL with the two stack lifetimes and role-owner MMIO. */
MTK_MUSB_PLATFORM_STATUS
MtkMusbRoleInitialize(MTK_MUSB_ROLE_CORE *Core, const MTK_MUSB_ROLE_IO *Io);

/* Verify one physical sample. GPIO10 is the active-low pogo ID. Stock
 * hub-on drives GPIO99 high, waits 1 ms, drives GPIO4 high, waits 1 ms,
 * releases reset at GPIO104 high. Hub-off drives 104/4/99 low in that
 * order. The board owner operates the mux/hub. These levels qualify the
 * stock route policy; they do not attest to physical Type-C wiring. */
MTK_MUSB_PLATFORM_STATUS
MtkMusbRoleVerifyRoute(const MTK_MUSB_ROLE_EVIDENCE *Evidence, MTK_MUSB_ROLE_ROUTE Route);

/* Park through stock INVALID before selecting either role. All successful
 * returns have SESSION, HOSTREQ, SOFTCONN and controller/L1 IRQ enables
 * clear. Device proves B-device and the synthetic PHY VBUS indication
 * independently of the required physical BAT0 evidence. Host prepares the
 * A-device PHY/FIFO; the host owner starts its session with its own power
 * and clock policy. FunctionCore alone may enable the device pull-up.
 *
 * A preflight refusal leaves the previous role alone. A failed write or
 * unprovable quiescence after detaching leaves Role=Faulted. The board must
 * isolate/recover the controller and PHY before assigning a new owner.
 * Lost connector evidence on an otherwise healthy transition returns
 * NotReady after parking Neutral when the exclusive lease is still valid. */
MTK_MUSB_PLATFORM_STATUS
MtkMusbRoleTransition(MTK_MUSB_ROLE_CORE *Core, uint64_t Token,
                      MTK_MUSB_ROLE Target, MTK_MUSB_ROLE_ROUTE Route);

#endif
