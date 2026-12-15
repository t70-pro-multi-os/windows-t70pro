/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Native register mock: real platform/PHY cores, no physical link or clock. */
#include "RoleCore.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

enum {
  Power = 1, TxStatus = 2, RxStatus = 4, TxEnable = 6, RxEnable = 8,
  UsbStatus = 0xa, UsbEnable = 0xb, Index = 0xe, TxCsr = 0x12, RxCsr = 0x16,
  Devctl = 0x60, TxFifoSize = 0x62, TxFifoAddress = 0x64,
  Reset = 0x74, L1Mask = 0xa4, DmaStatus = 0x200,
  DmaControl = 0x204, QmuRx = 0x810, QmuTx = 0xa00, QmuEnable = 0xb00,
  QmuStatus = 0xc00, PhyDtm1 = 0x36c, Soft = 0x40, Session = 1
};
enum { MacWrite, PhyWrite, Wait };
enum { DeviceProof = MtkMusbRoleUfp | MtkMusbRoleExternalVbus |
                         MtkMusbRoleBoostOff | MtkMusbRoleDataLinesReleased };
#define TOKEN UINT64_C(37)
#define COUNT(A) (sizeof(A) / sizeof((A)[0]))

typedef struct {
  uint32_t Kind, Offset, Width, Value;
} TRACE;

typedef struct {
  uint8_t Mac[0x1000];
  uint16_t Tx[16], Rx[16], FifoAddress[16][2];
  uint8_t FifoSize[16][2];
  uint32_t Phy[0x700 / 4];
  uint64_t TimeNs;
  TRACE Trace[512];
  unsigned Writes, Samples, RevokeDeviceAt;
  int Locked, Pogo, BadMux, IgnoreL1, HideBDevice, StuckQmu, PhyWriteFails;
  uint32_t Flags;
} BUS;

typedef struct {
  BUS Bus;
  MTK_USB_PHY_CORE Phy;
  MTK_MUSB_ROLE_CORE Core;
} FIXTURE;

static unsigned Checks;
#define CHECK(X) do { ++Checks; if (!(X)) { fprintf(stderr, "%s:%d: %s\n", __func__, __LINE__, #X); abort(); } } while (0)

static uint32_t
Load(const BUS *Bus, uint32_t Addr, unsigned Size)
{
  uint32_t Value = 0;
  assert(Addr + Size <= COUNT(Bus->Mac));
  for (unsigned I = 0; I < Size; ++I) Value |= (uint32_t)Bus->Mac[Addr + I] << (8U * I);
  return Value;
}

static void
Put(BUS *Bus, uint32_t Addr, unsigned Size, uint32_t Value)
{
  assert(Addr + Size <= COUNT(Bus->Mac));
  for (unsigned I = 0; I < Size; ++I) Bus->Mac[Addr + I] = (uint8_t)(Value >> (8U * I));
}

static void
Record(BUS *Bus, unsigned Kind, uint32_t Addr, unsigned Size, uint32_t Value)
{
  assert(Bus->Writes < COUNT(Bus->Trace));
  Bus->Trace[Bus->Writes++] = (TRACE){Kind, Addr, Size, Value};
}

static int
MacRead8(void *Context, uint32_t Addr, uint8_t *Value)
{
  BUS *Bus = Context;
  *Value = (uint8_t)Load(Bus, Addr, 1);
  if (Addr == Devctl) {
    /* Like the QEMU fixture, status is produced on read, never written by
     * the driver. The device-side path models DTM1 forced ID/VBUS. */
    uint32_t Dtm1 = Bus->Phy[PhyDtm1 / 4];
    *Value &= 3;
    if ((Dtm1 & 2) && !Bus->HideBDevice) *Value |= 0x80;
    if (Dtm1 & 0x20) *Value |= 0x18;
    if (!(Dtm1 & 2) && (*Value & Session)) *Value |= 4;
  } else if (Addr == TxFifoSize || Addr == TxFifoSize + 1) {
    unsigned Ep = Bus->Mac[Index];
    assert(Bus->Locked && Ep < 16);
    *Value = Bus->FifoSize[Ep][Addr - TxFifoSize];
  }
  return 1;
}

static int
MacRead16(void *Context, uint32_t Addr, uint16_t *Value)
{
  BUS *Bus = Context;
  assert(Addr % 2 == 0);
  if (Addr == TxCsr || Addr == RxCsr) {
    unsigned Ep = Bus->Mac[Index];
    assert(Bus->Locked && Ep < 16);
    *Value = Addr == TxCsr ? Bus->Tx[Ep] : Bus->Rx[Ep];
  } else if (Addr == TxFifoAddress || Addr == TxFifoAddress + 2) {
    unsigned Ep = Bus->Mac[Index];
    assert(Bus->Locked && Ep < 16);
    *Value = Bus->FifoAddress[Ep][(Addr - TxFifoAddress) / 2];
  } else {
    *Value = (uint16_t)Load(Bus, Addr, 2);
  }
  return 1;
}

static int
MacRead32(void *Context, uint32_t Addr, uint32_t *Value)
{
  assert(Addr % 4 == 0);
  *Value = Load(Context, Addr, 4);
  return 1;
}

static int
MacWrite8(void *Context, uint32_t Addr, uint8_t Value)
{
  BUS *Bus = Context;
  Record(Bus, MacWrite, Addr, 1, Value);
  if (Addr == Power) assert(!(Value & Soft));
  if (Addr == Devctl) assert(!(Value & 3));
  if (Addr == UsbStatus || Addr == DmaStatus)
    Value = (uint8_t)(Load(Bus, Addr, 1) & ~Value);
  if (Addr == Index) assert(Bus->Locked);
  if (Addr == TxFifoSize || Addr == TxFifoSize + 1) {
    unsigned Ep = Bus->Mac[Index];
    assert(Bus->Locked && Ep < 16);
    Bus->FifoSize[Ep][Addr - TxFifoSize] = Value;
    return 1;
  }
  Put(Bus, Addr, 1, Value);
  return 1;
}

static int
MacWrite16(void *Context, uint32_t Addr, uint16_t Value)
{
  BUS *Bus = Context;
  assert(Addr % 2 == 0);
  Record(Bus, MacWrite, Addr, 2, Value);
  if (Addr == TxCsr || Addr == RxCsr) {
    unsigned Ep = Bus->Mac[Index];
    uint16_t Wzc = Addr == TxCsr ? 0x00a6 : 0x0045;
    uint16_t *Csr = Addr == TxCsr ? &Bus->Tx[Ep] : &Bus->Rx[Ep];
    assert(Ep < 16 && Bus->Locked);
    *Csr = (uint16_t)((*Csr & Value & Wzc) | (Value & ~Wzc));
    return 1;
  }
  if (Addr == TxFifoAddress || Addr == TxFifoAddress + 2) {
    unsigned Ep = Bus->Mac[Index];
    assert(Bus->Locked && Ep < 16);
    Bus->FifoAddress[Ep][(Addr - TxFifoAddress) / 2] = Value;
    return 1;
  }
  if (Addr == TxStatus || Addr == RxStatus)
    Value = (uint16_t)(Load(Bus, Addr, 2) & ~Value);
  if (Addr == Reset) {
    assert(!(Bus->Mac[Power] & Soft) && !(Bus->Mac[Devctl] & 3) && !Load(Bus, L1Mask, 4));
    assert(Value == 3U && Bus->Tx[0] == 8U);
    Bus->Tx[0] = 0U; /* single guarded reset for a disconnected DATAEND */
  }
  if (Addr >= DmaControl && Addr < DmaControl + 8 * 16 && (Addr - DmaControl) % 16 == 0) {
    assert(!(Bus->Mac[Power] & Soft) && !(Bus->Mac[Devctl] & 3) && !Load(Bus, L1Mask, 4));
    assert(Value == 0U && (Bus->Flags & MtkMusbRoleBootDevice));
  }
  Put(Bus, Addr, 2, Value);
  return 1;
}

static int
QueueControl(uint32_t Addr)
{
  return ((Addr >= QmuRx && Addr < QmuRx + 8 * 16) ||
          (Addr >= QmuTx && Addr < QmuTx + 8 * 16)) && !(Addr % 16);
}

static int
MacWrite32(void *Context, uint32_t Addr, uint32_t Value)
{
  BUS *Bus = Context;
  assert(Addr % 4 == 0);
  Record(Bus, MacWrite, Addr, 4, Value);
  if (Addr == L1Mask) {
    assert(!(Bus->Mac[Power] & Soft) && !(Bus->Mac[Devctl] & 3) && !Value);
    if (Bus->IgnoreL1) return 1;
  }
  if (Addr >= 0x800U) {
    assert(Bus->Flags & MtkMusbRoleBootDevice);
    assert(!Load(Bus, L1Mask, 4) && !(Bus->Mac[Power] & Soft) && !(Bus->Mac[Devctl] & 3));
  }
  if (QueueControl(Addr)) {
    assert(Value == 4 && (Load(Bus, Addr, 2) & 0x8000));
    if (Bus->StuckQmu) return 1;
  }
  if (Addr == QmuStatus) Value = Load(Bus, Addr, 4) & ~Value;
  Put(Bus, Addr, 4, Value);
  return 1;
}

static int
TryLock(void *Context)
{
  BUS *Bus = Context;
  assert(!Bus->Locked);
  Bus->Locked = 1;
  return 1;
}

static void
Unlock(void *Context)
{
  BUS *Bus = Context;
  assert(Bus->Locked);
  Bus->Locked = 0;
}

static MTK_USB_PHY_STATUS
PhyRead(void *Context, uint32_t Addr, uint32_t *Value)
{
  BUS *Bus = Context;
  assert(Addr % 4 == 0 && Addr / 4 < COUNT(Bus->Phy));
  *Value = Bus->Phy[Addr / 4];
  return MtkUsbPhySuccess;
}

static MTK_USB_PHY_STATUS
PhyWrite32(void *Context, uint32_t Addr, uint32_t Value)
{
  BUS *Bus = Context;
  assert(Addr % 4 == 0 && Addr / 4 < COUNT(Bus->Phy));
  Record(Bus, PhyWrite, Addr, 4, Value);
  Bus->Phy[Addr / 4] = Value;
  return Bus->PhyWriteFails && Addr == PhyDtm1 ? MtkUsbPhyIoError : MtkUsbPhySuccess;
}

static int
Delay(void *Context, uint32_t Us)
{
  BUS *Bus = Context;
  Record(Bus, Wait, 0U, 0U, Us);
  Bus->TimeNs += (uint64_t)Us * 1000;
  return 1;
}

static MTK_USB_PHY_STATUS
PhyDelay(void *Context, uint32_t Us)
{
  return Delay(Context, Us) ? MtkUsbPhySuccess : MtkUsbPhyDelayError;
}

static MTK_USB_PHY_STATUS
Now(void *Context, uint64_t *Ns)
{
  *Ns = ((BUS *)Context)->TimeNs;
  return MtkUsbPhySuccess;
}

static MTK_USB_PHY_STATUS
Resolve(void *Context, MTK_USB_PHY_CLOCK_SLOT Slot, uint8_t *Present)
{
  (void)Context;
  (void)Slot;
  *Present = 0;
  return MtkUsbPhySuccess;
}

static MTK_USB_PHY_STATUS
ClockAction(void *Context, MTK_USB_PHY_CLOCK_SLOT Slot)
{
  (void)Context;
  (void)Slot;
  assert(0); /* Clocks are supplied by the parent for this fixture. */
  return MtkUsbPhyUnsupported;
}

static MTK_USB_PHY_STATUS
Nvmem(void *Context, const char *Name, uint32_t Mask, uint32_t *Value)
{
  (void)Context;
  (void)Name;
  assert(Mask == 0x1fU);
  *Value = 0x1b;
  return MtkUsbPhySuccess;
}

static int
Evidence(void *Context, uint64_t Token, MTK_MUSB_ROLE_EVIDENCE *Proof)
{
  BUS *Bus = Context;
  if (Token != TOKEN) return 0;
  Proof->Flags = Bus->Flags;
  if (++Bus->Samples >= Bus->RevokeDeviceAt && Bus->RevokeDeviceAt)
    Proof->Flags &= ~DeviceProof;
  Proof->Gpio[MtkUsbHubGpioId] = (MTK_MUSB_PLATFORM_GPIO_SAMPLE){10, 0, 0, !Bus->Pogo};
  Proof->Gpio[MtkUsbHubGpioMux] = (MTK_MUSB_PLATFORM_GPIO_SAMPLE){99, 0, 1, Bus->Pogo ^ Bus->BadMux};
  Proof->Gpio[MtkUsbHubGpioUsb5v] = (MTK_MUSB_PLATFORM_GPIO_SAMPLE){4, 0, 1, Bus->Pogo};
  Proof->Gpio[MtkUsbHubGpioReset] = (MTK_MUSB_PLATFORM_GPIO_SAMPLE){104, 0, 1, Bus->Pogo};
  return 1;
}

static void
Initialize(FIXTURE *F)
{
  BUS *Bus = &F->Bus;
  *F = (FIXTURE){0};
  MTK_USB_PHY_IO PhyIo = {
    Bus, MTK_USB_TPHY_T70_U2_RESOURCE_BASE, MTK_USB_TPHY_T70_U2_MIN_BYTES,
    PhyRead, PhyWrite32, Now, PhyDelay, Resolve, ClockAction, ClockAction,
    ClockAction, ClockAction, Nvmem
  };
  MTK_USB_PHY_CONFIG Config = {
    .Revision = MTK_USB_PHY_CORE_REVISION, .PhyType = MTK_USB_TPHY_T70_U2_TYPE,
    .TphyVersion = MTK_USB_TPHY_VERSION_V2, .TuningPresent = MTK_USB_TPHY_TUNING_T70_REQUIRED,
    .EyeVrt = 4, .EyeTerm = 4, .DiscTh = 7, .RxSqth = 5, .Rev4 = 1, .SetEfuseV1 = 1
  };
  const MTK_MUSB_ROLE_IO Io = {
    .Controller = {Bus, MTK_MUSB_PLATFORM_CONTROLLER_BYTES, MacRead8, MacRead16, MacRead32,
                   MacWrite8, MacWrite16, MacWrite32, TryLock, Unlock},
    .ControllerBase = MTK_MUSB_PLATFORM_CONTROLLER_BASE,
    .Phy = &F->Phy, .HostTuning = {.DisconnectThreshold = 7},
    .Context = Bus, .Sample = Evidence, .DelayUs = Delay
  };
  Bus->Flags = MtkMusbRoleExclusive | MtkMusbRoleClocksLive | MtkMusbRoleOldStackDrained |
               MtkMusbRoleHostAuthorized | DeviceProof;
  Bus->Phy[0x110 / 4] = 1;
  Bus->Phy[0x10c / 4] = 128;
  CHECK(MtkUsbPhyCoreInitialize(&F->Phy, &PhyIo, &Config) == MtkUsbPhySuccess);
  CHECK(MtkUsbPhyCorePowerOn(&F->Phy) == MtkUsbPhySuccess);
  Bus->Writes = 0;
  CHECK(MtkMusbRoleInitialize(&F->Core, &Io) == MtkMusbPlatformSuccess);
  CHECK(!Bus->Writes);
}

static unsigned
FirstMacWrite(const BUS *Bus, uint32_t Addr)
{
  for (unsigned I = 0; I < Bus->Writes; ++I)
    if (Bus->Trace[I].Kind == MacWrite && Bus->Trace[I].Offset == Addr) return I;
  return Bus->Writes;
}

static void
TestTransitions(void)
{
  FIXTURE F;
  Initialize(&F);
  BUS *Bus = &F.Bus;
  Bus->Phy[PhyDtm1 / 4] = 0x3f2du;
  Put(Bus, Devctl, 1, 1);
  Put(Bus, L1Mask, 4, 0x0f);
  Put(Bus, TxEnable, 2, 6);
  Put(Bus, UsbEnable, 1, 0x30);
  Put(Bus, UsbStatus, 1, 0x20);
  CHECK(MtkMusbRoleTransition(&F.Core, TOKEN, MtkMusbRoleDevice, MtkMusbRoleDirectTypec) ==
        MtkMusbPlatformSuccess);
  CHECK(F.Core.Role == MtkMusbRoleDevice && (Bus->Phy[PhyDtm1 / 4] & 0x3f3f) == 0x3f2f);
  CHECK(F.Core.Session.OriginalDtm1 == 0x3f2d);
  CHECK(FirstMacWrite(Bus, Devctl) < FirstMacWrite(Bus, L1Mask) &&
        FirstMacWrite(Bus, L1Mask) < FirstMacWrite(Bus, UsbEnable));
  uint8_t Value;
  CHECK(MacRead8(Bus, Devctl, &Value) && Value == 0x98 && !Bus->Mac[Power]);
  CHECK(!Load(Bus, L1Mask, 4) && !Load(Bus, TxEnable, 2) && !Bus->Mac[UsbStatus]);

  /* Represent an already detached software FunctionCore owner whose
   * previous connection still has a pull-up/session to clear. */
  Put(Bus, Power, 1, 0x61);
  Put(Bus, Devctl, 1, 1);
  Put(Bus, L1Mask, 4, 7);
  Bus->Writes = 0;
  MTK_MUSB_PLATFORM_STATUS HostResult =
    MtkMusbRoleTransition(&F.Core, TOKEN, MtkMusbRoleHost, MtkMusbRoleDirectTypec);
  if (HostResult != MtkMusbPlatformSuccess)
    fprintf(stderr, "host status=%u stage=%u phy=%u dtm1=%08x acr6=%08x diag=%x:%x:%x\n",
            HostResult, F.Core.Stage, F.Core.PhyStatus, Bus->Phy[PhyDtm1 / 4],
            Bus->Phy[0x318 / 4], F.Core.Idle.Offset, F.Core.Idle.Value, F.Core.Idle.Mask);
  CHECK(HostResult == MtkMusbPlatformSuccess);
  CHECK(F.Core.Role == MtkMusbRoleHost && (Bus->Phy[PhyDtm1 / 4] & 0x3f3f) == 0x3f2d);
  CHECK(FirstMacWrite(Bus, Power) < FirstMacWrite(Bus, Devctl) &&
        FirstMacWrite(Bus, Devctl) < FirstMacWrite(Bus, L1Mask));
  CHECK(MacRead8(Bus, Devctl, &Value) && Value == 0x18 &&
        !(Bus->Mac[Power] & Soft) && !Load(Bus, L1Mask, 4));

  CHECK(MtkMusbRoleTransition(&F.Core, TOKEN, MtkMusbRoleNeutral, MtkMusbRoleNoRoute) ==
        MtkMusbPlatformSuccess);
  CHECK(F.Core.Role == MtkMusbRoleNeutral && (Bus->Phy[PhyDtm1 / 4] & 0x3f3f) == 0x3f11);
  CHECK(F.Core.Session.OriginalDtm1 == 0x3f2d && F.Core.Session.Owned == 1U);
}

static void
TestProofAndRoutes(void)
{
  FIXTURE F;
  Initialize(&F);
  BUS *Bus = &F.Bus;
  uint32_t Good = Bus->Flags;
  for (unsigned Bit = 0; Bit < 8; ++Bit) {
    if (Bit == 3) continue; /* boot recovery is an optional permission */
    Bus->Flags = Good & ~(1U << Bit);
    CHECK(MtkMusbRoleTransition(&F.Core, TOKEN, MtkMusbRoleDevice, MtkMusbRoleDirectTypec) ==
          MtkMusbPlatformNotReady);
    CHECK(!Bus->Writes && F.Core.Role == MtkMusbRoleUnknown);
  }
  Bus->Flags = Good;
  Bus->BadMux = 1;
  CHECK(MtkMusbRoleTransition(&F.Core, TOKEN, MtkMusbRoleDevice, MtkMusbRoleDirectTypec) ==
        MtkMusbPlatformNotReady && !Bus->Writes);
  Bus->BadMux = 0;
  Bus->Pogo = 1;
  CHECK(MtkMusbRoleTransition(&F.Core, TOKEN, MtkMusbRoleDevice, MtkMusbRoleDirectTypec) ==
        MtkMusbPlatformNotReady && !Bus->Writes);
  CHECK(MtkMusbRoleTransition(&F.Core, TOKEN + 1, MtkMusbRoleHost, MtkMusbRolePogoHub) ==
        MtkMusbPlatformNotReady && !Bus->Writes);
  CHECK(MtkMusbRoleTransition(&F.Core, TOKEN, MtkMusbRoleHost, MtkMusbRolePogoHub) ==
        MtkMusbPlatformSuccess && F.Core.Role == MtkMusbRoleHost);

  Initialize(&F);
  Bus->RevokeDeviceAt = 3;
  CHECK(MtkMusbRoleTransition(&F.Core, TOKEN, MtkMusbRoleDevice, MtkMusbRoleDirectTypec) ==
        MtkMusbPlatformNotReady);
  CHECK(F.Core.Role == MtkMusbRoleNeutral && (Bus->Phy[PhyDtm1 / 4] & 0x3f3f) == 0x3f11);
  CHECK(!Bus->Mac[Power] && !Load(Bus, L1Mask, 4));
}

static void
TestBootOwners(void)
{
  FIXTURE F;
  Initialize(&F);
  BUS *Bus = &F.Bus;
  Bus->Flags |= MtkMusbRoleBootDevice;
  Put(Bus, QmuEnable, 4, UINT32_MAX);
  CHECK(MtkMusbRoleTransition(&F.Core, TOKEN, MtkMusbRoleDevice, MtkMusbRoleDirectTypec) ==
        MtkMusbPlatformIoError && !Bus->Writes);
  Bus->Flags &= ~MtkMusbRoleBootDevice;
  Put(Bus, QmuEnable, 4, 0);
  Put(Bus, DmaControl + 3 * 16, 2, 0x0601);
  Put(Bus, QmuRx, 2, 0x8000); /* active even if its enable lane is clear */
  CHECK(MtkMusbRoleTransition(&F.Core, TOKEN, MtkMusbRoleDevice, MtkMusbRoleDirectTypec) ==
        MtkMusbPlatformBusy && !Bus->Writes);
  Bus->Flags |= MtkMusbRoleBootDevice;
  Put(Bus, Devctl, 1, 1); /* A host is never an LK gadget. */
  CHECK(MtkMusbRoleTransition(&F.Core, TOKEN, MtkMusbRoleDevice, MtkMusbRoleDirectTypec) ==
        MtkMusbPlatformBusy && !Bus->Writes);

  Bus->Phy[PhyDtm1 / 4] = 0x3f2f;
  Put(Bus, Power, 1, 0x61);
  Put(Bus, L1Mask, 4, 0x2f);
  Put(Bus, QmuRx + 4, 4, 0x12340000);
  Put(Bus, QmuStatus, 4, 0x00020001);
  Put(Bus, DmaStatus, 1, 0x08);
  Put(Bus, DmaControl + 4 * 16, 2, 0x4000); /* idle configuration: do not touch */
  Bus->Tx[0] = 8; /* inherited disconnected DATAEND, not a live packet */
  CHECK(MtkMusbRoleTransition(&F.Core, TOKEN, MtkMusbRoleDevice, MtkMusbRoleDirectTypec) ==
        MtkMusbPlatformSuccess);
  CHECK(F.Core.Role == MtkMusbRoleDevice && !Bus->Tx[0]);
  unsigned L1 = FirstMacWrite(Bus, L1Mask);
  CHECK(FirstMacWrite(Bus, Power) < L1 && FirstMacWrite(Bus, Devctl) < L1);
  CHECK(L1 < FirstMacWrite(Bus, QmuRx) && L1 < FirstMacWrite(Bus, DmaControl + 3 * 16));
  CHECK(FirstMacWrite(Bus, DmaControl + 4 * 16) == Bus->Writes);
  CHECK(FirstMacWrite(Bus, DmaControl + 3 * 16) < FirstMacWrite(Bus, Reset));
  CHECK(!Load(Bus, QmuRx + 4, 4) && !Load(Bus, QmuStatus, 4) && !Bus->Mac[DmaStatus]);
}

static void
TestIsolationOnFailure(void)
{
  FIXTURE F;
  Initialize(&F);
  BUS *Bus = &F.Bus;
  Put(Bus, L1Mask, 4, 7);
  Bus->IgnoreL1 = 1;
  CHECK(MtkMusbRoleTransition(&F.Core, TOKEN, MtkMusbRoleDevice, MtkMusbRoleDirectTypec) ==
        MtkMusbPlatformConflict);
  CHECK(F.Core.Stage == MtkMusbRoleStageInterrupts && F.Core.Role == MtkMusbRoleFaulted);
  CHECK(FirstMacWrite(Bus, UsbEnable) == Bus->Writes);

  Initialize(&F);
  Bus->Flags |= MtkMusbRoleBootDevice;
  Bus->Phy[PhyDtm1 / 4] = 0x3f2f;
  Put(Bus, Power, 1, Soft);
  Put(Bus, QmuTx, 2, 0x8000);
  Bus->StuckQmu = 1;
  CHECK(MtkMusbRoleTransition(&F.Core, TOKEN, MtkMusbRoleDevice, MtkMusbRoleDirectTypec) ==
        MtkMusbPlatformTimeout);
  CHECK(F.Core.Role == MtkMusbRoleFaulted && F.Core.Stage == MtkMusbRoleStageEngines);
  CHECK(!(Bus->Mac[Power] & Soft) && !Load(Bus, L1Mask, 4) && FirstMacWrite(Bus, Reset) == Bus->Writes);
  unsigned Writes = Bus->Writes;
  CHECK(MtkMusbRoleTransition(&F.Core, TOKEN, MtkMusbRoleNeutral, MtkMusbRoleNoRoute) ==
        MtkMusbPlatformConflict && Bus->Writes == Writes);

  Initialize(&F);
  Bus->Phy[PhyDtm1 / 4] = 0x3f2f;
  Bus->Tx[0] = 9U; /* DATAEND plus live RXPKTRDY must not reset */
  CHECK(MtkMusbRoleTransition(&F.Core, TOKEN, MtkMusbRoleHost, MtkMusbRoleDirectTypec) ==
        MtkMusbPlatformQuiescenceFailed);
  CHECK(F.Core.Role == MtkMusbRoleFaulted && FirstMacWrite(Bus, Reset) == Bus->Writes);

  Initialize(&F);
  Bus->HideBDevice = 1;
  CHECK(MtkMusbRoleTransition(&F.Core, TOKEN, MtkMusbRoleDevice, MtkMusbRoleDirectTypec) ==
        MtkMusbPlatformTimeout && F.Core.Role == MtkMusbRoleFaulted);
  CHECK(!Bus->Mac[Power] && !Load(Bus, L1Mask, 4));

  Initialize(&F);
  Bus->PhyWriteFails = 1;
  CHECK(MtkMusbRoleTransition(&F.Core, TOKEN, MtkMusbRoleDevice, MtkMusbRoleDirectTypec) ==
        MtkMusbPlatformIoError && F.Core.Role == MtkMusbRoleFaulted);
  CHECK(F.Core.PhyStatus == MtkUsbPhyIoError && !MtkUsbPhyCoreIsPowered(&F.Phy));
  CHECK(!Bus->Mac[Power] && !Load(Bus, L1Mask, 4));
}

int
main(void)
{
  TestTransitions();
  TestProofAndRoutes();
  TestBootOwners();
  TestIsolationOnFailure();
  printf("MT6789 MUSB role transitions: %u checks passed\n", Checks);
  return 0;
}
