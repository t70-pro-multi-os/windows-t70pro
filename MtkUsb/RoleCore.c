/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "RoleCore.h"

/* T70 MT6789 MUSB widths, shared with MtkMusbPlatformCore. The inherited
 * HSDMA channel stop is a halfword zero at 0x204+16*n. QMU STOP, masking
 * and W1C belong to the stock-derived platform helper. */
enum {
  RegPower = 0x001, RegIntrTxEnable = 0x006, RegIntrRxEnable = 0x008,
  RegIntrUsb = 0x00a, RegIntrUsbEnable = 0x00b, RegCsr0 = 0x012,
  RegDevctl = 0x060, RegL1Mask = 0x0a4, RegDmaControl = 0x204,
  RegQmuRxCsr = 0x810, RegQmuTxCsr = 0xa00, RegQmuEnables = 0xb00,
  EngineStride = 0x10, EngineChannels = 8,
  PowerTransient = 0x0e, PowerSoftConnect = 0x40,
  DevctlSession = 0x01, DevctlHostRequest = 0x02, DevctlHostMode = 0x04,
  DevctlVbusValid = 0x18, DevctlBDevice = 0x80, Csr0DataEnd = 0x0008,
  DmaEnabled = 0x0001, QmuActive = 0x8000, QmuEnableBits = 0x00ff00ff,
  /* Stock usb20_host.c set_usb_phy_mode masks at U2PHYDTM1. */
  PhySessionBits = 0x3f3f, PhyNeutral = 0x3f11,
  PhyHost = 0x3f2d, PhyDevice = 0x3f2f,
  PhyDtm0Force = 0x00be3cf4, PhyUartEnable = 1U << 16,
  PhyVbusComparator = 1U << 20, PhyBc11Enable = 1U << 23,
  /* Stock T70 inherited disconnect waits 1 ms between bus operations.
   * The bounded role readback below is a software watchdog. */
  SettleUs = 1000, RoleSamples = 5
};

enum {
  BaseProof = MtkMusbRoleExclusive | MtkMusbRoleClocksLive | MtkMusbRoleOldStackDrained,
  DeviceProof = MtkMusbRoleUfp | MtkMusbRoleExternalVbus | MtkMusbRoleBoostOff |
                MtkMusbRoleDataLinesReleased
};

typedef struct {
  uint8_t Power;
  uint8_t Devctl;
} BUS_SAMPLE;

typedef struct {
  uint8_t Dma;
  uint8_t Qmu;
} ENGINE_SAMPLE;

MTK_MUSB_PLATFORM_STATUS
MtkMusbRoleInitialize(MTK_MUSB_ROLE_CORE *Core, const MTK_MUSB_ROLE_IO *Io)
{
  if (!Core || !Io || !Io->Phy || !Io->Sample || !Io->DelayUs ||
      !Io->Controller.Read8 || !Io->Controller.Read16 || !Io->Controller.Read32 ||
      !Io->Controller.Write8 || !Io->Controller.Write16 || !Io->Controller.Write32 ||
      !Io->Controller.TryLock || !Io->Controller.Unlock)
    return MtkMusbPlatformInvalid;
  if (Io->ControllerBase != MTK_MUSB_PLATFORM_CONTROLLER_BASE ||
      Io->Controller.ControllerLength != MTK_MUSB_PLATFORM_CONTROLLER_BYTES)
    return MtkMusbPlatformUnsupported;
  *Core = (MTK_MUSB_ROLE_CORE){ .Io = *Io };
  return MtkMusbPlatformSuccess;
}

MTK_MUSB_PLATFORM_STATUS
MtkMusbRoleVerifyRoute(const MTK_MUSB_ROLE_EVIDENCE *Evidence, MTK_MUSB_ROLE_ROUTE Route)
{
  static const uint32_t Pins[] = {
    MTK_USB_HUB_GPIO_ID_PIN, MTK_USB_HUB_GPIO_MUX_PIN,
    MTK_USB_HUB_GPIO_USB5V_PIN, MTK_USB_HUB_GPIO_RESET_PIN
  };
  uint32_t Pogo = (Route == MtkMusbRolePogoHub);
  if (!Evidence || (Route != MtkMusbRoleDirectTypec && Route != MtkMusbRolePogoHub))
    return MtkMusbPlatformInvalid;
  for (unsigned Index = 0; Index < MtkUsbHubGpioCount; ++Index) {
    const MTK_MUSB_PLATFORM_GPIO_SAMPLE *Gpio = &Evidence->Gpio[Index];
    uint32_t Id = (Index == MtkUsbHubGpioId);
    if (Gpio->Number != Pins[Index] || Gpio->Mode != 0U ||
        Gpio->Direction != !Id || Gpio->PhysicalInput != (Id ? !Pogo : Pogo))
      return MtkMusbPlatformNotReady;
  }
  return MtkMusbPlatformSuccess;
}

static MTK_MUSB_PLATFORM_STATUS
Sample(MTK_MUSB_ROLE_CORE *Core, uint64_t Token, MTK_MUSB_ROLE Target,
       MTK_MUSB_ROLE_ROUTE Route, uint32_t *Flags)
{
  MTK_MUSB_ROLE_EVIDENCE Evidence = {0};
  uint32_t Required = BaseProof;
  if (Target == MtkMusbRoleDevice) Required |= DeviceProof;
  if (Target == MtkMusbRoleHost) Required |= MtkMusbRoleHostAuthorized;
  if (!Core->Io.Sample(Core->Io.Context, Token, &Evidence) ||
      (Evidence.Flags & Required) != Required)
    return MtkMusbPlatformNotReady;
  if (Flags) *Flags = Evidence.Flags;
  return Target == MtkMusbRoleNeutral ? MtkMusbPlatformSuccess :
         MtkMusbRoleVerifyRoute(&Evidence, Route);
}

static int
ReadBus(const MTK_MUSB_PLATFORM_IO *Io, BUS_SAMPLE *Bus)
{
  return Io->Read8(Io->Context, RegPower, &Bus->Power) && Bus->Power != UINT8_MAX &&
         Io->Read8(Io->Context, RegDevctl, &Bus->Devctl) && Bus->Devctl != UINT8_MAX;
}

static MTK_MUSB_PLATFORM_STATUS
BusOff(const MTK_MUSB_PLATFORM_IO *Io, BUS_SAMPLE *Bus)
{
  if (!ReadBus(Io, Bus)) return MtkMusbPlatformIoError;
  if ((Bus->Power & (PowerTransient | PowerSoftConnect)) ||
      (Bus->Devctl & (DevctlSession | DevctlHostRequest))) return MtkMusbPlatformConflict;
  return MtkMusbPlatformSuccess;
}

static MTK_MUSB_PLATFORM_STATUS
ReadEngines(const MTK_MUSB_PLATFORM_IO *Io, ENGINE_SAMPLE *Engines)
{
  uint32_t Queues;
  uint16_t Control;
  *Engines = (ENGINE_SAMPLE){0};
  if (!Io->Read32(Io->Context, RegQmuEnables, &Queues) || Queues == UINT32_MAX)
    return MtkMusbPlatformIoError;
  Engines->Qmu = (Queues & QmuEnableBits) != 0U;
  for (unsigned Channel = 0; Channel < EngineChannels; ++Channel) {
    uint32_t Offset = Channel * EngineStride;
    if (!Io->Read16(Io->Context, RegDmaControl + Offset, &Control) || Control == UINT16_MAX)
      return MtkMusbPlatformIoError;
    if (Control & DmaEnabled) Engines->Dma |= (uint8_t)(1U << Channel);
    if (!Io->Read16(Io->Context, RegQmuRxCsr + Offset, &Control) || Control == UINT16_MAX)
      return MtkMusbPlatformIoError;
    Engines->Qmu |= (Control & QmuActive) != 0U;
    if (!Io->Read16(Io->Context, RegQmuTxCsr + Offset, &Control) || Control == UINT16_MAX)
      return MtkMusbPlatformIoError;
    Engines->Qmu |= (Control & QmuActive) != 0U;
  }
  return MtkMusbPlatformSuccess;
}

static MTK_MUSB_PLATFORM_STATUS
StopBus(MTK_MUSB_ROLE_CORE *Core)
{
  const MTK_MUSB_PLATFORM_IO *Io = &Core->Io.Controller;
  BUS_SAMPLE Bus;
  if (!ReadBus(Io, &Bus)) return MtkMusbPlatformIoError;
  if (Bus.Power & PowerTransient) return MtkMusbPlatformNotReady;
  if (Bus.Power & PowerSoftConnect) {
    if (!Io->Write8(Io->Context, RegPower, (uint8_t)(Bus.Power & ~PowerSoftConnect)) ||
        !ReadBus(Io, &Bus)) return MtkMusbPlatformIoError;
    if (Bus.Power & PowerSoftConnect) return MtkMusbPlatformConflict;
    if (!Core->Io.DelayUs(Core->Io.Context, SettleUs) || !ReadBus(Io, &Bus))
      return MtkMusbPlatformIoError;
    if (Bus.Power & (PowerTransient | PowerSoftConnect)) return MtkMusbPlatformConflict;
  }
  if (Bus.Devctl & (DevctlSession | DevctlHostRequest)) {
    if (!Io->Write8(Io->Context, RegDevctl, (uint8_t)(Bus.Devctl & ~(DevctlSession | DevctlHostRequest))) ||
        !Core->Io.DelayUs(Core->Io.Context, SettleUs)) return MtkMusbPlatformIoError;
  }
  return BusOff(Io, &Bus);
}

static MTK_MUSB_PLATFORM_STATUS
InterruptsOff(const MTK_MUSB_PLATFORM_IO *Io)
{
  uint32_t L1;
  uint16_t Tx, Rx;
  uint8_t Usb;
  if (!Io->Read32(Io->Context, RegL1Mask, &L1) ||
      !Io->Read8(Io->Context, RegIntrUsbEnable, &Usb) ||
      !Io->Read16(Io->Context, RegIntrTxEnable, &Tx) ||
      !Io->Read16(Io->Context, RegIntrRxEnable, &Rx)) return MtkMusbPlatformIoError;
  return (L1 || Usb || Tx || Rx) ? MtkMusbPlatformConflict : MtkMusbPlatformSuccess;
}

static MTK_MUSB_PLATFORM_STATUS
GateInterrupts(const MTK_MUSB_PLATFORM_IO *Io)
{
  uint32_t L1;
  BUS_SAMPLE Bus;
  MTK_MUSB_PLATFORM_STATUS Status = BusOff(Io, &Bus);
  if (Status != MtkMusbPlatformSuccess) return Status;
  if (!Io->Write32(Io->Context, RegL1Mask, 0) ||
      !Io->Read32(Io->Context, RegL1Mask, &L1)) return MtkMusbPlatformIoError;
  if (L1) return MtkMusbPlatformConflict;
  if (!Io->Write8(Io->Context, RegIntrUsbEnable, 0) ||
      !Io->Write16(Io->Context, RegIntrTxEnable, 0) ||
      !Io->Write16(Io->Context, RegIntrRxEnable, 0)) return MtkMusbPlatformIoError;
  return InterruptsOff(Io);
}

static MTK_MUSB_PLATFORM_STATUS
StopBootEngines(MTK_MUSB_ROLE_CORE *Core, uint32_t Flags)
{
  const MTK_MUSB_PLATFORM_IO *Io = &Core->Io.Controller;
  ENGINE_SAMPLE Engines;
  BUS_SAMPLE Bus;
  MTK_MUSB_PLATFORM_STATUS Status = ReadEngines(Io, &Engines);
  if (Status != MtkMusbPlatformSuccess || !(Engines.Dma || Engines.Qmu)) return Status;
  if (!(Flags & MtkMusbRoleBootDevice)) return MtkMusbPlatformBusy;
  Status = BusOff(Io, &Bus);
  if (Status != MtkMusbPlatformSuccess) return Status;
  if (Bus.Devctl & DevctlHostMode) return MtkMusbPlatformConflict;
  Status = InterruptsOff(Io);
  if (Status != MtkMusbPlatformSuccess) return Status;

  if (Engines.Qmu) {
    /* A stuck queue stays isolated. Recovery's broad SWRST and DMA
     * reconfiguration are unnecessary for a role change. */
    Status = MtkMusbPlatformQuiesceQmu(Io);
    if (Status != MtkMusbPlatformSuccess) return Status;
  }
  for (unsigned Channel = 0; Channel < EngineChannels; ++Channel) {
    uint32_t Offset = RegDmaControl + Channel * EngineStride;
    uint16_t Control;
    if (!Io->Read16(Io->Context, Offset, &Control) || Control == UINT16_MAX)
      return MtkMusbPlatformIoError;
    if (!(Control & DmaEnabled)) continue;
    if (!Io->Write16(Io->Context, Offset, 0) ||
        !Io->Read16(Io->Context, Offset, &Control) || Control == UINT16_MAX)
      return MtkMusbPlatformIoError;
    if (Control & DmaEnabled) return MtkMusbPlatformConflict;
  }
  Status = ReadEngines(Io, &Engines);
  if (Status != MtkMusbPlatformSuccess) return Status;
  return (Engines.Dma || Engines.Qmu) ? MtkMusbPlatformConflict : InterruptsOff(Io);
}

static MTK_MUSB_PLATFORM_STATUS
AckCommon(const MTK_MUSB_PLATFORM_IO *Io)
{
  uint8_t Pending;
  /* Generic_interrupt in stock musb_hdrc writes the observed byte to W1C.
   * The old software stack is gone, and each new stack owns its own events. */
  if (!Io->Read8(Io->Context, RegIntrUsb, &Pending) || Pending == UINT8_MAX ||
      (Pending && !Io->Write8(Io->Context, RegIntrUsb, Pending))) return MtkMusbPlatformIoError;
  return MtkMusbPlatformSuccess;
}

static MTK_MUSB_PLATFORM_STATUS
RetireOldRole(MTK_MUSB_ROLE_CORE *Core, int WasDevice)
{
  const MTK_MUSB_PLATFORM_IO *Io = &Core->Io.Controller;
  MTK_MUSB_PLATFORM_STATUS Status;
  BUS_SAMPLE Bus;

  if (WasDevice) {
    Status = MtkMusbPlatformRetireDeviceForDisconnect(Io, &Core->Idle);
    if (Status != MtkMusbPlatformSuccess) return Status;
  }
  Status = MtkMusbPlatformAcknowledgeIdleInterruptsWithDiagnostic(Io, &Core->Idle);
  if (WasDevice && Status == MtkMusbPlatformQuiescenceFailed &&
      Core->Idle.Offset == RegCsr0 && Core->Idle.Endpoint == 0U &&
      (Core->Idle.Value & Csr0DataEnd)) {
    /* The guarded host handoff handles a disconnected peripheral DATAEND
     * with one reset, after confirming no packet or engine remains active. */
    Status = MtkMusbPlatformRequestDisconnectedDeviceReset(Io, &Core->Idle);
    if (Status != MtkMusbPlatformSuccess) return Status;
    if (!Core->Io.DelayUs(Core->Io.Context, SettleUs)) return MtkMusbPlatformIoError;
    Status = MtkMusbPlatformAcknowledgeIdleInterruptsWithDiagnostic(Io, &Core->Idle);
  }
  if (Status != MtkMusbPlatformSuccess) return Status;
  Status = MtkMusbPlatformCheckQuiescent(Io, 1U);
  if (Status != MtkMusbPlatformSuccess) return Status;
  Status = AckCommon(Io);
  return Status == MtkMusbPlatformSuccess ? BusOff(Io, &Bus) : Status;
}

static MTK_MUSB_PLATFORM_STATUS
PhyStatus(MTK_MUSB_ROLE_CORE *Core, MTK_USB_PHY_STATUS Status)
{
  Core->PhyStatus = Status;
  switch (Status) {
  case MtkUsbPhySuccess: return MtkMusbPlatformSuccess;
  case MtkUsbPhyInvalid: return MtkMusbPlatformInvalid;
  case MtkUsbPhyUnsupported: return MtkMusbPlatformUnsupported;
  case MtkUsbPhyNotReady: return MtkMusbPlatformNotReady;
  case MtkUsbPhyBusy: return MtkMusbPlatformBusy;
  case MtkUsbPhyTimeout: return MtkMusbPlatformTimeout;
  default: return MtkMusbPlatformIoError;
  }
}

static MTK_MUSB_PLATFORM_STATUS
SelectPhy(MTK_MUSB_ROLE_CORE *Core, MTK_MUSB_ROLE Target)
{
  MTK_USB_PHY_STATUS Status;
  MTK_USB_PHY_CORE *Phy = Core->Io.Phy;
  MTK_USB_PHY_MUSB_OPERATION Operation;
  if (Target == MtkMusbRoleNeutral) {
    Operation = Core->Session.Owned ? MtkUsbPhyMusbPark : MtkUsbPhyMusbInvalid;
  } else {
    uint32_t Host = (Target == MtkMusbRoleHost);
    Status = MtkUsbPhyCoreSetUsbMode(Phy, Host ? MtkUsbPhyModeHost : MtkUsbPhyModeDevice,
                                   Host ? &Core->Io.HostTuning : NULL);
    if (Status != MtkUsbPhySuccess) return PhyStatus(Core, Status);
    Operation = Host ? MtkUsbPhyMusbHost : MtkUsbPhyMusbDevice;
  }
  return PhyStatus(Core, MtkUsbPhyCoreSetMusbSession(Phy, &Core->Session, Operation));
}

static MTK_MUSB_PLATFORM_STATUS
ReadPhy(MTK_MUSB_ROLE_CORE *Core, uint32_t Offset, uint32_t *Value)
{
  MTK_USB_PHY_STATUS Status = Core->Io.Phy->Io.Read32(Core->Io.Phy->Io.Context, Offset, Value);
  if (Status == MtkUsbPhySuccess && *Value == UINT32_MAX) Status = MtkUsbPhyIoError;
  return PhyStatus(Core, Status);
}

static MTK_MUSB_PLATFORM_STATUS
VerifyPhy(MTK_MUSB_ROLE_CORE *Core, MTK_MUSB_ROLE Target)
{
  uint32_t Dtm1, Dtm0, Acr6;
  uint32_t Expected = Target == MtkMusbRoleNeutral ? PhyNeutral :
                      Target == MtkMusbRoleDevice ? PhyDevice : PhyHost;
  MTK_MUSB_PLATFORM_STATUS Status = ReadPhy(Core, MTK_MUSB_PLATFORM_PHY_DTM1, &Dtm1);
  if (Status != MtkMusbPlatformSuccess) return Status;
  if ((Dtm1 & (PhySessionBits | PhyUartEnable)) != Expected) return MtkMusbPlatformConflict;
  if (Target == MtkMusbRoleNeutral) return Status;
  Status = ReadPhy(Core, MTK_MUSB_PLATFORM_PHY_DTM0, &Dtm0);
  if (Status != MtkMusbPlatformSuccess) return Status;
  Status = ReadPhy(Core, MTK_MUSB_PLATFORM_PHY_ACR6, &Acr6);
  if (Status != MtkMusbPlatformSuccess) return Status;
  if (Target == MtkMusbRoleHost)
    return MtkMusbPlatformHostPhyLinkReady(Acr6, Dtm0, Dtm1) ?
           MtkMusbPlatformSuccess : MtkMusbPlatformConflict;
  return !(Dtm0 & PhyDtm0Force) && (Acr6 & (PhyVbusComparator | PhyBc11Enable)) == PhyVbusComparator ?
         MtkMusbPlatformSuccess : MtkMusbPlatformConflict;
}

static MTK_MUSB_PLATFORM_STATUS
VerifyControllerRole(MTK_MUSB_ROLE_CORE *Core, MTK_MUSB_ROLE Target)
{
  const MTK_MUSB_PLATFORM_IO *Io = &Core->Io.Controller;
  unsigned Stable = 0;
  for (unsigned Poll = 0; Poll < RoleSamples; ++Poll) {
    BUS_SAMPLE Bus;
    MTK_MUSB_PLATFORM_STATUS Status;
    if (!Core->Io.DelayUs(Core->Io.Context, SettleUs)) return MtkMusbPlatformIoError;
    Status = BusOff(Io, &Bus);
    if (Status != MtkMusbPlatformSuccess) return Status;
    if (Target == MtkMusbRoleDevice ?
        (Bus.Devctl & (DevctlBDevice | DevctlVbusValid | DevctlHostMode)) ==
            (DevctlBDevice | DevctlVbusValid) :
        !(Bus.Devctl & DevctlBDevice)) {
      if (++Stable == 2U) return InterruptsOff(Io);
    } else {
      Stable = 0;
    }
  }
  return MtkMusbPlatformTimeout;
}

static MTK_MUSB_PLATFORM_STATUS
Park(MTK_MUSB_ROLE_CORE *Core)
{
  BUS_SAMPLE Bus;
  MTK_MUSB_PLATFORM_STATUS Status = SelectPhy(Core, MtkMusbRoleNeutral);
  if (Status == MtkMusbPlatformSuccess) Status = VerifyPhy(Core, MtkMusbRoleNeutral);
  if (Status == MtkMusbPlatformSuccess) Status = BusOff(&Core->Io.Controller, &Bus);
  if (Status == MtkMusbPlatformSuccess) Status = InterruptsOff(&Core->Io.Controller);
  if (Status == MtkMusbPlatformSuccess) Status = AckCommon(&Core->Io.Controller);
  if (Status == MtkMusbPlatformSuccess) Core->Role = MtkMusbRoleNeutral;
  return Status;
}

MTK_MUSB_PLATFORM_STATUS
MtkMusbRoleTransition(MTK_MUSB_ROLE_CORE *Core, uint64_t Token,
                      MTK_MUSB_ROLE Target, MTK_MUSB_ROLE_ROUTE Route)
{
  MTK_MUSB_PLATFORM_STATUS Status;
  const MTK_MUSB_PLATFORM_IO *Io;
  BUS_SAMPLE Bus;
  ENGINE_SAMPLE Engines;
  uint32_t Flags;
  int WasDevice;

  if (!Core || !Core->Io.Sample || !Core->Io.Phy || !Token ||
      (Target != MtkMusbRoleNeutral && Target != MtkMusbRoleDevice && Target != MtkMusbRoleHost) ||
      (Target == MtkMusbRoleNeutral && Route != MtkMusbRoleNoRoute) ||
      (Target == MtkMusbRoleDevice && Route != MtkMusbRoleDirectTypec) ||
      (Target == MtkMusbRoleHost && Route != MtkMusbRoleDirectTypec && Route != MtkMusbRolePogoHub))
    return MtkMusbPlatformInvalid;
  if (Core->Role == MtkMusbRoleFaulted) return MtkMusbPlatformConflict;
  Core->Stage = MtkMusbRoleStagePreflight;
  if (!MtkUsbPhyCoreIsPowered(Core->Io.Phy)) return MtkMusbPlatformNotReady;
  if (Core->Io.Phy->Io.PhyBase != MTK_MUSB_PLATFORM_PHY_BASE ||
      Core->Io.Phy->Io.PhyLength < MTK_MUSB_PLATFORM_PHY_REG_BYTES ||
      Core->Io.Phy->Io.PhyLength > MTK_MUSB_PLATFORM_PHY_BYTES)
    return MtkMusbPlatformUnsupported;
  if (Target == MtkMusbRoleHost &&
      (Core->Io.HostTuning.SlewControl > 7U || Core->Io.HostTuning.EyeVrt > 7U ||
       Core->Io.HostTuning.EyeTerm > 7U || Core->Io.HostTuning.Rev6 > 3U ||
       Core->Io.HostTuning.DisconnectThreshold > 15U)) return MtkMusbPlatformInvalid;
  Status = Sample(Core, Token, Target, Route, &Flags);
  if (Status != MtkMusbPlatformSuccess) return Status;

  Io = &Core->Io.Controller;
  if (!ReadBus(Io, &Bus)) return MtkMusbPlatformIoError;
  if (Bus.Power & PowerTransient) return MtkMusbPlatformNotReady;
  Status = ReadEngines(Io, &Engines);
  if (Status != MtkMusbPlatformSuccess) return Status;
  if ((Engines.Dma || Engines.Qmu) &&
      (!(Flags & MtkMusbRoleBootDevice) || (Bus.Devctl & DevctlHostMode)))
    return MtkMusbPlatformBusy;
  WasDevice = !(Bus.Devctl & DevctlHostMode) &&
              ((Bus.Devctl & DevctlBDevice) || (Flags & MtkMusbRoleBootDevice) ||
               Core->Role == MtkMusbRoleDevice);

  /* From the first possibly destructive write, failure requires recovery
   * under the same lease. Never replay an inherited session or pull-up. */
  Core->Role = MtkMusbRoleFaulted;
  Core->Stage = MtkMusbRoleStageDisconnect;
  Status = StopBus(Core);
  if (Status != MtkMusbPlatformSuccess) return Status;
  Core->Stage = MtkMusbRoleStageInterrupts;
  Status = GateInterrupts(Io);
  if (Status != MtkMusbPlatformSuccess) return Status;
  Core->Stage = MtkMusbRoleStageEngines;
  Status = StopBootEngines(Core, Flags);
  if (Status != MtkMusbPlatformSuccess) return Status;
  Core->Stage = MtkMusbRoleStageIdle;
  Status = RetireOldRole(Core, WasDevice);
  if (Status != MtkMusbPlatformSuccess) return Status;

  Core->Stage = MtkMusbRoleStageNeutral;
  Status = Park(Core);
  if (Status != MtkMusbPlatformSuccess || Target == MtkMusbRoleNeutral) return Status;
  Status = Sample(Core, Token, Target, Route, NULL);
  if (Status != MtkMusbPlatformSuccess) return Status;

  Core->Role = MtkMusbRoleFaulted;
  Core->Stage = MtkMusbRoleStageSelect;
  if (Target == MtkMusbRoleHost) {
    Status = MtkMusbPlatformConfigureHostFifo(Io);
    if (Status != MtkMusbPlatformSuccess) return Status;
  }
  Status = SelectPhy(Core, Target);
  if (Status != MtkMusbPlatformSuccess) return Status;
  Core->Stage = MtkMusbRoleStageVerify;
  Status = VerifyPhy(Core, Target);
  if (Status == MtkMusbPlatformSuccess) Status = VerifyControllerRole(Core, Target);
  if (Status != MtkMusbPlatformSuccess) return Status;
  Status = Sample(Core, Token, Target, Route, NULL);
  if (Status != MtkMusbPlatformSuccess) {
    if (Sample(Core, Token, MtkMusbRoleNeutral, MtkMusbRoleNoRoute, NULL) == MtkMusbPlatformSuccess) {
      Core->Stage = MtkMusbRoleStageNeutral;
      MTK_MUSB_PLATFORM_STATUS Parked = Park(Core);
      if (Parked != MtkMusbPlatformSuccess) return Parked;
    }
    return Status;
  }
  Status = AckCommon(Io);
  if (Status == MtkMusbPlatformSuccess) Core->Role = Target;
  return Status;
}
