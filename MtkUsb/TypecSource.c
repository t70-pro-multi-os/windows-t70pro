/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "TypecSource.h"
#include <Library/MtkMusbPlatformCore.h>
#include <Library/StockPowerCore.h>

#define TC_REG_TCPC   MTK_HUSB311_TYPEC_REG_TCPC_CONTROL
#define TC_REG_ROLE   MTK_HUSB311_TYPEC_REG_ROLE_CONTROL
#define TC_REG_POWER_CONTROL MTK_HUSB311_TYPEC_REG_POWER_CONTROL
#define TC_REG_CC     MTK_HUSB311_TYPEC_REG_CC_STATUS
#define TC_REG_POWER  MTK_HUSB311_TYPEC_REG_POWER_STATUS
#define TC_REG_VENDOR MTK_HUSB311_TYPEC_REG_VENDOR_STATUS
#define TC_REG_HEADER MTK_HUSB311_TYPEC_REG_MESSAGE_HEADER
#define TC_REG_RX     MTK_HUSB311_TYPEC_REG_RX_DETECT
/* Rd on both CC pins: the stock sink presentation that lets a charger in. */
#define TC_SINK_ROLE  0x0AU
#define TC_SOURCE_ROLE MTK_HUSB311_TYPEC_ROLE_SOURCE_RP_DFT
#define TC_POWER_READY_MASK (MTK_MUSB_PLATFORM_HUSB311_TCPC_INITIALIZING | \
                             MTK_MUSB_PLATFORM_HUSB311_VBUS_DETECTION_ENABLED)
#define TC_STEP_MS    MTK_HUSB311_TYPEC_SAMPLE_PERIOD_MS
/* Input level of GPIO48 (byte 0) and GPIO86 (byte 1) in a USB0.MOTP sample. */
#define TC_PIN_LEVELS 0x0101U
/* Vendor alert events that only report a CC or power-state change: wake-up
 * from auto idle (bit 0) and Ra detach (bit 5). The stock driver clears them
 * from its alert handler; nothing here has one, so they are cleared by
 * polling before the core reads the alerts, and the core clears them too
 * (MTK_HUSB311_TYPEC_OPTION_CC_EVENTS). Other vendor bits stay refused. */
#define TC_VENDOR_EVENTS MTK_HUSB311_TYPEC_VENDOR_CC_EVENTS
#define TC_HUSB_OPTIONS (MTK_HUSB311_TYPEC_OPTION_VCONN | MTK_HUSB311_TYPEC_OPTION_CC_EVENTS | \
                         MTK_HUSB311_TYPEC_OPTION_ACCESSORY)
/* The TCPCI message registers the PD engine writes. */
#define TC_REG_ALERT       MTK_HUSB311_TYPEC_REG_ALERT
#define TC_REG_TRANSMIT    0x50U
#define TC_REG_TX_BUFFER   0x51U
#define TC_PD_ALERTS       MTK_HUSB311_TYPEC_ALERT_PD_MASK

typedef struct {
  uint8_t TcpcControl;
  uint8_t Role;
  uint8_t PowerControl;
  uint8_t Cc;
  uint8_t Power;
  uint8_t Vendor;
} TC_PORT;

static int
TcReadTcpc(USB_TC *Tc, uint8_t Register, uint8_t Length, uint8_t *Bytes)
{
  return Tc->Io.ReadTcpc(Tc->Io.Context, Register, Length, Bytes);
}

static int
TcRead8(USB_TC *Tc, uint8_t Register, uint8_t *Value)
{
  return TcReadTcpc(Tc, Register, 1U, Value);
}

static int
TcReadCharger(USB_TC *Tc, uint8_t Register, uint8_t *Value)
{
  if (Tc->Supply) {
    if (Register != MTK_SC8989X_OTG_REG_BOOST_CONTROL) return 1;
    *Value = Tc->Supply->Sample.ScReg03;
    return 0;
  }
  return Tc->Io.ReadCharger(Tc->Io.Context, Register, Value);
}

/* TCPC_CONTROL through POWER_STATUS are contiguous and none clears on read. */
static int
TcReadPort(USB_TC *Tc, TC_PORT *Port)
{
  uint8_t Bytes[6];

  if (TcReadTcpc(Tc, TC_REG_TCPC, 6U, Bytes) || TcRead8(Tc, TC_REG_VENDOR, &Port->Vendor)) {
    return 1;
  }
  Port->TcpcControl = Bytes[0];
  Port->Role = Bytes[1];
  Port->PowerControl = Bytes[3];
  Port->Cc = Bytes[4];
  Port->Power = Bytes[5];
  Tc->Port = USB_TC_PORT(Port->Role, Port->Cc, Port->PowerControl, Port->Power);
  return 0;
}

/* An unowned fixed Rp or open presentation needs Rd to detect a charger.
 * The HUSB311 ROLE_CONTROL CC fields encode Rd as 2 and open as 3. */
static int
TcNeedsSinkRole(uint8_t Role)
{
  if ((Role & MTK_HUSB311_TYPEC_ROLE_RP_LEVEL_MASK) == MTK_HUSB311_TYPEC_ROLE_RP_LEVEL_MASK)
    return 0;
  Role &= (uint8_t)~MTK_HUSB311_TYPEC_ROLE_RP_LEVEL_MASK;
  return (Role == MTK_HUSB311_TYPEC_ROLE_OPEN_FIELDS) ||
         (Role == TC_SOURCE_ROLE) || (Role == MTK_HUSB311_TYPEC_ROLE_VCONN_CC1) ||
         (Role == MTK_HUSB311_TYPEC_ROLE_VCONN_CC2);
}

/* A sink, an Rd+Ra partner with VCONN, or the debug accessory the core
 * attached: the presentations VBUS may be switched on for. */
static int
TcSourceAttached(const USB_TC *Tc, const TC_PORT *Port)
{
  if (Tc->Husb.Partner == MTK_HUSB311_TYPEC_PARTNER_DEBUG) {
    return MtkMusbPlatformHusb311DebugAccessoryAttached(Port->Cc, Port->Role,
                                                        Port->PowerControl);
  }
  return MtkMusbPlatformHusb311VconnSourceAttached(Port->Cc, Port->Role,
                                                   Port->TcpcControl, Port->PowerControl);
}

static int
TcVbus(const TC_PORT *Port)
{
  return (Port->Power & MTK_MUSB_PLATFORM_HUSB311_VBUS_PRESENT) != 0U;
}

static int
TcPortReady(const TC_PORT *Port)
{
  return (Port->Power & TC_POWER_READY_MASK) ==
         MTK_MUSB_PLATFORM_HUSB311_VBUS_DETECTION_ENABLED;
}

static int
TcSafe0V(const TC_PORT *Port)
{
  return SpHusb311VbusSafe0V(Port->Power, Port->Vendor);
}

/* VBUS from another supply with no Rp on either CC pin of the sink
 * presentation: no source presents itself, but an audio accessory that
 * supplies VBUS might be there. Stock toggles Rp whatever VBUS does and
 * attaches Ra on both pins (CONFIG_TYPEC_CAP_AUDIO_ACC_SINK_VBUS); a charger
 * shows its Rp and keeps the sink presentation. */
static int
TcExternalVbusWithoutRp(const TC_PORT *Port)
{
  return TcVbus(Port) && (Port->Role == TC_SINK_ROLE) &&
         ((Port->Cc & 0x0FU) == 0U) &&
         ((Port->Cc & (MTK_MUSB_PLATFORM_HUSB311_CC_LOOKING_FOR_CONNECTION |
                       MTK_MUSB_PLATFORM_HUSB311_CC_RESERVED_MASK)) == 0U);
}

static void
TcPin(uint32_t Pins, uint8_t Pin, MTK_SC8989X_OTG_GPIO_STATE *Gpio)
{
  uint8_t Byte = (uint8_t)(Pins >> (Pin == MTK_SC8989X_OTG_GPIO_ENABLE_PIN ? 0U : 8U));

  Gpio->Mode = (uint32_t)(Byte >> 4);
  Gpio->Direction = (uint8_t)((Byte >> 1) & 1U);
  Gpio->PhysicalValue = (uint8_t)(Byte & 1U);
}

static int
TcReadPins(USB_TC *Tc, uint32_t *Pins)
{
  uint32_t Sample = 0U;

  if (Tc->Supply) {
    Sample = USB_TC_PIN_SAMPLE | Tc->Supply->Sample.Gpio48 |
             ((uint32_t)Tc->Supply->Sample.Gpio86 << 8);
  } else if (Tc->Io.ReadPins(Tc->Io.Context, &Sample) ||
      ((Sample & USB_TC_PIN_MARKER_MASK) != USB_TC_PIN_SAMPLE)) {
    return 1;
  }
  Tc->Pins = Sample;
  *Pins = Sample;
  return 0;
}

static void
TcMark(USB_TC *Tc, USB_TC_MARK Mark)
{
  if (Tc->LastMark == (uint32_t)Mark) return;
  Tc->LastMark = (uint32_t)Mark;
  if (Tc->Io.Mark != 0) Tc->Io.Mark(Tc->Io.Context, (uint32_t)Mark);
}

static void
TcNote(USB_TC *Tc, USB_TC_WHERE Where, uint32_t Status, uint32_t Detail)
{
  Tc->LastError = ((uint32_t)Where << 24) | ((Status & 0xFFU) << 16) |
                  (Detail & 0xFFFFU);
}

/* Keep the core's step and register; the value read there goes with them.
 * A probe names the observation that ended it (ProbeAbort): the reads of its
 * cleanup come later and would show the restored role instead. */
static void
TcNoteHusb(USB_TC *Tc, USB_TC_WHERE Where, MTK_HUSB311_TYPEC_STATUS Status)
{
  const MTK_HUSB311_TYPEC_DIAGNOSTIC *Diag =
    ((Where == UsbTcAtProbe) && (Tc->Husb.ProbeAbort.Step != 0U)) ?
      &Tc->Husb.ProbeAbort : &Tc->Husb.Diagnostic;

  TcNote(Tc, Where, (uint32_t)Status, ((uint32_t)Diag->Step << 8) | Diag->Register);
  Tc->LastValue = Diag->Value;
}

uint32_t
UsbTcPartner(const USB_TC *Tc)
{
  return ((uint32_t)Tc->Husb.ProbePartner << 24) | ((uint32_t)Tc->Husb.Partner << 16) |
         ((uint32_t)Tc->Husb.AttachedCcPin << 8) | Tc->Husb.ProbeCcStatus;
}

void
UsbTcGetAccessory(const USB_TC *Tc, USB_TC_ACCESSORY *Accessory)
{
  Accessory->Kind = MtkTypecAccessoryNone;
  Accessory->Orientation = MtkTypecOrientationUnknown;
  Accessory->Flags = 0U;
  Accessory->CcStatus = (uint8_t)(Tc->Port >> 16);
  if (Tc->State == UsbTcAccessory) {
    Accessory->Kind = MtkTypecAccessoryAudio;
    if (Tc->AccessoryVbus) Accessory->Flags = MTK_TYPEC_ACCESSORY_VBUS;
  } else if ((Tc->State == UsbTcSourcing) && !Tc->Adopted &&
             (Tc->Husb.Partner == MTK_HUSB311_TYPEC_PARTNER_DEBUG)) {
    Accessory->Kind = MtkTypecAccessoryDebug;
  } else if (Tc->State == UsbTcStopped) {
    Accessory->Flags = MTK_TYPEC_ACCESSORY_STOPPED;
  }
}

static uint32_t
TcBackoff(USB_TC *Tc)
{
  if (Tc->BackoffMs < USB_TC_BACKOFF_MIN_MS) {
    Tc->BackoffMs = USB_TC_BACKOFF_MIN_MS;
  } else if (Tc->BackoffMs > USB_TC_BACKOFF_MAX_MS / 2U) {
    Tc->BackoffMs = USB_TC_BACKOFF_MAX_MS;
  } else {
    Tc->BackoffMs *= 2U;
  }
  return Tc->BackoffMs;
}

static uint32_t
TcFault(USB_TC *Tc)
{
  TcMark(Tc, UsbTcMarkFault);
  Tc->Faults++;
  Tc->NeedPowerUp = 1U;
  Tc->State = UsbTcFaulted;
  return TcBackoff(Tc);
}

/* HUSB311 core callbacks. Same register access as the firmware adapter:
 * no PD transmit, reset, discharge or command register is reachable. */
static MTK_HUSB311_TYPEC_STATUS
TcHusbRead(void *Context, MTK_HUSB311_U8 Register, MTK_HUSB311_U8 Length,
           MTK_HUSB311_U8 *Bytes)
{
  USB_TC *Tc = (USB_TC *)Context;

  if ((Tc == 0) || (Bytes == 0) || (Length == 0U)) return MtkHusb311TypecInvalid;
  if (!TcReadTcpc(Tc, Register, Length, Bytes)) return MtkHusb311TypecSuccess;

  /* Only retry the read-only RX check while waiting for Rd. The SPB
   * adapter closes a failed target, so the next read opens it afresh.
   * The core still checks the returned byte and all source guards. */
  if ((Register != TC_REG_RX) || (Length != 1U) || Tc->Stopping || Tc->RxRetried ||
      (Tc->State != UsbTcProbing) || (Tc->Husb.State != MtkHusb311TypecStatePreparing) ||
      !Tc->Husb.ProbeWaitingForAttach || (Tc->Husb.Diagnostic.Step != 12U)) {
    return MtkHusb311TypecIoError;
  }
  Tc->RxRetried = 1U;
  if (Tc->Io.DelayMs(Tc->Io.Context, TC_STEP_MS)) return MtkHusb311TypecIoError;
  Tc->RxRetries++;
  if (TcReadTcpc(Tc, Register, Length, Bytes)) return MtkHusb311TypecIoError;
  Tc->RxRecovered++;
  return MtkHusb311TypecSuccess;
}

/* The stock start-up writes of MtkHusb311TypecPowerUp, admitted only while it
 * runs: the run values, the event bytes written back as read (write one to
 * clear), VCONN and BIST off. The firmware adapter admits the same set
 * (MusbHandoffDxe PowerUpTcpcWrite). Returns 1 for a read/modify/write, 0 for
 * a plain write, -1 for anything else. */
static int
TcPowerUpWrite(uint8_t Register, uint8_t Mask, uint8_t Value)
{
  switch (Register) {
    case MTK_HUSB311_TYPEC_REG_BMC_CTRL:
      return (Mask == 0xFFU && Value == MTK_HUSB311_TYPEC_BMC_RUN) ? 0 : -1;
    case MTK_HUSB311_TYPEC_REG_IDLE_CTRL:
      return (Mask == 0xFFU && Value == MTK_HUSB311_TYPEC_IDLE_RUN) ? 0 : -1;
    case MTK_HUSB311_TYPEC_REG_TTCPC_FILTER:
      return (Mask == 0xFFU && Value == MTK_HUSB311_TYPEC_TTCPC_FILTER_RUN) ? 0 : -1;
    case MTK_HUSB311_TYPEC_REG_VCONN_CLIMITEN:
      return (Mask == 0xFFU && Value == MTK_HUSB311_TYPEC_VCONN_CLIMIT_RUN) ? 0 : -1;
    case MTK_HUSB311_TYPEC_REG_COMMAND:
      return (Mask == 0xFFU && Value == MTK_HUSB311_TYPEC_CMD_ENABLE_VBUS_DETECT) ? 0 : -1;
    case MTK_HUSB311_TYPEC_REG_FAULT_STATUS:
    case MTK_HUSB311_TYPEC_REG_ALERT:
    case MTK_HUSB311_TYPEC_REG_ALERT_HIGH:
    case MTK_HUSB311_TYPEC_REG_VENDOR_ALERT:
      return (Mask == 0xFFU && Value != 0U) ? 0 : -1;
    case MTK_HUSB311_TYPEC_REG_POWER_CONTROL:
      return (Mask == MTK_HUSB311_TYPEC_POWER_VCONN_MASK && Value == 0U) ? 1 : -1;
    case MTK_HUSB311_TYPEC_REG_TCPC_CONTROL:
      return (Mask == MTK_HUSB311_TYPEC_TCPC_BIST_MASK && Value == 0U) ? 1 : -1;
    default:
      return -1;
  }
}

static MTK_HUSB311_TYPEC_STATUS
TcHusbUpdate(void *Context, MTK_HUSB311_U8 Register, MTK_HUSB311_U8 Mask,
             MTK_HUSB311_U8 Value)
{
  USB_TC *Tc = (USB_TC *)Context;
  uint8_t Old;
  int Kind;

  if (Tc == 0) return MtkHusb311TypecInvalid;
  if (Tc->PoweringUp && ((Kind = TcPowerUpWrite(Register, Mask, Value)) >= 0)) {
    if (Kind != 0) {
      if (TcRead8(Tc, Register, &Old)) return MtkHusb311TypecIoError;
      Value = (uint8_t)((Old & (uint8_t)~Mask) | Value);
    }
    return Tc->Io.WriteTcpc(Tc->Io.Context, Register, Value) ?
      MtkHusb311TypecIoError : MtkHusb311TypecSuccess;
  }
  if ((Register == MTK_HUSB311_TYPEC_REG_VENDOR_ALERT) ||
      (Register == MTK_HUSB311_TYPEC_REG_FAULT_STATUS)) {
    /* A literal write-one-to-clear of the requested event bits only: VBUS_80
     * and the CC events, or the VCONN over-current fault once VCONN is off. */
    if ((Mask == 0U) || (Value != Mask) ||
        ((Register == MTK_HUSB311_TYPEC_REG_VENDOR_ALERT) &&
         ((Value & (uint8_t)~(MTK_HUSB311_TYPEC_ALERT_VBUS_80_MASK | TC_VENDOR_EVENTS)) != 0U)) ||
        ((Register == MTK_HUSB311_TYPEC_REG_FAULT_STATUS) &&
         (Value != MTK_HUSB311_TYPEC_FAULT_VCONN_OC_MASK))) {
      return MtkHusb311TypecInvalid;
    }
    return Tc->Io.WriteTcpc(Tc->Io.Context, Register, Value) ?
      MtkHusb311TypecIoError : MtkHusb311TypecSuccess;
  }
  /* Masked updates: role, header and RX detection; for a VCONN source the
   * plug orientation, VCONN, and auto idle between the two stock values. */
  if ((Mask == 0U) || ((Value & (uint8_t)~Mask) != 0U) ||
      ((Register != TC_REG_ROLE) && (Register != TC_REG_HEADER) &&
       (Register != TC_REG_RX) &&
       ((Register != TC_REG_TCPC) || (Mask != MTK_HUSB311_TYPEC_TCPC_ORIENT_MASK)) &&
       ((Register != TC_REG_POWER_CONTROL) || (Mask != MTK_HUSB311_TYPEC_POWER_VCONN_MASK)) &&
       ((Register != MTK_HUSB311_TYPEC_REG_IDLE_CTRL) ||
        (Mask != MTK_HUSB311_TYPEC_IDLE_AUTO_MASK)))) {
    return MtkHusb311TypecInvalid;
  }
  if (TcRead8(Tc, Register, &Old)) return MtkHusb311TypecIoError;
  Old = (uint8_t)((Old & (uint8_t)~Mask) | Value);
  if ((Register == MTK_HUSB311_TYPEC_REG_IDLE_CTRL) &&
      (Old != MTK_HUSB311_TYPEC_IDLE_RUN) && (Old != MTK_HUSB311_TYPEC_IDLE_VCONN)) {
    return MtkHusb311TypecInvalid;
  }
  return Tc->Io.WriteTcpc(Tc->Io.Context, Register, Old) ?
    MtkHusb311TypecIoError : MtkHusb311TypecSuccess;
}

static MTK_HUSB311_TYPEC_STATUS
TcHusbDelay(void *Context, MTK_HUSB311_U32 Milliseconds)
{
  USB_TC *Tc = (USB_TC *)Context;

  if ((Tc == 0) || (Milliseconds > 5000U)) return MtkHusb311TypecNotReady;
  return Tc->Io.DelayMs(Tc->Io.Context, Milliseconds) ?
    MtkHusb311TypecNotReady : MtkHusb311TypecSuccess;
}

static MTK_HUSB311_TYPEC_STATUS
TcHusbGuards(void *Context, MTK_HUSB311_TYPEC_GUARDS *Guards)
{
  USB_TC *Tc = (USB_TC *)Context;
  uint8_t Boost, Power, Vendor;

  if ((Tc == 0) || (Guards == 0)) return MtkHusb311TypecInvalid;
  *Guards = (MTK_HUSB311_TYPEC_GUARDS){0};
  if (TcReadCharger(Tc, MTK_SC8989X_OTG_REG_BOOST_CONTROL, &Boost) ||
      TcRead8(Tc, TC_REG_POWER, &Power) || TcRead8(Tc, TC_REG_VENDOR, &Vendor)) {
    return MtkHusb311TypecIoError;
  }
  Guards->PowerBusLeaseHeld = 1U;
  Guards->TcpcInitialized =
    (Power & MTK_MUSB_PLATFORM_HUSB311_TCPC_INITIALIZING) == 0U;
  Guards->CcDetectionEnabled =
    (Power & MTK_MUSB_PLATFORM_HUSB311_VBUS_DETECTION_ENABLED) != 0U;
  Guards->ScBoostEnabled = (Boost & MTK_SC8989X_OTG_REG03_BOOST_MASK) != 0U;
  Guards->HusbVbusSafe0V = SpHusb311VbusSafe0V(Power, Vendor) ? 1U : 0U;
  /* The onboard hub owns the host data path; CC never stops the controller. */
  Guards->IndependentControllerRole = 1U;
  return MtkHusb311TypecSuccess;
}

static int
TcSourceValid(USB_TC *Tc)
{
  return MtkHusb311TypecValidateSource(&Tc->Husb, Tc->Token) ==
         MtkHusb311TypecSuccess;
}

/* During a SetVbusSource call the provider owns the charger lock. The
 * HUSB311 guards use the snapshot taken before the call, never a new query.
 * The provider itself reads and verifies the charger and both pins. */
int32_t
UsbTcEvidence(void *Context, MTK_CHARGER_TCPC_EVIDENCE *Evidence)
{
  USB_TC *Tc = Context;
  TC_PORT P;
  uint8_t Id[4];
  if (!Tc || !Evidence || !Tc->Supply || !TcSourceValid(Tc) ||
      TcReadTcpc(Tc, MTK_HUSB311_TYPEC_REG_VENDOR_ID, 4U, Id) ||
      TcReadPort(Tc, &P)) return (int32_t)0xc00000a3;
  *Evidence = (MTK_CHARGER_TCPC_EVIDENCE){0};
  Evidence->VendorId = (uint16_t)(Id[0] | (Id[1] << 8));
  Evidence->DeviceId = (uint16_t)(Id[2] | (Id[3] << 8));
  Evidence->PowerStatus = P.Power;
  Evidence->VendorStatus97 = P.Vendor;
  Evidence->CcStatus = P.Cc;
  Evidence->RoleControl = P.Role;
  if (P.PowerControl & MTK_HUSB311_TYPEC_POWER_VCONN_MASK) {
    Evidence->TcpcControl = P.TcpcControl;
    Evidence->PowerControl = P.PowerControl;
  }
  return 0;
}

int32_t
UsbTcConfirm(void *Context, uint8_t Cc, uint8_t Role)
{
  USB_TC *Tc = Context;
  TC_PORT P;
  if (!Tc || !Tc->Supply || !TcSourceValid(Tc) || TcReadPort(Tc, &P) ||
      P.Cc != Cc || P.Role != Role || !TcSourceAttached(Tc, &P) ||
      !TcPortReady(&P) || !TcSafe0V(&P)) return (int32_t)0xc00000a3;
  return 0;
}

static int
TcCanSuspendSink(const USB_TC *Tc)
{
  return Tc->Supply && (Tc->Supply->Sink.Features & MTK_CHARGER_SINK_POLICY_SUSPEND);
}

/* An unreadable or changing TCPC cannot authorize a high current. The
 * charger still measures VBUS. The hub owns D+/D- even while CC is idle. */
void
UsbTcInput(USB_TC *Tc, MTK_CHARGER_INPUT *Input)
{
  TC_PORT P, Q;
  uint8_t Id[4], Cc1, Cc2;
  int PdSink = Tc->PdOn && Tc->Husb.Sink;
  *Input = (MTK_CHARGER_INPUT){0};
  Input->Size = sizeof(*Input);
  Input->Flags = MTK_CHARGER_INPUT_DATA_ACTIVE;
  if (TcCanSuspendSink(Tc) && Tc->Supply->Sample.State == MtkChargerVbusOff &&
      ((Tc->PdOn && (Tc->Pd.State == UsbPdPrsSnkWaitOff || Tc->Pd.State == UsbPdPrsSnkOn)) ||
       (Tc->State == UsbTcReleasing && Tc->Phase == 3U))) {
    Input->Flags |= MTK_CHARGER_INPUT_SUSPEND_SINK;
    return;
  }
  if (Tc->PdOn && UsbPdHoldsVbus(&Tc->Pd)) {
    Input->Flags |= MTK_CHARGER_INPUT_HARD_RESET;
    if (!PdSink) {
      Input->Flags |= MTK_CHARGER_INPUT_SOURCING;
      return;
    }
  }
  if (Tc->Supply->Sample.State != MtkChargerVbusOff) {
    Input->Flags |= MTK_CHARGER_INPUT_SOURCING;
    return;
  }
  Input->Kind = MtkChargerInputVbusOnly;
  Input->VoltageMv = 5000;
  if (TcReadTcpc(Tc, MTK_HUSB311_TYPEC_REG_VENDOR_ID, 4U, Id) ||
      Id[0] != 0x99 || Id[1] != 0x2e || Id[2] != 0x11 || Id[3] != 0x03 ||
      TcReadPort(Tc, &P) || TcReadPort(Tc, &Q) || !TcPortReady(&P) ||
      P.Power != Q.Power || P.Vendor != Q.Vendor || P.Cc != Q.Cc ||
      P.Role != Q.Role || P.TcpcControl != Q.TcpcControl || P.PowerControl != Q.PowerControl) return;
  if (!TcVbus(&P)) {
    if (TcSafe0V(&P)) {
      Input->Kind = MtkChargerInputNone;
      Input->VoltageMv = 0;
    }
    return;
  }
  if ((P.Vendor & MTK_HUSB311_TYPEC_ALERT_VBUS_80_MASK) ||
      (P.Cc & (MTK_MUSB_PLATFORM_HUSB311_CC_RESERVED_MASK |
               MTK_MUSB_PLATFORM_HUSB311_CC_LOOKING_FOR_CONNECTION)) ||
      !(P.Cc & MTK_MUSB_PLATFORM_HUSB311_CC_CONNECT_RESULT)) return;
  Cc1 = P.Cc & 3U;
  Cc2 = (P.Cc >> 2) & 3U;
  if ((!Cc1) == (!Cc2)) return;
  if (PdSink) {
    if (P.Role != Tc->Husb.ExpectedRoleControl ||
        ((P.TcpcControl ^ Tc->Husb.ExpectedTcpcControl) & MTK_HUSB311_TYPEC_TCPC_ORIENT_MASK) ||
        ((P.PowerControl ^ Tc->Husb.ExpectedPowerControl) & MTK_HUSB311_TYPEC_POWER_VCONN_MASK) ||
        Tc->Husb.AttachedCcPin != (Cc1 ? MTK_HUSB311_TYPEC_CC_PIN_1 : MTK_HUSB311_TYPEC_CC_PIN_2)) return;
  } else if ((P.PowerControl & MTK_HUSB311_TYPEC_POWER_VCONN_MASK) ||
             (P.Role & (MTK_MUSB_PLATFORM_HUSB311_ROLE_RESERVED_MASK | 0x0fU)) != TC_SINK_ROLE) {
    return;
  }
  Input->Kind = MtkChargerInputTypec;
  Input->Rp = Cc1 ? Cc1 : Cc2;
  Input->CurrentMa = Input->Rp == MtkChargerRp3000 ? 3000 :
                     Input->Rp == MtkChargerRp1500 ? 1500 : 500;
  if (PdSink && Tc->Pd.Contract.Valid && Tc->Pd.Contract.PowerRole == USB_PD_ROLE_SINK &&
      !(Input->Flags & MTK_CHARGER_INPUT_HARD_RESET)) {
    Input->Kind = MtkChargerInputPdFixed;
    /* Under a contract a PD 3.0 source flips Rp between SinkTxOk (3.0 A)
     * and SinkTxNG (1.5 A) around each of its message sequences. That is
     * collision avoidance, not a current, and it must not make a report. */
    Input->Rp = MtkChargerRpNone;
    Input->VoltageMv = Tc->SinkMv;
    Input->CurrentMa = Tc->SinkMa;
    if (Tc->Pd.Contract.Pdo & (1U << 27)) Input->Flags |= MTK_CHARGER_INPUT_UNCONSTRAINED;
    if (Tc->Pd.State == UsbPdSnkSelectCap || Tc->Pd.State == UsbPdSnkTransition)
      Input->Flags |= MTK_CHARGER_INPUT_REQUESTING;
  }
}

/* SC8989x OTG core callbacks, as the firmware adapter provides them. */
static MTK_SC8989X_OTG_STATUS
TcOtgEvidence(void *Context, MTK_SC8989X_OTG_EVIDENCE *Out)
{
  USB_TC *Tc = (USB_TC *)Context;
  uint8_t Id[2];
  uint32_t Pins;
  TC_PORT Port;

  if ((Tc == 0) || (Out == 0)) return MtkSc8989xOtgInvalid;
  /* Turning the boost on needs the source presentation the probe owns. */
  if (!Tc->OtgCleaning && !TcSourceValid(Tc)) return MtkSc8989xOtgNotReady;
  if (TcReadCharger(Tc, MTK_SC8989X_OTG_REG_PART_ID, &Out->ScPartIdRegister) ||
      TcReadCharger(Tc, MTK_SC8989X_OTG_REG_CHARGE_CONTROL, &Out->ScReg00) ||
      TcReadCharger(Tc, MTK_SC8989X_OTG_REG_BOOST_CONTROL, &Out->ScReg03) ||
      TcReadCharger(Tc, MTK_SC8989X_OTG_REG_BOOST_LIMIT, &Out->ScReg0A)) {
    return MtkSc8989xOtgIoError;
  }
  /* Turning the boost off depends on the charger and the pins only. */
  if (!Tc->OtgCleaning) {
    if (TcReadTcpc(Tc, MTK_HUSB311_TYPEC_REG_VENDOR_ID, 2U, Id)) return MtkSc8989xOtgIoError;
    Out->Husb311VendorId = (uint16_t)(Id[0] | ((uint16_t)Id[1] << 8));
    if (TcReadTcpc(Tc, MTK_HUSB311_TYPEC_REG_DEVICE_ID, 2U, Id)) return MtkSc8989xOtgIoError;
    Out->Husb311DeviceId = (uint16_t)(Id[0] | ((uint16_t)Id[1] << 8));
    if (TcReadPort(Tc, &Port)) return MtkSc8989xOtgIoError;
    Out->Husb311RoleControl = Port.Role;
    Out->Husb311CcStatus = Port.Cc;
    Out->Husb311PowerStatus = Port.Power;
    Out->Husb311VendorStatusReg97 = Port.Vendor;
    /* Only a VCONN source reports these; the classifier ignores them otherwise. */
    if ((Port.PowerControl & MTK_HUSB311_TYPEC_POWER_VCONN_MASK) != 0U) {
      Out->Husb311TcpcControl = Port.TcpcControl;
      Out->Husb311PowerControl = Port.PowerControl;
    }
  }
  if (TcReadPins(Tc, &Pins)) return MtkSc8989xOtgIoError;
  TcPin(Pins, MTK_SC8989X_OTG_GPIO_ENABLE_PIN, &Out->Gpio48);
  TcPin(Pins, MTK_SC8989X_OTG_GPIO_OTG_PIN, &Out->Gpio86);
  return MtkSc8989xOtgSuccess;
}

static MTK_SC8989X_OTG_STATUS
TcOtgUpdate(void *Context, uint8_t Register, uint8_t Mask, uint8_t Value)
{
  USB_TC *Tc = (USB_TC *)Context;
  uint8_t Old, Boost;
  TC_PORT Port;
  int Profile = (Register == MTK_SC8989X_OTG_REG_BOOST_LIMIT) &&
                (Mask == MTK_SC8989X_OTG_BOOST_PROFILE_MASK);

  if ((Tc == 0) || (Mask == 0U) || ((Value & (uint8_t)~Mask) != 0U) ||
      (((Register != MTK_SC8989X_OTG_REG_CHARGE_CONTROL) ||
        (Mask != MTK_SC8989X_OTG_REG00_CLEAR_MASK)) &&
       ((Register != MTK_SC8989X_OTG_REG_BOOST_CONTROL) ||
        ((Mask != MTK_SC8989X_OTG_REG03_CLEAR_MASK) &&
         (Mask != MTK_SC8989X_OTG_REG03_BOOST_MASK))) && !Profile)) {
    return MtkSc8989xOtgInvalid;
  }
  if (Profile) {
    if (TcReadCharger(Tc, MTK_SC8989X_OTG_REG_BOOST_CONTROL, &Boost)) {
      return MtkSc8989xOtgIoError;
    }
    if ((Boost & MTK_SC8989X_OTG_REG03_BOOST_MASK) != 0U) return MtkSc8989xOtgNotReady;
  }
  if (TcReadCharger(Tc, Register, &Old)) return MtkSc8989xOtgIoError;
  if ((Register == MTK_SC8989X_OTG_REG_BOOST_CONTROL) &&
      (Mask == MTK_SC8989X_OTG_REG03_BOOST_MASK) && (Value != 0U)) {
    /* The core sample precedes this read. Recheck the connector right before
     * the boost write: same sink, same role, nothing else driving VBUS. */
    if (TcReadPort(Tc, &Port)) return MtkSc8989xOtgIoError;
    if (!TcSourceValid(Tc)) return MtkSc8989xOtgNotReady;
    if ((Port.Role != Tc->Otg.InitialHusb311RoleControl) ||
        (Port.Cc != Tc->Otg.InitialHusb311CcStatus) ||
        !TcSourceAttached(Tc, &Port) ||
        !TcPortReady(&Port) || !TcSafe0V(&Port)) {
      return MtkSc8989xOtgNotReady;
    }
  }
  return Tc->Io.WriteCharger(Tc->Io.Context, Register,
                             (uint8_t)((Old & (uint8_t)~Mask) | Value)) ?
    MtkSc8989xOtgIoError : MtkSc8989xOtgSuccess;
}

static MTK_SC8989X_OTG_STATUS
TcOtgWriteGpio(void *Context, uint8_t Pin, uint8_t Value)
{
  USB_TC *Tc = (USB_TC *)Context;
  MTK_SC8989X_OTG_GPIO_STATE Gpio;
  uint32_t Pins;

  if ((Tc == 0) || ((Pin != MTK_SC8989X_OTG_GPIO_ENABLE_PIN) &&
      (Pin != MTK_SC8989X_OTG_GPIO_OTG_PIN)) || (Value > 1U)) {
    return MtkSc8989xOtgInvalid;
  }
  /* Only the output latch changes; never the pin function or direction. */
  if (TcReadPins(Tc, &Pins)) return MtkSc8989xOtgNotReady;
  TcPin(Pins, Pin, &Gpio);
  if ((Gpio.Mode != MTK_SC8989X_OTG_GPIO_MODE_GPIO) ||
      (Gpio.Direction != MTK_SC8989X_OTG_GPIO_DIRECTION_OUTPUT)) {
    return MtkSc8989xOtgNotReady;
  }
  return Tc->Io.WritePin(Tc->Io.Context, Pin, Value) ?
    MtkSc8989xOtgIoError : MtkSc8989xOtgSuccess;
}

static uint32_t
TcReleasing(USB_TC *Tc);

static uint32_t
TcNow(USB_TC *Tc)
{
  return Tc->Io.NowMs(Tc->Io.Context);
}

/* PD engine callbacks (USB_PD_IO). The engine reads the alert and receive
 * registers and writes only the PD alert bits, the transmit buffer and
 * TRANSMIT; everything else goes through the HUSB311 core under the token. */
static int
TcPdRead(void *Context, uint8_t Register, uint8_t Length, uint8_t *Bytes)
{
  return TcReadTcpc((USB_TC *)Context, Register, Length, Bytes);
}

static int
TcPdWrite(void *Context, uint8_t Register, uint8_t Length, const uint8_t *Bytes)
{
  USB_TC *Tc = (USB_TC *)Context;

  if (!Tc->PdOn || (Length == 0U)) return 1;
  if (Register == TC_REG_ALERT) {
    /* Write one to clear, PD bits only. */
    if ((Length != 2U) ||
        ((((uint16_t)Bytes[0] | ((uint16_t)Bytes[1] << 8)) & (uint16_t)~TC_PD_ALERTS) != 0U)) {
      return 1;
    }
  } else if (Register == TC_REG_TX_BUFFER) {
    /* TX_BYTE_COUNT, then the header and up to seven objects. */
    if ((Length < 3U) || (Length > 31U) || (Bytes[0] != (uint8_t)(Length - 1U))) return 1;
  } else if ((Register != TC_REG_TRANSMIT) || (Length != 1U)) {
    return 1;
  }
  if (Length == 1U) return Tc->Io.WriteTcpc(Tc->Io.Context, Register, Bytes[0]);
  return Tc->Io.WriteTcpcBlock(Tc->Io.Context, Register, Length, Bytes);
}

static int
TcPdSetRx(void *Context, uint8_t Rx)
{
  USB_TC *Tc = (USB_TC *)Context;

  return MtkHusb311TypecSetPdRx(&Tc->Husb, Tc->Token, Rx) != MtkHusb311TypecSuccess;
}

static int
TcPdSinkReady(const USB_TC *Tc)
{
  return Tc->Supply && Tc->Supply->Sink.Size == sizeof(Tc->Supply->Sink);
}

static uint32_t
TcPdCaps(USB_TC *Tc, uint8_t PowerRole, uint8_t DataRole)
{
  if (Tc->EarlySink) return 0U;
  if (PowerRole == USB_PD_ROLE_SOURCE) {
    uint32_t Caps = TcPdSinkReady(Tc) ? USB_PD_CAN_PR_SWAP : 0U;
    if (Tc->Husb.Partner == MTK_HUSB311_TYPEC_PARTNER_VCONN_SINK)
      Caps |= USB_PD_CAN_VCONN_ON | USB_PD_CAN_VCONN_OFF;
    return Caps;
  }
  uint32_t Data = USB_PD_CAN_DR_TO_DFP;
  if (Tc->UrsData) {
    Data = UsbPdSinkHasData(&Tc->Pd) && TcPdSinkReady(Tc) &&
           (Tc->Supply->Sink.Features & MTK_CHARGER_SINK_POLICY_CONFIRM_DATA_LINES) ?
           (USB_PD_CAN_DR_TO_DFP | USB_PD_CAN_DR_TO_UFP) : 0U;
  }
  return Data | USB_PD_CAN_VCONN_ON | USB_PD_CAN_VCONN_OFF |
         ((TcCanSuspendSink(Tc) && DataRole == USB_PD_ROLE_DFP) ? USB_PD_CAN_PR_SWAP : 0U);
}

int
UsbTcRequestRoleSwap(USB_TC *Tc, USB_PD_SWAP_KIND Kind, uint8_t Role)
{
  if (!Tc->UrsData || !Tc->PdOn || !Tc->Token || Tc->Stopping || Tc->PdRecover ||
      (Tc->State != UsbTcSinking && Tc->State != UsbTcSourcing)) return 0;
  Tc->Pd.Caps = TcPdCaps(Tc, Tc->Pd.PowerRole, Tc->Pd.DataRole);
  return UsbPdRequestRoleSwap(&Tc->Pd, Kind, Role, TcNow(Tc));
}

static int
TcPdSetRoles(void *Context, uint8_t PowerRole, uint8_t DataRole)
{
  USB_TC *Tc = (USB_TC *)Context;

  if (MtkHusb311TypecSetPdRoles(&Tc->Husb, Tc->Token, PowerRole, DataRole) != MtkHusb311TypecSuccess)
    return 1;
  Tc->Pd.Caps = TcPdCaps(Tc, PowerRole, DataRole);
  return 0;
}

static MTK_SC8989X_OTG_STATUS
TcVbusOn(USB_TC *Tc);
static MTK_SC8989X_OTG_STATUS
TcVbusOff(USB_TC *Tc);
static int
TcVconnOff(USB_TC *Tc, int KeepOrientation);

static int
TcPdSourceVbus(void *Context, int On)
{
  USB_TC *Tc = (USB_TC *)Context;
  MTK_SC8989X_OTG_STATUS Status;

  if (!Tc->Supply || (On && Tc->EarlySink)) return 1;
  /* The role transition must complete before a request for source power. */
  if (Tc->Husb.Sink != 0U) return On ? 1 : 0;
  if (On && Tc->Pd.State == UsbPdPrsSnkOn && !TcSourceValid(Tc))
    return USB_PD_PORT_PENDING;
  Status = On ? TcVbusOn(Tc) : TcVbusOff(Tc);
  if (Status != MtkSc8989xOtgSuccess) {
    TcNote(Tc, On ? UsbTcAtEnable : UsbTcAtDisable, (uint32_t)Status,
           ((uint32_t)Tc->Otg.OwnedMask << 8) | Tc->Otg.RestoredMask);
    return 1;
  }
  return 0;
}

/* VCONN off and on again for a Hard Reset or a VCONN_Swap, on the Ra pin
 * the probe found. */
static int
TcPdVconn(void *Context, int On)
{
  USB_TC *Tc = (USB_TC *)Context;
  MTK_HUSB311_TYPEC_STATUS Status;

  if (!On) return TcVconnOff(Tc, 1);
  if (Tc->EarlySink) return 1;
  Status = MtkHusb311TypecSetPdVconn(&Tc->Husb, Tc->Token, 1);
  if (Status != MtkHusb311TypecSuccess) {
    TcNoteHusb(Tc, UsbTcAtVconn, Status);
    return 1;
  }
  if (!Tc->VconnLive) {
    Tc->VconnLive = 1U;
    Tc->VconnOns++;
  }
  return 0;
}

/* Change CC only after the old power source is off. A sink getting ready
 * to source must have isolated the old charge input through BAT0. */
static int
TcPdPresent(void *Context, uint8_t PowerRole)
{
  USB_TC *Tc = (USB_TC *)Context;
  MTK_HUSB311_TYPEC_STATUS Status;

  if (PowerRole == USB_PD_ROLE_SOURCE) {
    if (Tc->EarlySink || !TcCanSuspendSink(Tc) || !Tc->Supply->SinkSuspended ||
        Tc->Pd.DataRole != USB_PD_ROLE_DFP)
      return 1;
    Status = MtkHusb311TypecPresentSource(&Tc->Husb, Tc->Token);
  } else {
    Status = MtkHusb311TypecPresentSink(&Tc->Husb, Tc->Token);
  }
  if (Status != MtkHusb311TypecSuccess) {
    TcNoteHusb(Tc, UsbTcAtSink, Status);
    return 1;
  }
  return 0;
}

static int
TcPdVbus(void *Context)
{
  USB_TC *Tc = (USB_TC *)Context;
  uint8_t Power, Vendor;

  const uint8_t Detect = MTK_MUSB_PLATFORM_HUSB311_VBUS_DETECTION_ENABLED;

  if (TcRead8(Tc, TC_REG_POWER, &Power) || TcRead8(Tc, TC_REG_VENDOR, &Vendor) ||
      (Power & (MTK_MUSB_PLATFORM_HUSB311_TCPC_INITIALIZING | Detect)) != Detect) {
    return USB_PD_VBUS_BETWEEN;
  }
  if (SpHusb311VbusSafe0V(Power, Vendor)) return USB_PD_VBUS_SAFE0V;
  return (Power & MTK_MUSB_PLATFORM_HUSB311_VBUS_PRESENT) != 0U &&
         !(Vendor & MTK_HUSB311_TYPEC_ALERT_VBUS_80_MASK) ?
    USB_PD_VBUS_PRESENT : USB_PD_VBUS_BETWEEN;
}

/* Rp 3.0 A with a contract, 1.5 A before a PD 3.0 message sequence. */
static int
TcPdSetSinkTx(void *Context, int Ok)
{
  USB_TC *Tc = (USB_TC *)Context;

  return MtkHusb311TypecSetSourceRp(&Tc->Husb, Tc->Token,
           Ok ? MTK_HUSB311_TYPEC_RP_3000 : MTK_HUSB311_TYPEC_RP_1500) !=
         MtkHusb311TypecSuccess;
}

/* As a PD 3.0 sink: the source shows Rp 3.0 A (SinkTxOk) on the CC pin. */
static int
TcPdSinkTxOk(void *Context)
{
  USB_TC *Tc = (USB_TC *)Context;
  uint8_t Cc;

  if ((Tc->Husb.Sink == 0U) || TcRead8(Tc, MTK_HUSB311_TYPEC_REG_CC_STATUS, &Cc)) return 0;
  return ((Tc->Husb.AttachedCcPin == MTK_HUSB311_TYPEC_CC_PIN_2 ? (Cc >> 2) : Cc) & 3U) == 3U;
}

/* What PD lets the sink draw; recorded for the charger owner. */
static void
TcPdSinkInput(void *Context, uint32_t MilliVolts, uint32_t MilliAmps)
{
  USB_TC *Tc = (USB_TC *)Context;

  Tc->SinkMv = MilliVolts;
  Tc->SinkMa = MilliAmps;
  Tc->SinkInputs++;
}

static void
TcPdErrorRecovery(void *Context)
{
  ((USB_TC *)Context)->PdRecover = 1U;
}

/* Start the engine for the source just switched on (a sink, or an Rd+Ra
 * partner with VCONN on its Ra pin: VCONN_Swap possible), or for the sink
 * lease just taken (DR_Swap to DFP, the role Windows has anyway). */
static void
TcPdStart(USB_TC *Tc, uint8_t PowerRole)
{
  uint8_t Vconn = 0U;

  if (!Tc->PdCapable || !Tc->Supply || Tc->Adopted) return;
  if (TcPdSinkReady(Tc)) {
    const MTK_CHARGER_SINK_POLICY *Policy = &Tc->Supply->Sink;
    USB_PD_SINK_LIMITS Limits = { Policy->MinVoltageMv, Policy->MaxVoltageMv,
                                 Policy->MaxCurrentMa, Policy->MaxPowerMw };
    UsbPdSetSinkLimits(&Tc->Pd, &Limits);
  }
  if (PowerRole == USB_PD_ROLE_SINK) {
    if (Tc->Husb.Sink == 0U || !TcPdSinkReady(Tc)) return;
  } else {
    if (Tc->Supply->Sample.State != MtkChargerVbusOn ||
        ((Tc->Husb.Partner != MTK_HUSB311_TYPEC_PARTNER_SINK) &&
         (Tc->Husb.Partner != MTK_HUSB311_TYPEC_PARTNER_VCONN_SINK))) {
      return;
    }
    Vconn = (uint8_t)(Tc->Husb.Partner == MTK_HUSB311_TYPEC_PARTNER_VCONN_SINK);
  }
  Tc->PdOn = 1U;
  Tc->PdRecover = 0U;
  Tc->CheckAt = TcNow(Tc) + USB_TC_SOURCE_CHECK_MS;
  UsbPdStart(&Tc->Pd, PowerRole, Vconn,
             TcPdCaps(Tc, PowerRole, PowerRole == USB_PD_ROLE_SOURCE ? USB_PD_ROLE_DFP : USB_PD_ROLE_UFP),
             TcNow(Tc));
}

/* Stop the engine before the release: its alert bits cleared, then
 * reception off, which gives the transmit results back to the core. */
void
UsbTcStopPd(USB_TC *Tc)
{
  uint8_t Alert[2];
  uint16_t Bits;

  if (!Tc->PdOn) return;
  UsbPdStop(&Tc->Pd);
  if ((Tc->Husb.State == MtkHusb311TypecStateOwned) &&
      !TcReadTcpc(Tc, TC_REG_ALERT, 2U, Alert)) {
    Bits = (uint16_t)(((uint16_t)Alert[0] | ((uint16_t)Alert[1] << 8)) & TC_PD_ALERTS);
    Alert[0] = (uint8_t)Bits;
    Alert[1] = (uint8_t)(Bits >> 8);
    if (Bits != 0U) (void)TcPdWrite(Tc, TC_REG_ALERT, 2U, Alert);
  }
  Tc->PdOn = 0U;
  Tc->PdRecover = 0U;
  if (Tc->Husb.State == MtkHusb311TypecStateOwned) {
    (void)MtkHusb311TypecSetPdRx(&Tc->Husb, Tc->Token, 0U);
  }
}

/* The VBUS source boundary. Everything that switches connector VBUS goes
 * through these two: today the SC8989x OTG boost (GPIO48, GPIO86 and the
 * charger's OTG_CONFIG), sequenced and verified by the shared OTG core. */
static MTK_SC8989X_OTG_STATUS
TcVbusOn(USB_TC *Tc)
{
  if (Tc->Supply)
    return Tc->Supply->Set(Tc->Io.Context, 1) ? MtkSc8989xOtgNotReady : MtkSc8989xOtgSuccess;
  return MtkSc8989xOtgEnableCold(&Tc->Otg);
}

static MTK_SC8989X_OTG_STATUS
TcVbusOff(USB_TC *Tc)
{
  MTK_SC8989X_OTG_STATUS Status = MtkSc8989xOtgSuccess;

  if (Tc->Supply)
    return Tc->Supply->Set(Tc->Io.Context, 0) ? MtkSc8989xOtgNotReady : MtkSc8989xOtgSuccess;
  Tc->OtgCleaning = 1U;
  if (MtkSc8989xOtgIsQuarantined(&Tc->Otg)) {
    Status = MtkSc8989xOtgRetryCleanup(&Tc->Otg);
  } else if (MtkSc8989xOtgIsOutputEnabled(&Tc->Otg)) {
    Status = MtkSc8989xOtgDisable(&Tc->Otg);
  }
  Tc->OtgCleaning = 0U;
  return Status;
}

/* VCONN off right after VBUS (mainline tcpm_reset_port order). A failure
 * leaves it to the release, which turns VCONN off before anything else. */
static int
TcVconnOff(USB_TC *Tc, int KeepOrientation)
{
  MTK_HUSB311_TYPEC_STATUS Status;
  uint8_t Faults = Tc->Husb.VconnFaults;

  if ((Tc->Husb.State != MtkHusb311TypecStateOwned) ||
      ((Tc->Husb.OwnedFields & MTK_HUSB311_TYPEC_TOKEN_FIELD_VCONN) == 0U)) {
    return 0;
  }
  Status = KeepOrientation ? MtkHusb311TypecSetPdVconn(&Tc->Husb, Tc->Token, 0) :
                             MtkHusb311TypecStopVconn(&Tc->Husb, Tc->Token);
  if (Tc->VconnLive && ((Tc->Husb.OwnedFields & MTK_HUSB311_TYPEC_TOKEN_FIELD_VCONN) == 0U)) {
    Tc->VconnLive = 0U;
    Tc->VconnOffs++;
  }
  if (Status != MtkHusb311TypecSuccess) TcNoteHusb(Tc, UsbTcAtVconn, Status);
  /* The adapter overloaded VCONN: back off like a boost overload. */
  if (Tc->Husb.VconnFaults != Faults) {
    Tc->VconnFaultsSeen = Tc->Husb.VconnFaults;
    TcNote(Tc, UsbTcAtVconn, MtkHusb311TypecNotReady,
           (19U << 8) | MTK_HUSB311_TYPEC_REG_FAULT_STATUS);
    Tc->LastValue = MTK_HUSB311_TYPEC_FAULT_VCONN_OC_MASK;
    Tc->SourceFailed = 1U;
  }
  return Status != MtkHusb311TypecSuccess;
}

/* Start the TCPC the stock way (MtkHusb311TypecPowerUp): front end and VBUS
 * detection on, VCONN and BIST off, fault and alert latches cleared. The
 * firmware runs this only before its own cold probe, and whatever ran the
 * chip since can leave event bits latched that the probe refuses, such as a
 * vendor alert other than VBUS_80. Returns 0 when the chip is up. */
static int
TcPowerUp(USB_TC *Tc)
{
  MTK_HUSB311_TYPEC_STATUS Status;
  int Refused;

  TcMark(Tc, UsbTcMarkPowerUp);
  Tc->PowerUps++;
  Tc->PoweringUp = 1U;
  Status = MtkHusb311TypecPowerUp(&Tc->Husb);
  Tc->PoweringUp = 0U;
  if (Status == MtkHusb311TypecSuccess) {
    Tc->NeedPowerUp = 0U;
    return 0;
  }
  /* Only a refusal names a register; the diagnostic is stale otherwise. */
  Refused = (Status == MtkHusb311TypecNotReady);
  TcNote(Tc, UsbTcAtPowerUp, (uint32_t)Status,
         ((uint32_t)Tc->Husb.PowerUpStep << 8) |
         (Refused ? Tc->Husb.Diagnostic.Register : 0U));
  Tc->LastValue = Refused ? Tc->Husb.Diagnostic.Value : 0U;
  Tc->NeedPowerUp = 1U;
  return 1;
}

/* Latched bits the probe would refuse (MtkHusb311TypecBeginSourceProbe reads
 * the same registers): fault status, alerts outside CC/power status and the
 * transmit result, vendor alerts other than VBUS_80. Nonzero when the TCPC
 * needs a power-up first, or when the registers cannot be read. */
static int
TcLatched(USB_TC *Tc)
{
  uint8_t Alert[2], Fault, Vendor;
  uint16_t Value;

  if (TcReadTcpc(Tc, MTK_HUSB311_TYPEC_REG_ALERT, 2U, Alert) ||
      TcRead8(Tc, MTK_HUSB311_TYPEC_REG_FAULT_STATUS, &Fault) ||
      TcRead8(Tc, MTK_HUSB311_TYPEC_REG_VENDOR_ALERT, &Vendor)) {
    return 1;
  }
  Value = (uint16_t)(Alert[0] | ((uint16_t)Alert[1] << 8));
  return ((Value & (uint16_t)~(MTK_HUSB311_TYPEC_ALERT_ALLOWED_MASK |
                               MTK_HUSB311_TYPEC_ALERT_TX_RESULT_MASK)) != 0U) ||
         (Fault != 0U) ||
         ((Vendor & (uint8_t)~MTK_HUSB311_TYPEC_ALERT_VBUS_80_MASK) != 0U);
}

/* Write back the latched TC_VENDOR_EVENTS bits (write one to clear). */
static int
TcClearEvents(USB_TC *Tc)
{
  uint8_t Vendor;

  if (TcRead8(Tc, MTK_HUSB311_TYPEC_REG_VENDOR_ALERT, &Vendor)) return 1;
  Vendor &= TC_VENDOR_EVENTS;
  return (Vendor != 0U) &&
         Tc->Io.WriteTcpc(Tc->Io.Context, MTK_HUSB311_TYPEC_REG_VENDOR_ALERT, Vendor);
}

static uint32_t
TcProbeDone(USB_TC *Tc, MTK_HUSB311_TYPEC_STATUS Status)
{
  if (Status == MtkHusb311TypecPending) {
    Tc->State = UsbTcProbing;
    /* Space the remaining fast-probe samples out only while a single Ra
     * is present. The core still owns the sample limit and rollback. With
     * Ra from the first sample this adds at most 20 * (20 - 5) ms of timer
     * delay. The first Rd starts a fresh debounce at the normal cadence. */
    if ((Tc->Husb.State == MtkHusb311TypecStatePreparing) &&
        Tc->Husb.ProbeWaitingForAttach &&
        (Tc->Husb.ProbePartner == MTK_HUSB311_TYPEC_PARTNER_CABLE)) {
      if (!Tc->RaWaited) {
        Tc->RaWaited = 1U;
        Tc->RaWaits++;
      }
      return USB_TC_RA_POLL_MS;
    }
    return TC_STEP_MS;
  }
  if ((Status == MtkHusb311TypecQuarantined) ||
      (Tc->Husb.State != MtkHusb311TypecStateIdle)) {
    TcNoteHusb(Tc, UsbTcAtProbe, Status);
    return TcFault(Tc);
  }
  Tc->State = UsbTcIdle;
  if (Status == MtkHusb311TypecTimeout) {
    if (Tc->RaWaited) Tc->RaTimeouts++;
    /* No stable Rd: a sink that could not be powered is gone. */
    Tc->SourceFailed = 0U;
    Tc->BackoffMs = 0U;
  } else {
    TcNoteHusb(Tc, UsbTcAtProbe, Status);
    /* Refused by the guards, the TCPC/power control, fault or alert checks:
     * a power-up clears what it can before the next probe. */
    if ((Status == MtkHusb311TypecNotReady) &&
        (Tc->Husb.ProbeAbort.Step >= 4U) && (Tc->Husb.ProbeAbort.Step <= 6U)) {
      Tc->NeedPowerUp = 1U;
    }
  }
  /* The partner overloaded VCONN during the probe: back off like a boost
   * overload instead of applying VCONN every probe period. */
  if (Tc->Husb.VconnFaults != Tc->VconnFaultsSeen) {
    Tc->VconnFaultsSeen = Tc->Husb.VconnFaults;
    Tc->SourceFailed = 1U;
    return TcBackoff(Tc);
  }
  return USB_TC_IDLE_PROBE_MS;
}

static uint32_t
TcEnterReleasing(USB_TC *Tc, uint8_t Phase)
{
  UsbTcStopPd(Tc);
  TcMark(Tc, UsbTcMarkRelease);
  Tc->Phase = Phase;
  Tc->WaitMs = 0U;
  Tc->State = UsbTcReleasing;
  return 0U;
}

static int
TcBoostHeld(const USB_TC *Tc)
{
  if (!Tc->Supply) return MtkSc8989xOtgIsOutputEnabled(&Tc->Otg);
  return Tc->Supply->Sample.State == MtkChargerVbusOn ||
         Tc->Supply->Sample.State == MtkChargerVbusAdopted;
}

static uint32_t
TcInit(USB_TC *Tc)
{
  static const uint8_t HusbId[4] = {0x99U, 0x2EU, 0x11U, 0x03U};
  MTK_SC8989X_OTG_GPIO_STATE Boost;
  MTK_SC8989X_OTG_STATUS Status;
  TC_PORT Port;
  uint8_t Id[4], Reg03;
  uint32_t Pins;
  unsigned Index;

  if ((Tc->Husb.State != MtkHusb311TypecStateIdle) ||
      (Tc->Otg.State != MtkSc8989xOtgStateIdle)) {
    return TcFault(Tc);
  }
  if (TcReadTcpc(Tc, MTK_HUSB311_TYPEC_REG_VENDOR_ID, 4U, Id)) {
    TcNote(Tc, UsbTcAtIdentity, MtkHusb311TypecIoError, 0U);
    return TcBackoff(Tc);
  }
  for (Index = 0U; Index < 4U; ++Index) {
    if (Id[Index] != HusbId[Index]) {
      TcNote(Tc, UsbTcAtIdentity, MtkHusb311TypecNotReady,
             ((uint32_t)Id[1] << 8) | Id[0]);
      return TcBackoff(Tc);
    }
  }
  if (TcReadPins(Tc, &Pins)) {
    TcNote(Tc, UsbTcAtPins, MtkSc8989xOtgIoError, 0U);
    return TcBackoff(Tc);
  }
  /* A source an earlier stage left running belongs to this driver now. */
  TcMark(Tc, UsbTcMarkAdopt);
  Tc->OtgCleaning = 1U;
  Status = Tc->Supply ? MtkSc8989xOtgSuccess : MtkSc8989xOtgAdopt(&Tc->Otg);
  Tc->OtgCleaning = 0U;
  if (Status != MtkSc8989xOtgSuccess) {
    TcNote(Tc, UsbTcAtAdopt, (uint32_t)Status, Pins);
    return TcBackoff(Tc);
  }
  Tc->Token = 0U;
  Tc->Adopted = 0U;
  if (TcReadPort(Tc, &Port) ||
      TcReadCharger(Tc, MTK_SC8989X_OTG_REG_BOOST_CONTROL, &Reg03)) {
    TcNote(Tc, UsbTcAtPort, MtkHusb311TypecIoError, 0U);
    if (TcBoostHeld(Tc)) {
      Tc->Adopted = 1U;
      return TcEnterReleasing(Tc, 0U);
    }
    return TcBackoff(Tc);
  }
  if (TcBoostHeld(Tc)) {
    Tc->Adopted = 1U;
    TcPin(Pins, MTK_SC8989X_OTG_GPIO_OTG_PIN, &Boost);
    if (!Tc->Stopping && ((Reg03 & MTK_SC8989X_OTG_REG03_BOOST_MASK) != 0U) &&
        (Boost.PhysicalValue != 0U) && (Port.Role == TC_SOURCE_ROLE) &&
        TcPortReady(&Port) && TcVbus(&Port) &&
        MtkMusbPlatformHusb311SourceAttached(Port.Cc, Port.Role)) {
      if (Tc->Supply && TcVbusOn(Tc) != MtkSc8989xOtgSuccess) return TcEnterReleasing(Tc, 0U);
      /* Keep powering the sink found at boot until it leaves. */
      TcMark(Tc, UsbTcMarkSourcing);
      Tc->AdoptedCc = Port.Cc;
      Tc->LostMs = 0U;
      Tc->StableMs = 0U;
      Tc->Attaches++;
      Tc->State = UsbTcSourcing;
      return USB_TC_SOURCE_CHECK_MS;
    }
    return TcEnterReleasing(Tc, 0U);
  }
  if (TcNeedsSinkRole(Port.Role) && !TcVbus(&Port)) {
    /* Restore Rd before a charger is expected to enable VBUS. */
    Tc->Adopted = 1U;
    return TcEnterReleasing(Tc, 1U);
  }
  Tc->State = UsbTcIdle;
  return 0U;
}

/* VBUS with a source's Rp on one pin of the sink presentation: stock
 * typec_sink_attach_entry, then the PD sink policy. Without the PD path the
 * sink presentation simply stays, as before. */
static int
TcSourceRp(const USB_TC *Tc, const TC_PORT *Port)
{
  uint8_t Cc1 = (uint8_t)(Port->Cc & 3U), Cc2 = (uint8_t)((Port->Cc >> 2) & 3U);

  return Tc->PdCapable && TcPdSinkReady(Tc) && TcVbus(Port) &&
         ((Port->Role & (uint8_t)~MTK_HUSB311_TYPEC_ROLE_RP_LEVEL_MASK) == TC_SINK_ROLE) &&
         ((Port->Cc & 0xE0U) == 0U) && ((Cc1 != 0U) != (Cc2 != 0U));
}

static void
TcPdStart(USB_TC *Tc, uint8_t PowerRole);

static uint32_t
TcSinkStart(USB_TC *Tc, uint8_t Early)
{
  MTK_HUSB311_TYPEC_STATUS Status;

  (void)TcClearEvents(Tc);
  Status = MtkHusb311TypecAcquireSink(&Tc->Husb, &Tc->Token);
  if (Status != MtkHusb311TypecSuccess) {
    TcNoteHusb(Tc, UsbTcAtSink, Status);
    return (Tc->Husb.State != MtkHusb311TypecStateIdle) ? TcFault(Tc) : TcBackoff(Tc);
  }
  Tc->Sinks++;
  TcMark(Tc, UsbTcMarkSink);
  Tc->EarlySink = Early;
  Tc->State = UsbTcSinking;
  Tc->LostMs = 0U;
  Tc->StableMs = 0U;
  Tc->SinkRp = 0U;
  Tc->SinkMv = Tc->SinkMa = 0U;
  TcPdStart(Tc, USB_PD_ROLE_SINK);
  return 0U;
}

uint32_t
UsbTcTryEarlySink(USB_TC *Tc)
{
  TC_PORT Port;

  if (!Tc || Tc->Stopping || !Tc->Supply || !Tc->PdCapable || !TcPdSinkReady(Tc) ||
      (Tc->State != UsbTcInit && Tc->State != UsbTcIdle) ||
      Tc->Husb.State != MtkHusb311TypecStateIdle || Tc->Otg.State != MtkSc8989xOtgStateIdle) {
    return USB_TC_IDLE_PROBE_MS;
  }

  /* This path does not adopt a firmware source, reset the TCPC, probe
   * with Rp, or change the charger's GPIOs. Require the BAT0 lease's
   * actual boost-off readback and an external source already presenting
   * Rp; AcquireSink then confirms the attachment with its full guards. */
  const MTK_CHARGER_VBUS_RESULT *Sample = &Tc->Supply->Sample;
  if (Sample->Size != sizeof(*Sample) || Sample->Status != 0 ||
      Sample->State != MtkChargerVbusOff || Sample->Gpio86 != 2U ||
      (Sample->ScReg03 & MTK_SC8989X_OTG_REG03_BOOST_MASK) ||
      TcReadPort(Tc, &Port) || !TcPortReady(&Port) ||
      (Port.Vendor & MTK_HUSB311_TYPEC_ALERT_VBUS_80_MASK) ||
      !TcSourceRp(Tc, &Port)) {
    return USB_TC_IDLE_PROBE_MS;
  }

  return TcSinkStart(Tc, 1U);
}

static uint32_t
TcIdle(USB_TC *Tc)
{
  TC_PORT Port;
  uint8_t Reg03;
  uint32_t Pins, Delay;
  int Fresh = 0, External;

  if (Tc->Stopping) return USB_TC_IDLE_PROBE_MS;
  if (TcReadPort(Tc, &Port) ||
      TcReadCharger(Tc, MTK_SC8989X_OTG_REG_BOOST_CONTROL, &Reg03)) {
    TcNote(Tc, UsbTcAtPort, MtkHusb311TypecIoError, 0U);
    return TcBackoff(Tc);
  }
  if (TcReadPins(Tc, &Pins)) {
    TcNote(Tc, UsbTcAtPins, MtkSc8989xOtgIoError, 0U);
    return TcBackoff(Tc);
  }
  /* A charger register reset sets OTG_CONFIG again, and nothing else drives
   * the boost pins. Take over and release such a field before probing. */
  if (((Reg03 & MTK_SC8989X_OTG_REG03_BOOST_MASK) != 0U) ||
      ((Pins & (Tc->Supply ? 0x100U : TC_PIN_LEVELS)) != 0U)) {
    Tc->State = UsbTcInit;
    return 0U;
  }
  /* A TCPC without its front end or VBUS detection cannot see a partner, and
   * one with latched events refuses the probe: start it the stock way first.
   * Charging keeps the sink presentation, which the power-up does not touch. */
  if (!Tc->NeedPowerUp && TcPortReady(&Port) && !TcVbus(&Port) && TcSafe0V(&Port) &&
      TcClearEvents(Tc)) {
    TcNote(Tc, UsbTcAtPort, MtkHusb311TypecIoError, MTK_HUSB311_TYPEC_REG_VENDOR_ALERT);
    return TcBackoff(Tc);
  }
  if (Tc->NeedPowerUp || !TcPortReady(&Port) ||
      (!TcVbus(&Port) && TcSafe0V(&Port) && TcLatched(Tc))) {
    if (TcPowerUp(Tc)) {
      /* A core left busy or quarantined is cleaned up by the fault path. */
      return (Tc->Husb.State != MtkHusb311TypecStateIdle) ? TcFault(Tc) : TcBackoff(Tc);
    }
    if (TcReadPort(Tc, &Port)) {
      TcNote(Tc, UsbTcAtPort, MtkHusb311TypecIoError, 0U);
      return TcBackoff(Tc);
    }
    Fresh = 1;
  }
  /* A charger or a TCPC that is not ready keeps the sink presentation; VBUS
   * without any Rp gets the probe that only finds an audio accessory. */
  if (!TcPortReady(&Port)) return USB_TC_IDLE_PROBE_MS;
  if (TcSourceRp(Tc, &Port)) return TcSinkStart(Tc, 0U);
  External = TcExternalVbusWithoutRp(&Port);
  if (!External && (TcVbus(&Port) || !TcSafe0V(&Port))) return USB_TC_IDLE_PROBE_MS;
  Tc->Probes++;
  Tc->RxRetried = 0U;
  Tc->RaWaited = 0U;
  TcMark(Tc, UsbTcMarkProbe);
  if (External) (void)TcClearEvents(Tc);
  Delay = TcProbeDone(Tc, External ? MtkHusb311TypecBeginAccessoryProbe(&Tc->Husb) :
                                     MtkHusb311TypecBeginSourceProbe(&Tc->Husb));
  /* Refused again by something the power-up could not clear: back off
   * instead of starting the chip every two seconds. */
  if (Fresh && Tc->NeedPowerUp && (Tc->State == UsbTcIdle)) return TcBackoff(Tc);
  return Delay;
}

static uint32_t
TcProbing(USB_TC *Tc)
{
  MTK_HUSB311_TYPEC_STATUS Status;
  MTK_SC8989X_OTG_STATUS Otg;

  if (Tc->Stopping) {
    Tc->Token = 0U;
    Tc->Adopted = 0U;
    return TcEnterReleasing(Tc, 2U);
  }
  /* An event bit latched by the presentation change must not end the probe;
   * a failed clear leaves the core to refuse it. */
  (void)TcClearEvents(Tc);
  Status = MtkHusb311TypecPollSourceProbe(&Tc->Husb, &Tc->Token);
  if (Status != MtkHusb311TypecSuccess) return TcProbeDone(Tc, Status);
  if (Tc->Husb.Partner == MTK_HUSB311_TYPEC_PARTNER_AUDIO) {
    /* Stock typec_audio_acc_attached_entry: Rp stays, no VCONN, no VBUS of
     * ours; VBUS the accessory supplies is reported from the start. The
     * port sample goes with the state published for it. */
    TC_PORT Port;
    int Read = TcReadPort(Tc, &Port);

    if (Read) TcNote(Tc, UsbTcAtPort, MtkHusb311TypecIoError, 0U);
    Tc->Adopted = 0U;
    Tc->LostMs = 0U;
    Tc->AudioDebouncing = 0U;
    Tc->AccessoryVbus = (uint8_t)((!Read && TcVbus(&Port)) ? 1U : 0U);
    Tc->Accessories++;
    Tc->State = UsbTcAccessory;
    TcMark(Tc, UsbTcMarkAccessory);
    return USB_TC_ACCESSORY_POLL_MS;
  }
  if (Tc->Husb.Partner == MTK_HUSB311_TYPEC_PARTNER_DEBUG) {
    /* Stock typec_debug_acc_attached_entry sources VBUS like for a sink. */
    Tc->Accessories++;
    Tc->LostMs = 0U;
  }
  if (Tc->Husb.Partner == MTK_HUSB311_TYPEC_PARTNER_VCONN_SINK) {
    Tc->VconnOns++;
    Tc->VconnLive = 1U;
  }
  TcMark(Tc, UsbTcMarkEnable);
  Otg = TcVbusOn(Tc);
  if (Otg != MtkSc8989xOtgSuccess) {
    TcNote(Tc, UsbTcAtEnable, (uint32_t)Otg,
           ((uint32_t)Tc->Otg.OwnedMask << 8) | Tc->Otg.RestoredMask);
    Tc->Adopted = 0U;
    Tc->SourceFailed = 1U;
    return TcEnterReleasing(Tc, 0U);
  }
  Tc->Adopted = 0U;
  Tc->LostMs = 0U;
  Tc->StableMs = 0U;
  Tc->Attaches++;
  if (Tc->RaWaited) Tc->RaAttaches++;
  Tc->State = UsbTcSourcing;
  TcMark(Tc, UsbTcMarkSourcing);
  TcPdStart(Tc, USB_PD_ROLE_SOURCE);
  return Tc->PdOn ? 0U : USB_TC_SOURCE_CHECK_MS;
}

/* A debug accessory this port attached and powers. */
static int
TcDebugAccessory(const USB_TC *Tc)
{
  return !Tc->Adopted && (Tc->Husb.Partner == MTK_HUSB311_TYPEC_PARTNER_DEBUG);
}

static uint32_t
TcSourcing(USB_TC *Tc)
{
  TC_PORT Port = {0};
  uint8_t Reg03 = 0U;
  int Attached = 0, Powered = 0;
  uint32_t Now = 0U, PdDelay = 0U;

  if (Tc->Stopping) return TcEnterReleasing(Tc, 0U);
  if (Tc->PdOn) {
    /* The engine runs every step; the Type-C checks keep their period. */
    Now = TcNow(Tc);
    PdDelay = UsbPdStep(&Tc->Pd, Now);
    if (Tc->PdRecover) {
      /* Stock error recovery: let go of the port and attach again, after a
       * backoff in case the partner keeps failing. */
      Tc->PdRecoveries++;
      TcNote(Tc, UsbTcAtPd, (Tc->Pd.LastError >> 16) & 0xFFU,
             ((Tc->Pd.LastError >> 24) << 8) | (Tc->Pd.LastError & 0xFFU));
      Tc->SourceFailed = 1U;
      return TcEnterReleasing(Tc, 0U);
    }
    if (Tc->Husb.Sink != 0U) {
      /* PR_Swap: the partner is the source now and the lease a sink's. */
      Tc->State = UsbTcSinking;
      Tc->Sinks++;
      Tc->LostMs = 0U;
      Tc->StableMs = 0U;
      TcMark(Tc, UsbTcMarkSink);
      return PdDelay;
    }
    if ((int32_t)(Now - Tc->CheckAt) < 0) {
      return (Tc->CheckAt - Now) < PdDelay ? (Tc->CheckAt - Now) : PdDelay;
    }
    Tc->CheckAt = Now + USB_TC_SOURCE_CHECK_MS;
  }
  if (!Tc->Adopted) (void)TcClearEvents(Tc);
  if (TcReadPort(Tc, &Port) ||
      TcReadCharger(Tc, MTK_SC8989X_OTG_REG_BOOST_CONTROL, &Reg03)) {
    TcNote(Tc, UsbTcAtPort, MtkHusb311TypecIoError, 0U);
  } else {
    Attached = Tc->Adopted ?
      ((Port.Role == TC_SOURCE_ROLE) && (Port.Cc == Tc->AdoptedCc)) :
      TcSourceValid(Tc);
    Powered = ((Reg03 & MTK_SC8989X_OTG_REG03_BOOST_MASK) != 0U) && TcVbus(&Port);
    /* A PD Hard Reset or a swap takes VBUS away for a bounded while. */
    if (Tc->PdOn && UsbPdHoldsVbus(&Tc->Pd)) Powered = 1;
  }
  if (TcDebugAccessory(Tc)) {
    /* Stock leaves typec_debugaccessory once the CC pins stop both showing
     * Rd for the CC debounce (typec_detach_wait_entry, default case). */
    if (!Attached) {
      if (Tc->LostMs < USB_TC_ACCESSORY_DEBOUNCE_MS) {
        Tc->LostMs += USB_TC_ACCESSORY_POLL_MS;
        return USB_TC_ACCESSORY_POLL_MS;
      }
      Tc->SourceFailed = 0U;
      Tc->Detaches++;
      return TcEnterReleasing(Tc, 0U);
    }
    /* Still attached: a lost boost goes through the sink check below. */
  }
  if (Attached && Powered) {
    uint32_t Period = TcDebugAccessory(Tc) ? USB_TC_ACCESSORY_POLL_MS : USB_TC_SOURCE_CHECK_MS;

    if (Tc->PdOn && (PdDelay < Period)) Period = PdDelay;

    Tc->LostMs = 0U;
    if (Tc->StableMs < USB_TC_STABLE_SOURCE_MS) {
      Tc->StableMs += TcDebugAccessory(Tc) ? USB_TC_ACCESSORY_POLL_MS : USB_TC_SOURCE_CHECK_MS;
      if (Tc->StableMs >= USB_TC_STABLE_SOURCE_MS) {
        Tc->SourceFailed = 0U;
        Tc->BackoffMs = 0U;
      }
    }
    return Period;
  }
  Tc->LostMs += USB_TC_SOURCE_CHECK_MS;
  if (Tc->LostMs < USB_TC_DETACH_MS) {
    return (Tc->PdOn && (PdDelay < USB_TC_SOURCE_CHECK_MS)) ? PdDelay : USB_TC_SOURCE_CHECK_MS;
  }
  /* A sink that stays while VBUS is gone tripped the boost: back off. */
  Tc->SourceFailed = (uint8_t)(Attached && !Powered);
  if (Tc->SourceFailed) {
    TcNote(Tc, UsbTcAtBoostLost, 0U, ((uint32_t)Reg03 << 8) | Port.Power);
  }
  Tc->Detaches++;
  return TcEnterReleasing(Tc, 0U);
}

/* A sink stays while the source's Rp and VBUS do, or while PD moves VBUS
 * (a Hard Reset); it detaches once both have been gone for the detach time.
 * The release gives back what the lease took and never opens the role. */
static uint32_t
TcSinking(USB_TC *Tc)
{
  MTK_HUSB311_TYPEC_STATUS Status;
  TC_PORT Port;
  uint32_t Now, PdDelay = USB_TC_SOURCE_CHECK_MS;
  uint8_t Level = 0U;
  int Holds;

  if (Tc->Stopping) return TcEnterReleasing(Tc, Tc->Husb.Sink ? 2U : 0U);
  if (Tc->PdOn) {
    if (Tc->UrsData) {
      Tc->Pd.Caps = TcPdCaps(Tc, Tc->Pd.PowerRole, Tc->Pd.DataRole);
      if (Tc->Pd.SwapResult == UsbPdSwapPending && Tc->Pd.SwapKind == UsbPdPowerRoleSwap &&
          Tc->Pd.State == UsbPdSnkReady && Tc->Io.SourcePowerReady &&
          !Tc->Io.SourcePowerReady(Tc->Io.Context)) {
        Tc->Pd.Caps &= ~USB_PD_CAN_PR_SWAP;
      }
    }
    Now = TcNow(Tc);
    PdDelay = UsbPdStep(&Tc->Pd, Now);
    if (PdDelay > USB_TC_SOURCE_CHECK_MS) PdDelay = USB_TC_SOURCE_CHECK_MS;
    if (Tc->PdRecover) {
      Tc->PdRecoveries++;
      TcNote(Tc, UsbTcAtPd, (Tc->Pd.LastError >> 16) & 0xFFU,
             ((Tc->Pd.LastError >> 24) << 8) | (Tc->Pd.LastError & 0xFFU));
      Tc->SourceFailed = 1U;
      if (!Tc->Husb.Sink) return TcEnterReleasing(Tc, 0U);
      UsbTcStopPd(Tc);
      (void)TcVconnOff(Tc, 1);
      Status = MtkHusb311TypecOpenSink(&Tc->Husb, Tc->Token);
      if (Status != MtkHusb311TypecSuccess) {
        TcNoteHusb(Tc, UsbTcAtSink, Status);
        return TcEnterReleasing(Tc, 2U);
      }
      Tc->CheckAt = TcNow(Tc) + 25U; /* tErrorRecovery */
      (void)TcEnterReleasing(Tc, 3U);
      return 25U;
    }
    if (!Tc->Husb.Sink && Tc->Supply->Sample.State == MtkChargerVbusOn) {
      Tc->State = UsbTcSourcing;
      Tc->StableMs = 0U;
      Tc->LostMs = 0U;
      Tc->Attaches++;
      TcMark(Tc, UsbTcMarkSourcing);
      return PdDelay;
    }
    if (!Tc->Husb.Sink) return PdDelay; /* still waiting for the new Rd/boost */
    if ((int32_t)(Now - Tc->CheckAt) < 0) {
      return (Tc->CheckAt - Now) < PdDelay ? (Tc->CheckAt - Now) : PdDelay;
    }
    Tc->CheckAt = Now + USB_TC_SOURCE_CHECK_MS;
  }
  Holds = Tc->PdOn && UsbPdHoldsVbus(&Tc->Pd);
  (void)TcClearEvents(Tc);
  Status = MtkHusb311TypecValidateSink(&Tc->Husb, Tc->Token, &Level);
  if (Status != MtkHusb311TypecSuccess) {
    TcNoteHusb(Tc, UsbTcAtSink, Status);
    Tc->SourceFailed = 1U;
    return TcEnterReleasing(Tc, 2U);
  }
  Tc->SinkRp = Level;
  if (TcReadPort(Tc, &Port)) {
    TcNote(Tc, UsbTcAtPort, MtkHusb311TypecIoError, 0U);
    return PdDelay;
  }
  if (Holds || (TcVbus(&Port) && (Level != 0U))) {
    Tc->LostMs = 0U;
    /* Source readiness can arrive after the initial PD contract. Reopen the
     * normal policy at a stable sink check without dropping that contract. */
    if (Tc->EarlySink && !Holds && Tc->Io.SourcePowerReady &&
        Tc->Io.SourcePowerReady(Tc->Io.Context)) {
      Tc->EarlySink = 0U;
      if (Tc->PdOn) {
        Tc->Pd.Caps = TcPdCaps(Tc, Tc->Pd.PowerRole, Tc->Pd.DataRole);
      }
    }
    if (Tc->StableMs < USB_TC_STABLE_SOURCE_MS) {
      Tc->StableMs += USB_TC_SOURCE_CHECK_MS;
      if (Tc->StableMs >= USB_TC_STABLE_SOURCE_MS) {
        Tc->SourceFailed = 0U;
        Tc->BackoffMs = 0U;
      }
    }
    return PdDelay;
  }
  Tc->LostMs += USB_TC_SOURCE_CHECK_MS;
  if (Tc->LostMs < USB_TC_DETACH_MS) return PdDelay;
  Tc->SourceFailed = 0U;
  Tc->Detaches++;
  return TcEnterReleasing(Tc, 2U);
}

/* An audio accessory stays while both CC pins show Ra (stock
 * typec_is_cc_attach); one that leaves is released after the CC debounce
 * (typec_detach_wait_entry). VBUS the accessory itself supplies is only
 * recorded here. */
static uint32_t
TcAccessoryStep(USB_TC *Tc)
{
  TC_PORT Port;
  int Attached = 0;

  /* Nothing of ours to switch off or discharge: straight to the cleanup,
   * which VBUS the accessory supplies does not hold up. */
  if (Tc->Stopping) return TcEnterReleasing(Tc, 2U);
  (void)TcClearEvents(Tc);
  if (TcReadPort(Tc, &Port)) {
    TcNote(Tc, UsbTcAtPort, MtkHusb311TypecIoError, 0U);
  } else {
    Attached = TcSourceValid(Tc);
    Tc->AccessoryVbus = (uint8_t)(TcVbus(&Port) ? 1U : 0U);
  }
  if (Attached) {
    Tc->LostMs = 0U;
    Tc->AudioDebouncing = 0U;
    return USB_TC_ACCESSORY_POLL_MS;
  }
  /* A worker invocation is not proof that a full poll period elapsed.
   * Unsigned subtraction handles wrap; restart on a backward clock. */
  if (Tc->Io.NowMs) {
    uint32_t Now = TcNow(Tc);
    if (!Tc->AudioDebouncing || (int32_t)(Now - Tc->AudioLostAt) < 0) {
      Tc->AudioDebouncing = 1U;
      Tc->AudioLostAt = Now;
    }
    Tc->LostMs = Now - Tc->AudioLostAt;
    if (Tc->LostMs < USB_TC_ACCESSORY_DEBOUNCE_MS) {
      uint32_t Left = USB_TC_ACCESSORY_DEBOUNCE_MS - Tc->LostMs;
      return Left < USB_TC_ACCESSORY_POLL_MS ? Left : USB_TC_ACCESSORY_POLL_MS;
    }
  } else if (Tc->LostMs < USB_TC_ACCESSORY_DEBOUNCE_MS) {
    /* Legacy transport without a clock: use the requested poll periods. */
    Tc->LostMs += USB_TC_ACCESSORY_POLL_MS;
    return USB_TC_ACCESSORY_POLL_MS;
  }
  Tc->AudioDebouncing = 0U;
  Tc->AccessoryVbus = 0U;
  Tc->Detaches++;
  return TcEnterReleasing(Tc, 2U);
}

static int
TcRestoreSink(USB_TC *Tc)
{
  uint8_t Role, Header, Power, Idle;

  if (TcRead8(Tc, TC_REG_POWER_CONTROL, &Power) ||
      TcRead8(Tc, MTK_HUSB311_TYPEC_REG_IDLE_CTRL, &Idle)) {
    return 1;
  }
  /* VCONN that no owned source accounts for goes off first, then auto idle
   * comes back (stock husb311_set_vconn(false)). */
  if ((Power & MTK_HUSB311_TYPEC_POWER_VCONN_MASK) != 0U) {
    if (Tc->Io.WriteTcpc(Tc->Io.Context, TC_REG_POWER_CONTROL,
                         (uint8_t)(Power & (uint8_t)~MTK_HUSB311_TYPEC_POWER_VCONN_MASK))) {
      return 1;
    }
  }
  if ((Idle == MTK_HUSB311_TYPEC_IDLE_VCONN) &&
      Tc->Io.WriteTcpc(Tc->Io.Context, MTK_HUSB311_TYPEC_REG_IDLE_CTRL,
                       MTK_HUSB311_TYPEC_IDLE_RUN)) {
    return 1;
  }
  if (TcRead8(Tc, TC_REG_ROLE, &Role) || TcRead8(Tc, TC_REG_HEADER, &Header)) return 1;
  if (TcNeedsSinkRole(Role)) {
    if (Tc->Io.WriteTcpc(Tc->Io.Context, TC_REG_ROLE, TC_SINK_ROLE) ||
        TcRead8(Tc, TC_REG_ROLE, &Role) || (Role != TC_SINK_ROLE)) {
      return 1;
    }
  }
  if ((Header & MTK_HUSB311_TYPEC_HEADER_ROLE_MASK) != 0U) {
    return Tc->Io.WriteTcpc(Tc->Io.Context, TC_REG_HEADER,
      (uint8_t)(Header & (uint8_t)~MTK_HUSB311_TYPEC_HEADER_ROLE_MASK));
  }
  return 0;
}

/* A charger register reset can set OTG_CONFIG again behind the OTG core, and
 * the HUSB311 cleanup waits for the boost bit to clear. Take such a field
 * over so the release turns it off. Returns nonzero when one was found. */
static int
TcRetakeBoost(USB_TC *Tc)
{
  MTK_SC8989X_OTG_STATUS Status;

  if (Tc->Otg.State != MtkSc8989xOtgStateIdle) return 0;
  Tc->OtgCleaning = 1U;
  Status = Tc->Supply ? MtkSc8989xOtgSuccess : MtkSc8989xOtgAdopt(&Tc->Otg);
  Tc->OtgCleaning = 0U;
  return (Status == MtkSc8989xOtgSuccess) && TcBoostHeld(Tc);
}

static uint32_t
TcReleased(USB_TC *Tc)
{
  Tc->EarlySink = 0U;
  /* The release turned off whatever VCONN TcVconnOff could not. */
  if (Tc->VconnLive) {
    Tc->VconnLive = 0U;
    Tc->VconnOffs++;
  }
  Tc->Adopted = 0U;
  Tc->Token = 0U;
  Tc->Phase = 0U;
  Tc->State = UsbTcIdle;
  return Tc->SourceFailed ? TcBackoff(Tc) : USB_TC_HOLDOFF_MS;
}

/* Boost off first, then wait for VBUS to discharge, then give the CC pins
 * back to the sink presentation. Every failure leaves a retry path. */
static uint32_t
TcReleasing(USB_TC *Tc)
{
  MTK_SC8989X_OTG_STATUS Otg = MtkSc8989xOtgSuccess;
  MTK_HUSB311_TYPEC_STATUS Status;
  TC_PORT Port;

  if (Tc->Phase == 3U) {
    int32_t Remaining = (int32_t)(Tc->CheckAt - TcNow(Tc));
    if (Remaining > 0) return (uint32_t)Remaining;
    Tc->Phase = 2U;
  }
  if (Tc->Phase == 0U) {
    Otg = TcVbusOff(Tc);
    if (Otg != MtkSc8989xOtgSuccess) {
      TcNote(Tc, UsbTcAtDisable, (uint32_t)Otg,
             ((uint32_t)Tc->Otg.OwnedMask << 8) | Tc->Otg.RestoredMask);
      return TcFault(Tc);
    }
    (void)TcVconnOff(Tc, 0);
    Tc->Phase = 1U;
    Tc->WaitMs = 0U;
  }
  if (Tc->Phase == 1U) {
    if (TcReadPort(Tc, &Port)) {
      TcNote(Tc, UsbTcAtPort, MtkHusb311TypecIoError, 0U);
      return USB_TC_DISCHARGE_POLL_MS;
    }
    /* Without an inherited Rp no sink saw this VBUS; an inherited Rp whose
     * VBUS never discharges is an external supply that needs Rd back. */
    if (!TcSafe0V(&Port) && (!Tc->Adopted || (Port.Role == TC_SOURCE_ROLE))) {
      Tc->WaitMs += USB_TC_DISCHARGE_POLL_MS;
      if (!Tc->Adopted || (Tc->WaitMs < USB_TC_ADOPTED_DISCHARGE_MS)) {
        return USB_TC_DISCHARGE_POLL_MS;
      }
    }
    Tc->Phase = 2U;
  }
  if (Tc->Adopted) {
    if (TcRestoreSink(Tc)) {
      TcNote(Tc, UsbTcAtRestore, MtkHusb311TypecIoError, 0U);
      return TcBackoff(Tc);
    }
    return TcReleased(Tc);
  }
  if (Tc->Husb.State == MtkHusb311TypecStateIdle) return TcReleased(Tc);
  (void)TcVconnOff(Tc, 0);
  (void)TcClearEvents(Tc);
  Status = MtkHusb311TypecStepCleanup(&Tc->Husb, Tc->Token);
  if (Status == MtkHusb311TypecPending) return TC_STEP_MS;
  if (Tc->Husb.State == MtkHusb311TypecStateIdle) {
    if (Status != MtkHusb311TypecSuccess) TcNoteHusb(Tc, UsbTcAtCleanup, Status);
    return TcReleased(Tc);
  }
  TcNoteHusb(Tc, UsbTcAtCleanup, Status);
  if (Tc->Husb.State == MtkHusb311TypecStateQuarantined) return TcFault(Tc);
  if (TcRetakeBoost(Tc)) return TcEnterReleasing(Tc, 0U);
  /* Still owned: the guards wait for VBUS to reach safe0V. */
  return 100U;
}

static uint32_t
TcFaulted(USB_TC *Tc)
{
  if (Tc->Supply ? Tc->Supply->Sample.State != MtkChargerVbusOff :
      (MtkSc8989xOtgIsQuarantined(&Tc->Otg) || TcBoostHeld(Tc))) {
    TcEnterReleasing(Tc, 0U);
    return TcReleasing(Tc);
  }
  if (Tc->Husb.State != MtkHusb311TypecStateIdle) {
    Tc->Adopted = 0U;
    TcEnterReleasing(Tc, TcRetakeBoost(Tc) ? 0U : 2U);
    return TcReleasing(Tc);
  }
  Tc->State = UsbTcInit;
  return 0U;
}

int
UsbTcInitialize(USB_TC *Tc, const USB_TC_IO *Io)
{
  MTK_HUSB311_TYPEC_IO Husb;
  MTK_SC8989X_OTG_IO Otg;
  unsigned char *Bytes = (unsigned char *)Tc;
  uint32_t Index;

  if ((Tc == 0) || (Io == 0) || (Io->ReadTcpc == 0) || (Io->WriteTcpc == 0) ||
      (Io->ReadCharger == 0) || (Io->WriteCharger == 0) || (Io->ReadPins == 0) ||
      (Io->WritePin == 0) || (Io->DelayMs == 0)) {
    return -1;
  }
  for (Index = 0U; Index < (uint32_t)sizeof(*Tc); ++Index) Bytes[Index] = 0U;
  Tc->Io = *Io;
  Husb.Context = Tc;
  Husb.ReadRegisters = TcHusbRead;
  Husb.UpdateRegister = TcHusbUpdate;
  Husb.DelayMs = TcHusbDelay;
  Husb.ReadGuards = TcHusbGuards;
  Tc->PdCapable = (uint8_t)((Io->WriteTcpcBlock != 0) && (Io->NowMs != 0));
  {
    USB_PD_IO Pd = {Tc, TcPdRead, TcPdWrite, TcPdSetRx, TcPdSetRoles, TcPdSourceVbus,
                    TcPdVconn, TcPdPresent, TcPdVbus, TcPdSetSinkTx, TcPdSinkTxOk,
                    TcPdSinkInput, TcPdErrorRecovery};

    UsbPdInitialize(&Tc->Pd, &Pd);
  }
  Otg.Context = Tc;
  Otg.ReadFreshEvidence = TcOtgEvidence;
  Otg.UpdateScRegisterBits = TcOtgUpdate;
  Otg.WriteGpio = TcOtgWriteGpio;
  if ((MtkHusb311TypecInitialize(&Tc->Husb, &Husb) != MtkHusb311TypecSuccess) ||
      (MtkHusb311TypecSetOptions(&Tc->Husb, (MTK_HUSB311_U8)(TC_HUSB_OPTIONS |
         (Tc->PdCapable ? MTK_HUSB311_TYPEC_OPTION_PD : 0U))) != MtkHusb311TypecSuccess) ||
      (MtkSc8989xOtgInitialize(&Tc->Otg, &Otg) != MtkSc8989xOtgSuccess)) {
    return -1;
  }
  Tc->State = UsbTcStopped;
  return 0;
}

void
UsbTcStart(USB_TC *Tc)
{
  Tc->Stopping = 0U;
  /* Whatever owned the TCPC while this instance was stopped may have left
   * it without VBUS detection or with events latched: start it before the
   * next probe. */
  Tc->NeedPowerUp = 1U;
  if (Tc->State == UsbTcStopped) {
    Tc->LastMark = UsbTcMarkNone;
    TcMark(Tc, UsbTcMarkStart);
    Tc->State = UsbTcInit;
  }
}

uint32_t
UsbTcStep(USB_TC *Tc)
{
  switch (Tc->State) {
    case UsbTcInit: return TcInit(Tc);
    case UsbTcIdle: return TcIdle(Tc);
    case UsbTcProbing: return TcProbing(Tc);
    case UsbTcSourcing: return TcSourcing(Tc);
    case UsbTcReleasing: return TcReleasing(Tc);
    case UsbTcFaulted: return TcFaulted(Tc);
    case UsbTcAccessory: return TcAccessoryStep(Tc);
    case UsbTcSinking: return TcSinking(Tc);
    default: return USB_TC_IDLE_PROBE_MS;
  }
}

static int
TcQuiet(const USB_TC *Tc)
{
  return ((Tc->State == UsbTcStopped) || (Tc->State == UsbTcInit) ||
          (Tc->State == UsbTcIdle)) &&
         (Tc->Husb.State == MtkHusb311TypecStateIdle) &&
         (Tc->Otg.State == MtkSc8989xOtgStateIdle);
}

int
UsbTcStop(USB_TC *Tc, uint32_t BudgetMs)
{
  uint32_t Spent = 0U, Delay;

  Tc->Stopping = 1U;
  TcMark(Tc, UsbTcMarkStop);
  while (!TcQuiet(Tc)) {
    if (Spent >= BudgetMs) return -1;
    Delay = UsbTcStep(Tc);
    if (TcQuiet(Tc)) break;
    if (Delay == 0U) Delay = 1U;
    if (Delay > 50U) Delay = 50U;
    if (Tc->Io.DelayMs(Tc->Io.Context, Delay)) return -1;
    Spent += Delay;
  }
  Tc->State = UsbTcStopped;
  Tc->Stopping = 0U;
  /* Nothing is sourced or held any more. */
  TcMark(Tc, UsbTcMarkStop);
  return 0;
}
