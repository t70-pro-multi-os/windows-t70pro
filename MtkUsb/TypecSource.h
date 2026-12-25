/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * USB-C source for the MUSB host: the HUSB311 presents Rp to a sink and the
 * SC8989x OTG boost powers VBUS. A sink with Ra on its other CC pin (an
 * alternate mode adapter or a powered cable) also gets VCONN there. An audio
 * accessory (Ra on both pins) keeps Rp without VBUS, and a debug accessory
 * (Rd on both pins) gets VBUS like a sink, as stock tcpci_typec does. The
 * onboard hub carries the data lines, so attach and detach never touch the
 * MUSB root port. With a transmit path and a clock the source also speaks USB
 * Power Delivery to a sink or an Rd+Ra partner (UsbPd.c). The state machine
 * reuses the firmware HUSB311 and SC8989x cores and has no WDF dependency.
 */
#ifndef MTK_USB_TYPEC_SOURCE_H
#define MTK_USB_TYPEC_SOURCE_H

#include <stdint.h>
#include <MtkChargerInterface.h>
#include <Library/MtkHusb311TypecCore.h>
#include <Library/MtkSc8989xOtgCore.h>
#include <MtkTypecAccessoryInterface.h>
#include "UsbPd.h"

/* USB0.MOTP: GPIO48 in bits 7:0 and GPIO86 in bits 15:8. Each byte holds the
 * input level in bit 0, output direction in bit 1, the output latch in bit 2
 * and the pin mode in bits 7:4. Bits 31:24 carry the sample marker. */
#define USB_TC_PIN_SAMPLE       0x01000000U
#define USB_TC_PIN_MARKER_MASK  0xFF000000U

/* The idle port is polled: no alert interrupt reaches this driver. */
#define USB_TC_IDLE_PROBE_MS    2000U
/* A cable can present Ra before the adapter presents Rd. */
#define USB_TC_RA_POLL_MS       20U
#define USB_TC_SOURCE_CHECK_MS  250U
/* A source attaches again within tCCDebounce (200 ms) and tVBUSON (275 ms). */
#define USB_TC_HOLDOFF_MS       500U
/* Stock TYPEC_TIMER_PDDEBOUNCE: the open CC pin of a source or of a debug
 * accessory. */
#define USB_TC_PD_DEBOUNCE_MS   10U
/* Stock pe_get_startup_state: error_recovery_once > 4. */
#define USB_TC_PD_RECOVERIES    4U
#define USB_TC_DISCHARGE_POLL_MS 20U
#define USB_TC_ADOPTED_DISCHARGE_MS 3000U
/* An attached accessory is checked this often. An audio accessory is released
 * once its CC pins have left Ra for the stock TYPEC_TIMER_CCDEBOUNCE
 * (typec_detach_wait_entry). */
#define USB_TC_ACCESSORY_POLL_MS 50U
#define USB_TC_ACCESSORY_DEBOUNCE_MS 120U

/* Board access. Register and delay operations return 0 on success. */
typedef struct {
  void *Context;
  int (*ReadTcpc)(void *Context, uint8_t Register, uint8_t Length, uint8_t *Bytes);
  int (*WriteTcpc)(void *Context, uint8_t Register, uint8_t Value);
  int (*ReadCharger)(void *Context, uint8_t Register, uint8_t *Value);
  int (*WriteCharger)(void *Context, uint8_t Register, uint8_t Value);
  int (*ReadPins)(void *Context, uint32_t *Sample);
  int (*WritePin)(void *Context, uint8_t Pin, uint8_t Value);
  int (*DelayMs)(void *Context, uint32_t Milliseconds);
  /* Optional: called with a USB_TC_MARK before each step that changes the
   * hardware, only when it differs from the last one. */
  void (*Mark)(void *Context, uint32_t Mark);
  /* Optional, both or neither: USB Power Delivery. One I2C write of Length
   * bytes from Register (the TCPCI transmit buffer and the alert bytes), and
   * a millisecond clock. Without them the port is Type-C only. */
  int (*WriteTcpcBlock)(void *Context, uint8_t Register, uint8_t Length, const uint8_t *Bytes);
  uint32_t (*NowMs)(void *Context);
  /* Optional, nonzero after the board can safely take source power. An
   * early sink rechecks this at its normal CC sampling interval. */
  int (*SourcePowerReady)(void *Context);
  /* Optional, nonzero while Windows has a configured device on this port. A
   * source found running at the start is then left on. */
  int (*SinkInUse)(void *Context);
} USB_TC_IO;

/* What the machine is about to do (USB_TC_IO.Mark, and Tc->LastMark). */
typedef enum {
  UsbTcMarkNone = 0,
  UsbTcMarkStart,     /* UsbTcStart: about to read and adopt the hardware */
  UsbTcMarkAdopt,     /* take over a boost or an Rp an earlier stage left on */
  UsbTcMarkPowerUp,   /* MtkHusb311TypecPowerUp: start the TCPC the stock way */
  UsbTcMarkProbe,     /* present Rp to look for a sink */
  UsbTcMarkEnable,    /* a sink presented Rd: turn the boost on */
  UsbTcMarkSourcing,  /* VBUS is on for a sink */
  UsbTcMarkRelease,   /* boost off, discharge, sink presentation back */
  UsbTcMarkFault,     /* a step failed: start over */
  UsbTcMarkStop,      /* UsbTcStop: D0 exit begins, and again once it is done */
  UsbTcMarkAccessory, /* an audio accessory attached: Rp stays, no VBUS */
  UsbTcMarkSink       /* a source's Rp and VBUS: PD as a sink */
} USB_TC_MARK;

typedef enum {
  UsbTcStopped = 0,
  UsbTcInit,
  UsbTcIdle,
  UsbTcProbing,
  UsbTcSourcing,
  UsbTcReleasing,
  UsbTcFaulted,
  UsbTcAccessory,       /* an audio accessory is attached */
  UsbTcSinking          /* a source (a charger) is attached: PD as a sink */
} USB_TC_STATE;

/* Where the last recorded failure happened (bits 31:24 of LastError). */
typedef enum {
  UsbTcAtNone = 0,
  UsbTcAtIdentity,
  UsbTcAtPins,
  UsbTcAtAdopt,
  UsbTcAtPort,
  UsbTcAtProbe,
  UsbTcAtEnable,
  UsbTcAtDisable,
  UsbTcAtCleanup,
  UsbTcAtRestore,
  UsbTcAtBoostLost,     /* the charger cleared OTG_CONFIG; detail: REG03 << 8 |
                           POWER_STATUS */
  UsbTcAtPowerUp,       /* detail: power-up step << 8 | register */
  UsbTcAtVconn,         /* turning VCONN off; detail: step << 8 | register */
  UsbTcAtPd,            /* PD error recovery; status: the engine's reason
                           (UsbPdErr*), detail: its state << 8 | detail */
  UsbTcAtSink           /* the sink lease; detail: step << 8 | register */
} USB_TC_WHERE;

/* BAT0 owns the boost when USB0 has only the TCPC. The passive worker
 * supplies a fresh sample before the port step. Set updates it synchronously. */
typedef struct {
  MTK_CHARGER_VBUS_RESULT Sample;
  MTK_CHARGER_SINK_POLICY Sink;
  uint8_t SinkSuspended;
  int (*Set)(void *Context, int Enable);
} USB_TC_SUPPLY;

typedef struct {
  USB_TC_IO Io;
  USB_TC_SUPPLY *Supply;
  MTK_HUSB311_TYPEC_CORE Husb;
  MTK_SC8989X_OTG_CORE Otg;
  MTK_HUSB311_TOKEN Token;
  USB_TC_STATE State;
  uint8_t Adopted;      /* the running source was on at the start: no HUSB token */
  uint8_t AdoptedCc;    /* CC_STATUS of the sink that source serves */
  uint8_t OtgCleaning;  /* release evidence need not show an attached sink */
  uint8_t Stopping;     /* release and do not start another probe */
  uint8_t Phase;        /* step inside UsbTcReleasing */
  uint8_t PoweringUp;   /* MtkHusb311TypecPowerUp is running: its writes pass */
  uint8_t NeedPowerUp;  /* run it before the next probe */
  uint8_t VconnLive;    /* counted in VconnOns, not yet in VconnOffs */
  uint8_t RaWaited;     /* this probe has seen Ra alone */
  uint8_t AccessoryVbus; /* the attached audio accessory supplies VBUS */
  uint8_t PdCapable;    /* Io has the PD transmit path and the clock */
  uint8_t PdOn;         /* the PD engine serves the source being sourced */
  uint8_t PdRecover;    /* the engine asked for a Type-C error recovery */
  uint8_t UrsData;      /* URS can use the direct Type-C route while sinking */
  uint8_t EarlySink;    /* charge as a sink while source power is unavailable */
  uint8_t VbusBefore;   /* VBUS may be from before this attach: SilentSource */
  uint8_t CcLost;       /* the partner's CC pin read open once */
  uint8_t RxDeadZone;   /* BMC dead zone: 0 unknown, 1 for a default Rp, 2 on */
  uint8_t PdRecoveryRun; /* error recoveries since the last detach */
  uint32_t RaWaits;     /* probes, not samples */
  uint32_t RaTimeouts;
  uint32_t RaAttaches;  /* VBUS came up after seeing Ra alone in this probe */
  uint32_t CheckAt;     /* NowMs of the next Type-C check while PD runs */
  uint32_t PdRecoveries; /* error recoveries the engine asked for */
  uint8_t SinkRp;       /* as a sink: the source's Rp (0 open, 1 default,
                           2 1.5 A, 3 3.0 A) at the last check */
  uint32_t Sinks;       /* sink attaches */
  uint32_t SinkInputs;  /* inputs PD set as a sink */
  uint32_t SinkMv, SinkMa; /* the last: 0 mV leaves the Type-C current */
  USB_PD Pd;
  uint32_t LostMs;      /* an audio accessory left this long ago */
  uint32_t AudioLostAt; /* first detached audio sample in the current debounce */
  uint8_t AudioDebouncing;
  uint32_t WaitMs;
  uint32_t Attaches;
  uint32_t Detaches;
  uint32_t Faults;
  uint32_t Probes;
  uint32_t LastError;   /* where << 24 | status << 16 | detail */
  uint32_t LastValue;   /* register value behind the last HUSB311 failure */
  uint32_t Pins;        /* last USB0.MOTP sample */
  uint32_t PowerUps;    /* MtkHusb311TypecPowerUp runs, failed ones included */
  uint32_t LastMark;    /* USB_TC_MARK last reported */
  uint32_t Port;        /* last port sample, USB_TC_PORT layout */
  uint32_t VconnOns;    /* sources that came up with VCONN */
  uint32_t VconnOffs;   /* VCONN turned off again; differs from VconnOns
                           only while such a source runs */
  uint32_t Accessories; /* audio and debug accessory attaches */
} USB_TC;

/* The accessory state for MtkTypecAccessoryInterface.h. */
typedef struct {
  uint8_t Kind;         /* MTK_TYPEC_ACCESSORY_KIND */
  uint8_t Orientation;  /* MTK_TYPEC_ORIENTATION */
  uint8_t Flags;        /* MTK_TYPEC_ACCESSORY_VBUS, MTK_TYPEC_ACCESSORY_STOPPED */
  uint8_t CcStatus;     /* CC_STATUS of the last port sample */
} USB_TC_ACCESSORY;

/* Port: ROLE_CONTROL << 24 | CC_STATUS << 16 | POWER_CONTROL << 8 |
 * POWER_STATUS. VCONN is POWER_CONTROL bit 0, VBUS POWER_STATUS bit 2. */
#define USB_TC_PORT(Role, Cc, PowerControl, PowerStatus) \
  (((uint32_t)(Role) << 24) | ((uint32_t)(Cc) << 16) | \
   ((uint32_t)(PowerControl) << 8) | (uint32_t)(PowerStatus))

/* The partner record: the HUSB311 partner class the last attach sample saw
 * << 24 | the class of the partner being served << 16 | its Rd pin << 8 |
 * the CC_STATUS of that sample. Classes are MTK_HUSB311_TYPEC_PARTNER_*. */
uint32_t UsbTcPartner(const USB_TC *Tc);

/* The owner may call these synchronously under its charger lock. Neither
 * callback can issue a request back to BAT0. */
int32_t UsbTcEvidence(void *Context, MTK_CHARGER_TCPC_EVIDENCE *Evidence);
int32_t UsbTcConfirm(void *Context, uint8_t Cc, uint8_t Role);
int UsbTcInput(USB_TC *Tc, MTK_CHARGER_INPUT *Input);

/* The accessory the port serves now. An accessory is None again as soon as
 * its release begins; a stopped machine reports MTK_TYPEC_ACCESSORY_STOPPED. */
void UsbTcGetAccessory(const USB_TC *Tc, USB_TC_ACCESSORY *Accessory);

/* Zero Tc and bind both cores. Call only while nothing is being sourced by
 * this instance; Init re-derives any source left in hardware. */
int UsbTcInitialize(USB_TC *Tc, const USB_TC_IO *Io);

/* Resume stepping. A stopped machine starts over from fresh evidence;
 * a release that did not finish continues where it stopped. */
void UsbTcStart(USB_TC *Tc);

/* Run one step at PASSIVE_LEVEL and return the delay before the next one. */
uint32_t UsbTcStep(USB_TC *Tc);

/* While the source power provider is unavailable, take only a verified
 * sink on already powered TCPC hardware. BAT0 must own the charger and
 * supply a fresh boost-off sample, as for the normal step. */
uint32_t UsbTcTryEarlySink(USB_TC *Tc);

/* Turn the source off and restore the sink presentation, waiting with
 * Io.DelayMs for at most BudgetMs. Returns 0 when nothing is left owned. */
int UsbTcStop(USB_TC *Tc, uint32_t BudgetMs);

/* Stop PD traffic on loss of the charger owner. CC and VBUS stay under the
 * Type-C release sequence. Call from the serialized worker or removal path. */
void UsbTcStopPd(USB_TC *Tc);
int UsbTcRequestRoleSwap(USB_TC *Tc, USB_PD_SWAP_KIND Kind, uint8_t Role);

#endif
