/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "Hardware.h"
#include "PinMap.h"
static unsigned Checks;
#define CHECK(X) do { Checks++; assert(X); } while (0)
#include "TestMmio.h"
static MG_CORE Core;
static MG_IO Io={0,FakeRead,FakeWrite};
static uint32_t Original[MG_MMIO_LENGTH/4];
static void SetMode(unsigned Pin,unsigned Value);
static void Start(void) {
  unsigned P;
  ResetRegisters();
  for (P=0;P<MG_PINS;P++) SetMode(P,0);
  memcpy(Original,Registers[0],sizeof(Original));
  CHECK(MgInitialize(&Core,&Io)==MgOk); CHECK(MgStart(&Core)==MgOk); CHECK(Writes==0);
}
static void Pins(void) {
  unsigned P,B; uint32_t Bit,V,Before,Expected;
  for (P=0;P<MG_PINS;P++) {
    Start(); B=P/32; Bit=1U<<(P%32);
    CHECK(MgConnect(&Core,P,1)==MgOk);
    CHECK(!(Registers[0][B*4]&Bit));
    CHECK(((Registers[0][0x300/4+(P/8)*4]>>((P%8)*4))&7)==0);
    CHECK(MgRead(&Core,B,0,&V)==MgOk && V==(Registers[0][0x200/4+B*4]&Bit));
    Before=Writes; CHECK(MgWrite(&Core,B,Bit,0)==MgInvalid && Writes==Before);
    CHECK(MgConnect(&Core,P,2)==MgBusy);
    CHECK(MgDisconnect(&Core,P,0)==MgOk && !memcmp(Original,Registers[0],sizeof(Original)));
    CHECK(MgConnect(&Core,P,2)==MgOk && (Registers[0][B*4]&Bit));
    Before=Registers[0][0x100/4+B*4];
    CHECK(MgWrite(&Core,B,Bit,0)==MgOk && Registers[0][0x100/4+B*4]==(Before|Bit));
    CHECK(MgRead(&Core,B,1,&V)==MgOk && V==Bit);
    CHECK(MgRead(&Core,B,0,&V)==MgOk && V==(Registers[0][0x200/4+B*4]&Bit));
    CHECK(MgWrite(&Core,B,0,Bit)==MgOk && Registers[0][0x100/4+B*4]==(Before&~Bit));
    CHECK(MgRead(&Core,B,1,&V)==MgOk && V==0);
    CHECK(MgDisconnect(&Core,P,0)==MgOk && !memcmp(Original,Registers[0],sizeof(Original)));
    CHECK(MgStop(&Core)==MgOk && !Core.Active);
  }
  /* A failed output write refuses that pin until restoration; GPIO9 and
   * a second output continue, and suspend cannot save uncertain state. */
  Start(); CHECK(MgConnect(&Core,14,2)==MgOk && MgConnect(&Core,15,2)==MgOk && MgEnable(&Core,9,1,1)==MgOk);
  FailOperation=Operations+1;
  CHECK(MgWrite(&Core,0,1U<<14,0)==MgIoError && Core.Active && Core.Pin[14].Faulted &&
        !Core.Pin[15].Faulted && !(Registers[1][0x80/4]&(1U<<9)));
  FailOperation=0; Before=Operations;
  CHECK(MgWrite(&Core,0,1U<<14,0)==MgNotReady && Operations==Before);
  CHECK(MgWrite(&Core,0,1U<<15,0)==MgOk && MgSuspend(&Core)==MgNotReady && Core.Active);
  CHECK(MgDisconnect(&Core,14,1)==MgNotReady && MgDisconnect(&Core,14,0)==MgOk && !Core.Pin[14].Faulted);
  CHECK(MgConnect(&Core,14,2)==MgOk && MgWrite(&Core,0,1U<<14,0)==MgOk && MgStop(&Core)==MgOk);
  Start(); Before=Writes;
  CHECK(MgConnect(&Core,188,1)==MgInvalid && MgConnect(&Core,999,2)==MgInvalid);
  CHECK(MgEnable(&Core,126,1,1)==MgUnsupported && MgEnable(&Core,187,1,1)==MgUnsupported);
  CHECK(MgRead(&Core,6,0,&Expected)==MgInvalid && MgWrite(&Core,5,0x10000000U,0)==MgInvalid);
  for (B=0;B<MG_BANKS;B++) CHECK(MgMask(&Core,B,0)==MgOk && MgAck(&Core,B,0)==MgOk && Writes==Before);
  CHECK(Writes==Before && MG_TOTAL_PINS==189U && MgValidMask(5)==0x1FFFFFFFU && MgValidMask(6)==0);
}
static void Interrupts(void) {
  unsigned P,L,H,B; uint32_t Bit,A,E,Neighbor,Sensitivity,Polarity;
  for (P=0;P<MG_IRQ_PINS;P++) for (L=0;L<2;L++) for (H=0;H<2;H++) {
    Start(); B=P/32; Bit=1U<<(P%32); Neighbor=Bit==1?2:1;
    Registers[1][B]=Bit|Neighbor;
    Sensitivity=Registers[1][0x140/4+B]; Polarity=Registers[1][0x300/4+B];
    CHECK(MgEnable(&Core,P,L,H)==MgOk && Core.Pin[P].Kind==3);
    CHECK(!(Registers[1][0x80/4+B]&Bit));
    CHECK(!!(Registers[1][0x140/4+B]&Bit)==L);
    CHECK(!!(Registers[1][0x300/4+B]&Bit)==H);
    CHECK(!(Registers[1][B]&Bit) && (Registers[1][B]&Neighbor));
    Registers[1][B]|=Bit;
    CHECK(MgQuery(&Core,B,UINT32_MAX,&A,&E)==MgOk && A==Bit && E==Bit);
    CHECK(MgMask(&Core,B,Bit)==MgOk);
    CHECK(MgQuery(&Core,B,UINT32_MAX,&A,&E)==MgOk && A==0 && E==0);
    CHECK(MgUnmask(&Core,P)==MgOk && (Registers[1][B]&Bit));
    CHECK(MgConfigureInterrupt(&Core,P,!L,!H)==MgOk);
    CHECK(!!(Registers[1][0x140/4+B]&Bit)==!L && !!(Registers[1][0x300/4+B]&Bit)==!H);
    Registers[1][B]|=Bit; CHECK(MgAck(&Core,B,Bit)==MgOk && !(Registers[1][B]&Bit));
    CHECK(MgDisconnect(&Core,P,0)==MgOk && !Core.Owned[B]);
    CHECK(Registers[1][0x80/4+B]&Bit);
    CHECK(Registers[1][0x140/4+B]==Sensitivity && Registers[1][0x300/4+B]==Polarity);
    CHECK(!memcmp(Original,Registers[0],sizeof(Original)));
  }
  Start(); Registers[1][4]=UINT32_MAX;
  CHECK(MgQuery(&Core,4,UINT32_MAX,&A,&E)==MgOk && A==0 && E==0);
  CHECK(MgEnable(&Core,9,1,0)==MgOk);
  CHECK(MgStop(&Core)==MgOk && Registers[1][4]==UINT32_MAX);
}
static void PmicInterrupts(void) {
  const unsigned H=MG_PMIC_EINT_BANK; const uint32_t Bit=MG_PMIC_EINT_BIT;
  const uint32_t Logical=1U<<MG_PMIC_IRQ_NUMBER,Neighbor=1U<<8;
  uint32_t A,E,V,Before,BaseSensitivity,BasePolarity,BaseDomain,GpioBankData;
  Start();
  BaseSensitivity=Registers[1][0x140/4+H]&~Bit;
  BasePolarity=Registers[1][0x300/4+H]&~Bit;
  BaseDomain=Registers[1][0x400/4+H];
  Registers[1][0x140/4+H]=BaseSensitivity;
  Registers[1][0x300/4+H]=BasePolarity;
  Registers[1][H]=Bit|Neighbor;
  GpioOperations=0; Before=Operations;
  CHECK(MgEnableEx(&Core,MG_PMIC_IRQ_PIN,0,1,MgPullDefault)==MgUnsupported && Operations==Before);
  CHECK(MgEnableEx(&Core,MG_PMIC_IRQ_PIN,1,0,MgPullDefault)==MgUnsupported && Operations==Before);
  CHECK(MgEnableEx(&Core,MG_PMIC_IRQ_PIN,1,1,MgPullUp)==MgUnsupported && Operations==Before);
  CHECK(MgConnect(&Core,MG_PMIC_IRQ_PIN,1)==MgInvalid && Operations==Before);
  CHECK(MgEnableEx(&Core,MG_PMIC_IRQ_PIN,1,1,MgPullDefault)==MgOk);
  CHECK(Core.PmicInterrupt.Saved && Core.PmicInterrupt.Masked && GpioOperations==0);
  CHECK(!(Registers[1][0x80/4+H]&Bit));
  CHECK((Registers[1][0x80/4+H]&~Bit)==(UINT32_MAX&~Bit));
  CHECK((Registers[1][0x140/4+H]&Bit) && (Registers[1][0x300/4+H]&Bit));
  CHECK(Registers[1][H]==Neighbor && Registers[1][0x400/4+H]==BaseDomain);
  CHECK(Registers[0][0x300/4+(137/8)*4]==Original[0x300/4+(137/8)*4]);
  CHECK(!Core.Pin[137].Saved && !Core.Pin[137].Kind && !Core.Owned[4]);
  Before=Writes;
  CHECK(MgEnableEx(&Core,MG_PMIC_IRQ_PIN,1,1,MgPullDefault)==MgBusy && Writes==Before);
  CHECK(MgConfigureInterrupt(&Core,MG_PMIC_IRQ_PIN,1,1)==MgOk && Writes==Before);
  CHECK(MgConfigureInterrupt(&Core,MG_PMIC_IRQ_PIN,0,1)==MgUnsupported && Writes==Before);
  CHECK(MgConfigureInterrupt(&Core,MG_PMIC_IRQ_PIN,1,0)==MgUnsupported && Writes==Before);
  CHECK(MgMask(&Core,5,Logical)==MgOk && (Registers[1][0x80/4+H]&Bit));
  CHECK(MgQuery(&Core,5,Logical,&A,&E)==MgOk && A==0 && E==0);
  CHECK(MgUnmask(&Core,MG_PMIC_IRQ_PIN)==MgOk && !(Registers[1][0x80/4+H]&Bit));
  Registers[1][H]|=Bit;
  CHECK(MgQuery(&Core,5,Logical,&A,&E)==MgOk && A==Logical && E==Logical);
  CHECK(MgQuery(&Core,5,0,&A,&E)==MgOk && A==0 && E==Logical);
  CHECK(MgMask(&Core,5,Logical)==MgOk && MgQuery(&Core,5,Logical,&A,&E)==MgOk && A==0 && E==0);
  Registers[1][H]|=Bit|Neighbor;
  CHECK(MgAck(&Core,5,Logical)==MgOk && Registers[1][H]==Neighbor);
  CHECK(MgMask(&Core,5,1U<<27)==MgInvalid && MgAck(&Core,5,1U<<27)==MgInvalid);
  CHECK(MgMask(&Core,4,Bit)==MgInvalid && MgAck(&Core,4,Bit)==MgInvalid);
  CHECK(MgRead(&Core,5,0,&V)==MgOk && !(V&Logical));
  GpioBankData=Registers[0][0x200/4+5];
  Registers[0][0x200/4+5]|=Logical;
  CHECK(MgRead(&Core,5,0,&V)==MgOk && !(V&Logical));
  Registers[0][0x200/4+5]=GpioBankData;
  Before=Writes; CHECK(MgWrite(&Core,5,Logical,0)==MgInvalid && Writes==Before);
  GpioOperations=0;
  CHECK(MgDisableInterrupt(&Core,MG_PMIC_IRQ_PIN)==MgOk && !Core.PmicInterrupt.Saved);
  CHECK((Registers[1][0x80/4+H]&Bit) && Registers[1][0x140/4+H]==BaseSensitivity);
  CHECK(Registers[1][0x300/4+H]==BasePolarity && Registers[1][0x400/4+H]==BaseDomain);
  CHECK(Registers[1][H]==Neighbor && GpioOperations==0);
  CHECK(!memcmp(Original,Registers[0],sizeof(Original)));
  CHECK(MgStop(&Core)==MgOk);

  Start();
  BaseSensitivity=Registers[1][0x140/4+H]&~Bit;
  BasePolarity=Registers[1][0x300/4+H]&~Bit;
  Registers[1][0x140/4+H]=BaseSensitivity;
  Registers[1][0x300/4+H]=BasePolarity;
  CHECK(MgEnableEx(&Core,MG_PMIC_IRQ_PIN,1,1,MgPullDefault)==MgOk);
  CHECK(MgUnmask(&Core,MG_PMIC_IRQ_PIN)==MgOk);
  Registers[1][H]|=Bit;
  CHECK(MgStop(&Core)==MgOk && !Core.PmicInterrupt.Saved && !Core.Active);
  CHECK((Registers[1][0x80/4+H]&Bit) && Registers[1][0x140/4+H]==BaseSensitivity);
  CHECK(Registers[1][0x300/4+H]==BasePolarity && !Core.Pin[137].Saved);
}
static void PmicGate(void) {
  const unsigned Bank=MG_PMIC_EINT_BANK;
  const uint32_t Bit=MG_PMIC_EINT_BIT,Neighbor=1U<<8;
  const uint32_t PinBit=1U<<MG_PMIC_IRQ_NUMBER;
  uint32_t Active,Enabled;
  Start();
  CHECK(MgPmicQuarantine(&Core,1)==MgInvalid);
  CHECK(MgEnableEx(&Core,MG_PMIC_IRQ_PIN,1,1,MgPullDefault)==MgOk);
  CHECK(MgPmicQuarantine(&Core,2)==MgInvalid);
  GpioOperations=0;
  Registers[1][0x80/4+Bank]&=~Neighbor;
  CHECK(MgPmicQuarantine(&Core,1)==MgOk && Core.PmicInterrupt.Quarantined);
  CHECK((Registers[1][0x80/4+Bank]&(Bit|Neighbor))==Bit);
  CHECK(MgUnmask(&Core,MG_PMIC_IRQ_PIN)==MgOk && (Registers[1][0x80/4+Bank]&Bit));
  Registers[1][Bank]=Bit|Neighbor;
  Registers[1][0xa00/4+Bank]=Bit|Neighbor;
  CHECK(MgQuery(&Core,MG_PMIC_IRQ_BANK,PinBit,&Active,&Enabled)==MgOk && !Active && !Enabled);
  CHECK(MgPmicQuarantine(&Core,0)==MgBusy && Core.PmicInterrupt.Quarantined);
  CHECK(MgAck(&Core,MG_PMIC_IRQ_BANK,PinBit)==MgOk && Registers[1][Bank]==Neighbor);
  CHECK(MgPmicQuarantine(&Core,0)==MgBusy && Core.PmicInterrupt.Quarantined);
  Registers[1][0xa00/4+Bank]=Neighbor;
  CHECK(MgMask(&Core,MG_PMIC_IRQ_BANK,PinBit)==MgOk);
  CHECK(MgPmicQuarantine(&Core,0)==MgOk && !Core.PmicInterrupt.Quarantined &&
        (Registers[1][0x80/4+Bank]&(Bit|Neighbor))==Bit);
  CHECK(MgUnmask(&Core,MG_PMIC_IRQ_PIN)==MgOk && !(Registers[1][0x80/4+Bank]&(Bit|Neighbor)));
  CHECK(MgPmicQuarantine(&Core,1)==MgOk && MgSuspend(&Core)==MgOk);
  CHECK(MgPmicQuarantine(&Core,0)==MgNotReady && MgResume(&Core)==MgOk);
  CHECK(Core.PmicInterrupt.Quarantined && (Registers[1][0x80/4+Bank]&(Bit|Neighbor))==Bit);
  CHECK(MgPmicQuarantine(&Core,0)==MgOk && !(Registers[1][0x80/4+Bank]&(Bit|Neighbor)));
  CHECK(!Core.Pin[137].Saved && GpioOperations==0);
  CHECK(MgStop(&Core)==MgOk && !Core.PmicInterrupt.Quarantined);
}
/* A bad PMIC trigger is fenced locally only after its mask is confirmed. */
static void PmicTriggerIsolation(void) {
  const unsigned H=MG_PMIC_EINT_BANK; const uint32_t Bit=MG_PMIC_EINT_BIT;
  const uint32_t Logical=1U<<MG_PMIC_IRQ_NUMBER,Other=1U<<9;
  uint32_t A=0x1234,E=0x5678;
  Start(); CHECK(MgEnable(&Core,9,1,1)==MgOk);
  CHECK(MgEnableEx(&Core,MG_PMIC_IRQ_PIN,1,1,MgPullDefault)==MgOk);
  Registers[1][0]|=Other;
  Registers[1][0x300/4+H]&=~Bit;
  CHECK(MgQuery(&Core,MG_PMIC_IRQ_BANK,Logical,&A,&E)==MgOk && !A && !E);
  CHECK(Core.Active && Core.PmicInterrupt.TriggerFault &&
        (Registers[1][0x80/4+H]&Bit) && !(Registers[1][0x80/4]&Other));
  CHECK(MgQuery(&Core,0,Other,&A,&E)==MgOk && A==Other && E==Other);
  CHECK(MgMask(&Core,MG_PMIC_IRQ_BANK,Logical)==MgOk && Core.PmicInterrupt.FrameworkMasked);
  Registers[1][H]|=Bit;
  CHECK(MgAck(&Core,MG_PMIC_IRQ_BANK,Logical)==MgOk && !(Registers[1][H]&Bit));
  CHECK(MgUnmask(&Core,MG_PMIC_IRQ_PIN)==MgNotReady && (Registers[1][0x80/4+H]&Bit));
  CHECK(MgPmicQuarantine(&Core,0)==MgNotReady);
  CHECK(MgSuspend(&Core)==MgNotReady && Core.Active && !Core.Suspended &&
        !(Registers[1][0x80/4]&Other));
  CHECK(MgDisableInterrupt(&Core,MG_PMIC_IRQ_PIN)==MgOk && !Core.PmicInterrupt.TriggerFault);
  CHECK(MgEnableEx(&Core,MG_PMIC_IRQ_PIN,1,1,MgPullDefault)==MgOk);
  CHECK(MgUnmask(&Core,MG_PMIC_IRQ_PIN)==MgOk && !(Registers[1][0x80/4+H]&Bit));
  CHECK(MgQuery(&Core,0,Other,&A,&E)==MgOk && A==Other && E==Other);
  CHECK(MgStop(&Core)==MgOk);

  /* An unverified PMIC mask returns an error, not a false inactive result. */
  Start(); CHECK(MgEnable(&Core,9,1,1)==MgOk);
  CHECK(MgEnableEx(&Core,MG_PMIC_IRQ_PIN,1,1,MgPullDefault)==MgOk);
  Registers[1][0x300/4+H]&=~Bit; DropEintWrite=1; A=0x1234; E=0x5678;
  CHECK(MgQuery(&Core,MG_PMIC_IRQ_BANK,Logical,&A,&E)==MgIoError && A==0x1234 && E==0x5678);
  CHECK(Core.Active && Core.PmicInterrupt.TriggerFault &&
        !(Registers[1][0x80/4+H]&Bit) && !(Registers[1][0x80/4]&Other));
  CHECK(MgQuery(&Core,MG_PMIC_IRQ_BANK,Logical,&A,&E)==MgOk && !A && !E &&
        (Registers[1][0x80/4+H]&Bit) && !(Registers[1][0x80/4]&Other));
  CHECK(MgStop(&Core)==MgOk);
}
/* PMIC ACK failure blocks only its route and keeps unrelated GPIO live. */
static void PmicAckFailure(void) {
  const uint32_t Logical=1U<<MG_PMIC_IRQ_NUMBER,Bit=MG_PMIC_EINT_BIT,Other=1U<<9;
  unsigned Count; uint32_t A,E;
  Start(); CHECK(MgEnable(&Core,9,1,1)==MgOk && MgEnable(&Core,MG_PMIC_IRQ_PIN,1,1)==MgOk);
  Operations=0; CHECK(MgAck(&Core,MG_PMIC_IRQ_BANK,Logical)==MgOk); Count=Operations;
  CHECK(MgStop(&Core)==MgOk);
  Start(); CHECK(MgEnable(&Core,9,1,1)==MgOk && MgEnable(&Core,MG_PMIC_IRQ_PIN,1,1)==MgOk);
  Registers[1][0]|=Other; FailOperation=Operations+Count;
  CHECK(MgAck(&Core,MG_PMIC_IRQ_BANK,Logical)==MgIoError && Core.Active &&
        Core.PmicInterrupt.TriggerFault && (Registers[1][0x80/4+MG_PMIC_EINT_BANK]&Bit) &&
        !(Registers[1][0x80/4]&Other));
  FailOperation=0;
  CHECK(MgUnmask(&Core,MG_PMIC_IRQ_PIN)==MgNotReady);
  CHECK(MgQuery(&Core,0,Other,&A,&E)==MgOk && A==Other && E==Other);
  CHECK(MgDisableInterrupt(&Core,MG_PMIC_IRQ_PIN)==MgOk && MgStop(&Core)==MgOk);
}
/* A failed ACK isolates its named line only after a verified mask. */
static void InterruptFaultIsolation(void) {
  const uint32_t Bad=1U<<9,SameBank=1U<<10,OtherBank=1U<<8;
  uint32_t A,E,Wake[MG_BANKS]={0};
  Start(); CHECK(MgEnable(&Core,9,1,1)==MgOk && MgEnable(&Core,10,1,1)==MgOk &&
                 MgEnable(&Core,40,1,1)==MgOk);
  Registers[1][0]|=Bad|SameBank; Registers[1][1]|=OtherBank;
  FailOperation=Operations+1;
  CHECK(MgAck(&Core,0,Bad)==MgIoError); FailOperation=0;
  CHECK(Core.Active && Core.FaultedIrq[0]==Bad && (Registers[1][0x80/4]&Bad) &&
        !(Registers[1][0x80/4]&SameBank) && !(Registers[1][0x80/4+1]&OtherBank));
  CHECK(MgUnmask(&Core,9)==MgNotReady && MgConfigureInterrupt(&Core,9,1,1)==MgNotReady);
  CHECK(MgQuery(&Core,0,Bad|SameBank,&A,&E)==MgOk && A==SameBank && E==SameBank);
  CHECK(MgQuery(&Core,1,OtherBank,&A,&E)==MgOk && A==OtherBank && E==OtherBank);
  Wake[0]=Bad; CHECK(MgSuspendWake(&Core,Wake)==MgNotReady && Core.Active && !Core.Suspended);
  /* A line reopened behind the driver's explicit block is masked again. */
  Registers[1][0x80/4]&=~Bad;
  CHECK(MgQuery(&Core,0,Bad|SameBank,&A,&E)==MgOk && A==SameBank && E==SameBank &&
        (Registers[1][0x80/4]&Bad));
  CHECK(MgDisableInterrupt(&Core,9)==MgOk && !Core.FaultedIrq[0]);
  CHECK(MgEnable(&Core,9,1,1)==MgOk && MgUnmask(&Core,9)==MgOk);
  CHECK(MgStop(&Core)==MgOk);

  /* Mask, unmask and trigger errors use the same verified per-line fence. */
  for (unsigned Phase=0;Phase<3;Phase++) {
    Start(); CHECK(MgEnable(&Core,9,1,1)==MgOk && MgEnable(&Core,10,1,1)==MgOk);
    if (Phase==1) CHECK(MgMask(&Core,0,Bad)==MgOk);
    Registers[1][0]|=Bad|SameBank; FailOperation=Operations+1;
    MG_STATUS S=Phase==0?MgMask(&Core,0,Bad):
                Phase==1?MgUnmask(&Core,9):MgConfigureInterrupt(&Core,9,1,0);
    FailOperation=0;
    CHECK(S==MgIoError && Core.Active && Core.FaultedIrq[0]==Bad &&
          !!(Registers[1][0x80/4]&Bad)==!!Phase && !(Registers[1][0x80/4]&SameBank));
    CHECK(MgQuery(&Core,0,Bad|SameBank,&A,&E)==MgOk && A==SameBank && E==SameBank &&
          (Registers[1][0x80/4]&Bad));
    CHECK(MgUnmask(&Core,9)==MgNotReady && MgDisableInterrupt(&Core,9)==MgOk && !Core.FaultedIrq[0]);
    CHECK(MgStop(&Core)==MgOk);
  }

  /* A dropped mask or unmask write is detected and leaves the line blocked. */
  for (unsigned Phase=0;Phase<2;Phase++) {
    Start(); CHECK(MgEnable(&Core,9,1,1)==MgOk && MgEnable(&Core,10,1,1)==MgOk);
    if (Phase) CHECK(MgMask(&Core,0,Bad)==MgOk);
    DropEintWrite=1;
    CHECK((Phase?MgUnmask(&Core,9):MgMask(&Core,0,Bad))==MgIoError &&
          Core.Active && Core.FaultedIrq[0]==Bad &&
          !!(Registers[1][0x80/4]&Bad)==!!Phase && !(Registers[1][0x80/4]&SameBank));
    Registers[1][0]|=Bad|SameBank;
    CHECK(MgQuery(&Core,0,Bad|SameBank,&A,&E)==MgOk && A==SameBank && E==SameBank &&
          (Registers[1][0x80/4]&Bad));
    CHECK(MgStop(&Core)==MgOk);
  }

  /* A failed disable mask does not ACK a still-active interrupt. */
  Start(); CHECK(MgEnable(&Core,9,1,1)==MgOk && MgEnable(&Core,10,1,1)==MgOk);
  Registers[1][0]|=Bad|SameBank; DropEintWrite=1;
  CHECK(MgDisableInterrupt(&Core,9)==MgIoError && Core.Active && Core.FaultedIrq[0]==Bad &&
        (Registers[1][0]&Bad) && !(Registers[1][0x80/4]&(Bad|SameBank)));
  CHECK(MgStop(&Core)==MgOk);

  /* If the target mask fails, report failure and keep its state explicit. */
  Start(); CHECK(MgEnable(&Core,9,1,1)==MgOk && MgEnable(&Core,10,1,1)==MgOk);
  Registers[1][0]|=Bad|SameBank;
  FailOperation=Operations+1; FailOperation2=Operations+2;
  CHECK(MgAck(&Core,0,Bad)==MgIoError && Core.Active && Core.FaultedIrq[0]==Bad &&
        !(Registers[1][0x80/4]&(Bad|SameBank)));
  FailOperation2=0; FailOperation=Operations+2; A=0x1234; E=0x5678;
  CHECK(MgQuery(&Core,0,Bad|SameBank,&A,&E)==MgIoError && A==0x1234 && E==0x5678 && Core.Active);
  FailOperation=0;
  CHECK(MgQuery(&Core,0,Bad|SameBank,&A,&E)==MgOk && A==SameBank && E==SameBank &&
        (Registers[1][0x80/4]&Bad) && !(Registers[1][0x80/4]&SameBank));
  CHECK(MgStop(&Core)==MgOk);
}
static void PmicFailures(void) {
  const unsigned H=MG_PMIC_EINT_BANK; const uint32_t Bit=MG_PMIC_EINT_BIT;
  unsigned N,Count; uint32_t A=0x1234,E=0x5678,Before,Domain;
  /* Stock mtk_eint_hw_init assigns the AP domain; start programs a missing bit. */
  ResetRegisters(); Registers[1][0x410/4]&=~Bit;
  CHECK(MgInitialize(&Core,&Io)==MgOk);
  CHECK(MgStart(&Core)==MgOk && Core.Active && Writes==1 && Registers[1][0x410/4]==UINT32_MAX);
  CHECK(MgStop(&Core)==MgOk);
  ResetRegisters(); Registers[1][0x410/4]&=~Bit; DropEintWrite=1;
  CHECK(MgInitialize(&Core,&Io)==MgOk);
  CHECK(MgStart(&Core)==MgNotReady && !Core.Active && !(Registers[1][0x410/4]&Bit));
  /* Stock init masks the PMIC route at start; a dropped mask write is refused. */
  ResetRegisters(); Registers[1][0x80/4+H]&=~Bit;
  CHECK(MgInitialize(&Core,&Io)==MgOk);
  CHECK(MgStart(&Core)==MgOk && Core.Active && Writes==1 && (Registers[1][0x80/4+H]&Bit));
  CHECK(MgStop(&Core)==MgOk);
  ResetRegisters(); Registers[1][0x80/4+H]&=~Bit; DropEintWrite=1;
  CHECK(MgInitialize(&Core,&Io)==MgOk);
  CHECK(MgStart(&Core)==MgNotReady && !Core.Active && !(Registers[1][0x80/4+H]&Bit));

  /* A PMIC line opened after controller start is fenced before its trigger
   * is configured. An unrelated enabled GPIO interrupt remains available. */
  Start();
  CHECK(MgEnable(&Core,9,1,1)==MgOk);
  Registers[1][0x80/4+H]&=~Bit;
  FirstEintWrite=FirstEintOffset=0;
  CHECK(MgEnableEx(&Core,MG_PMIC_IRQ_PIN,1,1,MgPullDefault)==MgOk);
  CHECK(Core.Active && Core.PmicInterrupt.Saved &&
        FirstEintOffset==0xC0U+H*4U &&
        !(Registers[1][0x80/4]&((uint32_t)1U<<9)));
  CHECK(MgDisableInterrupt(&Core,MG_PMIC_IRQ_PIN)==MgOk &&
        (Registers[1][0x80/4+H]&Bit));
  CHECK(MgStop(&Core)==MgOk);

  /* A failed enable retains the PMIC route and leaves GPIO9 available. */
  Start();
  CHECK(MgEnable(&Core,9,1,1)==MgOk);
  Registers[1][0x80/4+H]&=~Bit;
  DropEintWrite=1;
  CHECK(MgEnableEx(&Core,MG_PMIC_IRQ_PIN,1,1,MgPullDefault)==MgIoError);
  CHECK(Core.Active && Core.PmicInterrupt.Saved &&
        (Registers[1][0x80/4+H]&Bit) &&
        !(Registers[1][0x80/4]&((uint32_t)1U<<9)));
  CHECK(MgStop(&Core)==MgOk);

  /* An unused AP-domain line past EINT125 left unmasked is masked at start;
   * the same line in another domain is left to its owner. */
  ResetRegisters(); Registers[1][0x80/4+3]&=~(1U<<31); Registers[1][0x80/4+H]&=~((1U<<3)|(1U<<5));
  Registers[1][0x400/4+H]&=~(1U<<5);
  CHECK(MgInitialize(&Core,&Io)==MgOk);
  CHECK(MgStart(&Core)==MgOk && Core.Active && Writes==2 && (Registers[1][0x80/4+3]&(1U<<31)) &&
        (Registers[1][0x80/4+H]&(1U<<3)) && !(Registers[1][0x80/4+H]&(1U<<5)));
  CHECK(MgStop(&Core)==MgOk);
  ResetRegisters(); Registers[1][0x80/4+H]&=~(1U<<3); DropEintWrite=1;
  CHECK(MgInitialize(&Core,&Io)==MgOk);
  CHECK(MgStart(&Core)==MgNotReady && !Core.Active);
  Start(); Domain=Registers[1][0x400/4+H];
  Registers[1][0x140/4+H]&=~Bit; Registers[1][0x300/4+H]&=~Bit;
  Operations=0; CHECK(MgEnableEx(&Core,MG_PMIC_IRQ_PIN,1,1,MgPullDefault)==MgOk); Count=Operations;
  for (N=1;N<=Count;N++) {
    Start(); Registers[1][0x140/4+H]&=~Bit; Registers[1][0x300/4+H]&=~Bit;
    Operations=0; FailOperation=N;
    CHECK(MgEnableEx(&Core,MG_PMIC_IRQ_PIN,1,1,MgPullDefault)==MgIoError);
    FailOperation=0;
    CHECK(MgStop(&Core)==MgOk && !Core.PmicInterrupt.Saved);
    CHECK((Registers[1][0x80/4+H]&Bit) && !(Registers[1][0x140/4+H]&Bit));
    CHECK(!(Registers[1][0x300/4+H]&Bit) && Registers[1][0x400/4+H]==Domain);
  }

  Start(); Registers[1][0x140/4+H]&=~Bit; Registers[1][0x300/4+H]&=~Bit;
  CHECK(MgEnableEx(&Core,MG_PMIC_IRQ_PIN,1,1,MgPullDefault)==MgOk);
  Operations=0; CHECK(MgStop(&Core)==MgOk); Count=Operations;
  for (N=1;N<=Count;N++) {
    Start(); Registers[1][0x140/4+H]&=~Bit; Registers[1][0x300/4+H]&=~Bit;
    CHECK(MgEnableEx(&Core,MG_PMIC_IRQ_PIN,1,1,MgPullDefault)==MgOk);
    Operations=0; FailOperation=N;
    CHECK(MgStop(&Core)==MgIoError && Core.PmicInterrupt.Saved && !Core.Active);
    FailOperation=0; CHECK(MgStart(&Core)==MgBusy);
    CHECK(MgStop(&Core)==MgOk && !Core.PmicInterrupt.Saved);
    CHECK((Registers[1][0x80/4+H]&Bit) && !(Registers[1][0x140/4+H]&Bit));
    CHECK(!(Registers[1][0x300/4+H]&Bit) && Registers[1][0x400/4+H]==Domain);
  }

  Start(); Registers[1][0x140/4+H]&=~Bit; Registers[1][0x300/4+H]&=~Bit;
  Registers[1][0x200/4+H]|=Bit; /* a firmware soft trigger: its dropped clear is caught */
  DropEintWrite=1;
  CHECK(MgEnableEx(&Core,MG_PMIC_IRQ_PIN,1,1,MgPullDefault)==MgIoError &&
        Core.Active && Core.PmicInterrupt.Saved);
  CHECK(MgStop(&Core)==MgOk && !Core.PmicInterrupt.Saved &&
        !(Registers[1][0x140/4+H]&Bit) && !(Registers[1][0x300/4+H]&Bit));

  Start(); CHECK(MgEnableEx(&Core,MG_PMIC_IRQ_PIN,1,1,MgPullDefault)==MgOk);
  Registers[1][0x400/4+H]&=~Bit; Before=Operations;
  CHECK(MgQuery(&Core,5,1U<<MG_PMIC_IRQ_NUMBER,&A,&E)==MgNotReady &&
        A==0x1234 && E==0x5678 && Operations>Before && Core.Active && Core.PmicInterrupt.TriggerFault);
  Before=Operations; CHECK(MgStop(&Core)==MgNotReady && Core.PmicInterrupt.Saved && Operations>Before);
  CHECK(MgStart(&Core)==MgBusy);
  Registers[1][0x400/4+H]|=Bit;
  CHECK(MgStop(&Core)==MgOk && !Core.PmicInterrupt.Saved);

  Start(); CHECK(MgEnableEx(&Core,MG_PMIC_IRQ_PIN,1,1,MgPullDefault)==MgOk);
  Registers[1][0x300/4+H]&=~Bit;
  CHECK(MgSuspend(&Core)==MgNotReady && Core.Active && !Core.Suspended &&
        Core.PmicInterrupt.Saved && Core.PmicInterrupt.TriggerFault && (Registers[1][0x80/4+H]&Bit));
  CHECK(MgStop(&Core)==MgOk && !Core.PmicInterrupt.Saved);

  Start(); CHECK(MgEnableEx(&Core,MG_PMIC_IRQ_PIN,1,1,MgPullDefault)==MgOk);
  Registers[1][0x400/4+H]&=~Bit;
  CHECK(MgMask(&Core,5,1U<<MG_PMIC_IRQ_NUMBER)==MgNotReady && Core.Active);
  CHECK(MgStop(&Core)==MgNotReady && Core.PmicInterrupt.Saved);
  Registers[1][0x400/4+H]|=Bit;
  CHECK(MgStop(&Core)==MgOk && !Core.PmicInterrupt.Saved);

  Start(); CHECK(MgEnableEx(&Core,MG_PMIC_IRQ_PIN,1,1,MgPullDefault)==MgOk);
  CHECK(MgSuspend(&Core)==MgOk && Core.Suspended && Core.PmicInterrupt.ContextValid);
  CHECK(Registers[1][0x80/4+H]&Bit);
  CHECK(MgResume(&Core)==MgOk && Core.Active && !Core.Suspended &&
        !(Registers[1][0x80/4+H]&Bit) && !Core.PmicInterrupt.ContextValid);
  CHECK(MgStop(&Core)==MgOk);
  Start(); CHECK(MgEnableEx(&Core,MG_PMIC_IRQ_PIN,1,1,MgPullDefault)==MgOk);
  Operations=0; CHECK(MgSuspend(&Core)==MgOk); Count=Operations;
  CHECK(MgResume(&Core)==MgOk && MgStop(&Core)==MgOk);
  for (N=1;N<=Count;N++) {
    Start(); CHECK(MgEnableEx(&Core,MG_PMIC_IRQ_PIN,1,1,MgPullDefault)==MgOk);
    Operations=0; FailOperation=N;
    CHECK(MgSuspend(&Core)==MgIoError && !Core.Suspended && !Core.PmicInterrupt.ContextValid);
    FailOperation=0; CHECK(MgStop(&Core)==MgOk && !Core.PmicInterrupt.Saved);
  }
  Start(); CHECK(MgEnableEx(&Core,MG_PMIC_IRQ_PIN,1,1,MgPullDefault)==MgOk);
  CHECK(MgSuspend(&Core)==MgOk); Operations=0; CHECK(MgResume(&Core)==MgOk); Count=Operations;
  CHECK(MgStop(&Core)==MgOk);
  for (N=1;N<=Count;N++) {
    Start(); CHECK(MgEnableEx(&Core,MG_PMIC_IRQ_PIN,1,1,MgPullDefault)==MgOk);
    CHECK(MgSuspend(&Core)==MgOk); Operations=0; FailOperation=N;
    CHECK(MgResume(&Core)==MgIoError && !Core.Active && Core.Suspended &&
          Core.PmicInterrupt.ContextValid);
    FailOperation=0; CHECK(MgResume(&Core)==MgOk && Core.Active && !Core.Suspended);
    CHECK(MgStop(&Core)==MgOk && !Core.PmicInterrupt.Saved);
  }
  {
    uint32_t Wake[MG_BANKS]={0};
    Start(); CHECK(MgEnableEx(&Core,MG_PMIC_IRQ_PIN,1,1,MgPullDefault)==MgOk);
    Wake[MG_PMIC_IRQ_BANK]=1U<<MG_PMIC_IRQ_NUMBER; Before=Operations;
    CHECK(MgSuspendWake(&Core,Wake)==MgInvalid && Core.Active && !Core.Suspended && Operations==Before);
    CHECK(MgStop(&Core)==MgOk);
  }
}
static void Failures(void) {
  unsigned N,Count,P; uint32_t V=0x1234,A=0x1234,E=0x5678;
  /* An unmasked AP-domain line is masked at start, as stock does: EINT0..125
   * as a client line and an unused one (EINT128 here) so it cannot hold the
   * shared parent. Another domain's line is covered in PmicFailures. */
  for (N=0;N<5;N++) {
    ResetRegisters(); CHECK(MgInitialize(&Core,&Io)==MgOk);
    Registers[1][0x80/4+N]&=~1U;
    CHECK(MgStart(&Core)==MgOk && Core.Active && Writes==1U);
    CHECK((Registers[1][0x80/4+N]&1U)==1U);
    CHECK(MgStop(&Core)==MgOk);
    if (N<4) {
      ResetRegisters(); CHECK(MgInitialize(&Core,&Io)==MgOk);
      Registers[1][0x80/4+N]&=~1U; DropEintWrite=1;
      CHECK(MgStart(&Core)==MgNotReady && !Core.Active);
    }
  }
  ResetRegisters(); CHECK(MgInitialize(&Core,&Io)==MgOk);
  Registers[1][0x400/4]=0; CHECK(MgStart(&Core)==MgOk && Writes==1 && Registers[1][0x400/4]==UINT32_MAX);
  CHECK(MgStop(&Core)==MgOk);
  ResetRegisters(); CHECK(MgInitialize(&Core,&Io)==MgOk);
  Registers[1][0x40C/4]=0; CHECK(MgStart(&Core)==MgOk && Registers[1][0x40C/4]==0x3FFFFFFFU);
  CHECK(MgStop(&Core)==MgOk);
  Start(); Operations=0; CHECK(MgEnable(&Core,9,1,0)==MgOk); Count=Operations;
  for (N=1;N<=Count;N++) {
    Start(); Operations=0; FailOperation=N;
    CHECK(MgEnable(&Core,9,1,0)==MgIoError);
    FailOperation=0;
    CHECK(MgStop(&Core)==MgOk);
    CHECK(!memcmp(Original,Registers[0],sizeof(Original)));
    CHECK(Registers[1][0x80/4]==UINT32_MAX);
  }
  Start(); CHECK(MgConnect(&Core,152,2)==MgOk); CHECK(MgEnable(&Core,9,1,0)==MgOk);
  Operations=0; CHECK(MgStop(&Core)==MgOk); Count=Operations;
  for (N=1;N<=Count;N++) {
    Start(); CHECK(MgConnect(&Core,152,2)==MgOk); CHECK(MgEnable(&Core,9,1,0)==MgOk);
    Operations=0; FailOperation=N; CHECK(MgStop(&Core)==MgIoError); FailOperation=0;
    CHECK(MgStop(&Core)==MgOk && !memcmp(Original,Registers[0],sizeof(Original)));
  }
  Start(); FailOperation=Operations+1;
  CHECK(MgRead(&Core,0,0,&V)==MgIoError && V==0x1234 && Core.Active);
  FailOperation=0; CHECK(MgEnable(&Core,9,1,0)==MgOk); CHECK(MgStop(&Core)==MgOk);
  Start(); CHECK(MgEnable(&Core,9,1,0)==MgOk); FailOperation=Operations+2;
  CHECK(MgQuery(&Core,0,UINT32_MAX,&A,&E)==MgIoError && A==0x1234 && E==0x5678);
  FailOperation=0; CHECK(MgStop(&Core)==MgOk);
  Start(); CHECK(MgConnect(&Core,152,2)==MgOk); CHECK(MgDisconnect(&Core,152,1)==MgOk);
  CHECK(Core.Pin[152].Kind==0 && Core.Pin[152].Saved==0);
  for (P=0;P<MG_PINS;P++) CHECK(MgDisconnect(&Core,P,0)==MgInvalid);
  CHECK(MgInitialize(0,&Io)==MgInvalid && MgInitialize(&Core,0)==MgInvalid);
}
static uint32_t PadOriginal[MG_SPACES][MG_MMIO_LENGTH/4];
static unsigned RawField(const MG_FIELD *F) {
  uint32_t Mask=(1U<<F->Width)-1U;
  return (Registers[F->Space][F->Offset/4]>>F->Bit)&Mask;
}
static unsigned Field(const MG_FIELD *F) { return RawField(F)&1U; }
static void SetRawField(const MG_FIELD *F,unsigned V) {
  uint32_t Mask=((1U<<F->Width)-1U)<<F->Bit;
  uint32_t *R=&Registers[F->Space][F->Offset/4];
  *R=(*R&~Mask)|((V<<F->Bit)&Mask);
}
static int SameDescriptor(const MG_FIELD *A,const MG_FIELD *B);
static void SetField(const MG_FIELD *F,unsigned V) { SetRawField(F,V); }
static void SetMode(unsigned Pin,unsigned Value) {
  unsigned Offset=0x300U+(Pin/8U)*16U,Shift=(Pin%8U)*4U;
  uint32_t *R=&Registers[0][Offset/4U];
  *R=(*R&~(7U<<Shift))|((Value&7U)<<Shift);
}
static void SafeSchmittGroup(unsigned Pin) {
  unsigned Q;
  for (Q=0;Q<MG_PINS;Q++)
    if (SameDescriptor(&MgPads[Pin].Schmitt,&MgPads[Q].Schmitt)) SetMode(Q,0);
}
static int SameDescriptor(const MG_FIELD *A,const MG_FIELD *B) {
  return A->Offset==B->Offset && A->Space==B->Space && A->Bit==B->Bit && A->Width==B->Width;
}
static void SharedPair(unsigned *A,unsigned *B) {
  unsigned P,Q;
  for (P=0;P<MG_PINS;P++) for (Q=P+1;Q<MG_PINS;Q++)
    if (SameDescriptor(&MgPads[P].Schmitt,&MgPads[Q].Schmitt)) { *A=P; *B=Q; return; }
  CHECK(0); *A=*B=0;
}
static void Pads(void) {
  unsigned P,Pull,N,Count,Before,S,I;
  for (P=0;P<MG_PINS;P++) for (Pull=0;Pull<4;Pull++) for (I=0;I<4;I++) {
    const MG_PAD *Pad=&MgPads[P];
    Start(); SetField(&Pad->First,I&1); SetField(&Pad->Second,(I>>1)&1);
    if (Pad->Type==4) SetField(&Pad->Third,I&1);
    memcpy(PadOriginal,Registers,sizeof(Registers));
    CHECK(MgConnectEx(&Core,P,1,(MG_PULL)Pull)==MgOk && Field(&Pad->Input)==1);
    if (Pull!=MgPullDefault) {
      if (Pad->Type==4) {
        CHECK(Field(&Pad->First)==(Pull!=MgPullUp));
        CHECK((Field(&Pad->Second)|Field(&Pad->Third))==(Pull!=MgPullNone));
        if (Pull!=MgPullNone && I) CHECK(Field(&Pad->Second)==((I>>1)&1) && Field(&Pad->Third)==(I&1));
      } else CHECK(Field(&Pad->First)==(Pull==MgPullUp) && Field(&Pad->Second)==(Pull==MgPullDown));
    } else {
      CHECK(Field(&Pad->First)==(I&1) && Field(&Pad->Second)==((I>>1)&1));
      if (Pad->Type==4) CHECK(Field(&Pad->Third)==(I&1));
    }
    CHECK(MgDisconnect(&Core,P,0)==MgOk);
    CHECK(!memcmp(Registers,PadOriginal,sizeof(Registers)));
    CHECK(MgStop(&Core)==MgOk);
  }
  /* Inject a failure at each save/configure/restore operation for both pad
   * types. Stop must restore the exact snapshot, without claiming recovery. */
  for (P=9;P<=54;P+=45) {
    Start(); Operations=0; CHECK(MgConnectEx(&Core,P,1,MgPullUp)==MgOk); Count=Operations;
    for (N=1;N<=Count;N++) {
      Start(); memcpy(PadOriginal,Registers,sizeof(Registers)); Operations=0; FailOperation=N;
      CHECK(MgConnectEx(&Core,P,1,MgPullUp)==MgIoError); FailOperation=0;
      CHECK(MgStop(&Core)==MgOk && !memcmp(Registers,PadOriginal,sizeof(Registers)));
    }
    Start(); CHECK(MgConnectEx(&Core,P,1,MgPullDown)==MgOk); Operations=0;
    CHECK(MgDisconnect(&Core,P,0)==MgOk); Count=Operations;
    for (N=1;N<=Count;N++) {
      Start(); memcpy(PadOriginal,Registers,sizeof(Registers)); CHECK(MgConnectEx(&Core,P,1,MgPullDown)==MgOk);
      Operations=0; FailOperation=N; CHECK(MgDisconnect(&Core,P,0)==MgIoError); FailOperation=0;
      CHECK(MgStop(&Core)==MgOk && !memcmp(Registers,PadOriginal,sizeof(Registers)));
    }
  }
  /* A lost pad write fails the connection. Confirming the saved state
   * restores the pin without disabling an unrelated live interrupt. */
  Start(); CHECK(MgEnable(&Core,0,1,1)==MgOk);
  SetField(&MgPads[9].Input,0); memcpy(PadOriginal,Registers,sizeof(Registers));
  Operations=0; DropPadWrite=1;
  CHECK(MgConnectEx(&Core,9,1,MgPullUp)==MgIoError && Core.Active && !Core.Pin[9].Saved);
  unsigned DropAt=DroppedPadOperation;
  CHECK(DropAt && !memcmp(Registers,PadOriginal,sizeof(Registers)) && !(Registers[1][0x80/4]&1U));
  CHECK(MgStop(&Core)==MgOk);

  /* A failed pad restore retains its snapshot and does not mask GPIO0. */
  Start(); CHECK(MgEnable(&Core,0,1,1)==MgOk);
  SetField(&MgPads[9].Input,0);
  Operations=0; DropPadWrite=1; FailOperation=DropAt+2;
  CHECK(MgConnectEx(&Core,9,1,MgPullUp)==MgIoError && Core.Active && Core.Pin[9].Saved);
  CHECK(!(Registers[1][0x80/4]&1U));
  FailOperation=0;
  CHECK(MgStop(&Core)==MgOk && !Core.Pin[9].Saved);
  /* Pins from different logical banks can share registers, but no field.
   * Interleaved per-pin alias writes must preserve every other bit. */
  Start(); memcpy(PadOriginal,Registers,sizeof(Registers));
  for (P=0;P<MG_PINS;P++) CHECK(MgConnectEx(&Core,P,1,(MG_PULL)(P%4))==MgOk);
  for (P=MG_PINS;P>0;P--) CHECK(MgDisconnect(&Core,P-1,0)==MgOk);
  CHECK(!memcmp(Registers,PadOriginal,sizeof(Registers)));
  Start(); Before=Writes; CHECK(MgConnectEx(&Core,9,1,(MG_PULL)4)==MgInvalid && Writes==Before);
  CHECK(MgConnectEx(&Core,9,1,(MG_PULL)-1)==MgInvalid && Writes==Before);
  /* Unused IOCFG RSEL/drive/Schmitt bits remain byte-for-byte intact. */
  for (S=2;S<MG_SPACES;S++) for (I=0;I<MG_MMIO_LENGTH/4;I++) CHECK(Registers[S][I]==PadOriginal[S][I]);
}

static void SharedFields(void) {
  unsigned A,B,Baseline,Before,Slot;
  SharedPair(&A,&B);
  Start(); SafeSchmittGroup(A); SetField(&MgPads[A].Schmitt,0);
  Baseline=Field(&MgPads[A].Schmitt); memcpy(PadOriginal,Registers,sizeof(Registers));
  CHECK(MgConnectEx(&Core,A,1,MgPullDefault)==MgOk);
  CHECK(Field(&MgPads[A].Schmitt)==1);
  CHECK(MgConnectEx(&Core,B,1,MgPullDefault)==MgOk);
  CHECK(Core.Pin[A].SharedIndex==Core.Pin[B].SharedIndex);
  Slot=Core.Pin[A].SharedIndex-1U;
  CHECK(Core.Shared[Slot].Users==2 && Core.Shared[Slot].Baseline==Baseline);
  CHECK(MgDisconnect(&Core,A,0)==MgOk && Core.Shared[Slot].Users==1);
  CHECK(Field(&MgPads[B].Schmitt)==1);
  CHECK(MgDisconnect(&Core,B,0)==MgOk && Core.SharedCount==0);
  CHECK(Field(&MgPads[A].Schmitt)==Baseline);
  CHECK(!memcmp(PadOriginal,Registers,sizeof(Registers)));

  /* Stock never changes SMT for a GPIO output, so an output and an input
   * can share one Schmitt group; the output leaves the shared bit alone. */
  Start(); SafeSchmittGroup(A); SetField(&MgPads[A].Schmitt,0);
  Before=Writes;
  CHECK(MgConnectEx(&Core,A,2,MgPullDefault)==MgOk && !Core.Pin[A].SharedIndex);
  CHECK(Field(&MgPads[A].Schmitt)==0 && Core.SharedCount==0);
  CHECK(MgConnectEx(&Core,B,1,MgPullDefault)==MgOk && Field(&MgPads[B].Schmitt)==1);
  CHECK(Core.Pin[B].Saved && Core.Active && Writes>Before);
  CHECK(MgDisconnect(&Core,B,0)==MgOk && Field(&MgPads[A].Schmitt)==0);
  CHECK(MgDisconnect(&Core,A,0)==MgOk && MgStop(&Core)==MgOk);

  /* As stock EINT setup, enable SMT although a group sibling is on another
   * function; on release keep it enabled rather than clear it under that pin. */
  Start(); SafeSchmittGroup(A); SetField(&MgPads[A].Schmitt,0);
  SetMode(B,1); memcpy(PadOriginal,Registers,sizeof(Registers));
  CHECK(MgConnectEx(&Core,A,1,MgPullDefault)==MgOk && Core.Active && Core.Pin[A].Saved);
  CHECK(Field(&MgPads[A].Schmitt)==1);
  CHECK(((Registers[0][0x300/4+(B/8)*4]>>((B%8)*4))&7U)==1);
  CHECK(MgDisconnect(&Core,A,0)==MgOk && Core.Active && Core.SharedCount==0);
  CHECK(Field(&MgPads[A].Schmitt)==1 && !Core.Pin[A].Saved);
  CHECK(MgStop(&Core)==MgOk);

  Start(); SafeSchmittGroup(A); SetField(&MgPads[A].Schmitt,0);
  CHECK(MgConnectEx(&Core,A,1,MgPullDefault)==MgOk);
  CHECK(MgDisconnect(&Core,A,1)==MgOk && Core.SharedCount==0);
  CHECK(Core.Pin[A].Saved==0 && Field(&MgPads[A].Schmitt)==1);
  CHECK(MgStop(&Core)==MgOk);
}
static void Power(void) {
  unsigned Out; uint32_t Bit;
  const unsigned Input=9;
  for (Out=152;Out<MG_PINS;Out++)
    if (!SameDescriptor(&MgPads[Out].Schmitt,&MgPads[Input].Schmitt)) break;
  CHECK(Out<MG_PINS);
  Start(); SafeSchmittGroup(Out); SafeSchmittGroup(Input);
  SetField(&MgPads[Out].Schmitt,1); SetField(&MgPads[Input].Schmitt,0);
  CHECK(MgConnectEx(&Core,Out,2,MgPullDown)==MgOk);
  CHECK(MgEnableEx(&Core,Input,1,0,MgPullUp)==MgOk);
  Bit=1U<<(Out%32U);
  CHECK(MgWrite(&Core,Out/32U,Bit,0)==MgOk);
  CHECK(MgSuspend(&Core)==MgOk && !Core.Active && Core.Suspended);
  CHECK((Registers[1][0x80/4+Input/32U]&(1U<<(Input%32U)))!=0);
  CHECK(MgStart(&Core)==MgBusy); /* a suspended owner must resume in place */
  CHECK(MgSuspend(&Core)==MgBusy);
  CHECK(Core.Pin[Out].ContextValid && Core.Pin[Input].ContextValid);
  {
    unsigned ExpectedOutput=Core.Pin[Out].ContextOutput;
    unsigned ExpectedMode=Core.Pin[Out].ContextMode;
    unsigned ExpectedDirection=Core.Pin[Out].ContextDirection;
    unsigned ExpectedPad=Core.Pin[Out].ContextPad;
    unsigned ExpectedSm=Core.Pin[Out].ContextSchmitt;
    unsigned ExpectedDrive=Core.Pin[Out].ContextDrive;
    unsigned ExpectedRsel=Core.Pin[Out].ContextRsel;
    unsigned ExpectedEh=Core.Pin[Out].ContextEh;
    unsigned ExpectedSensitivity=Core.Pin[Input].ContextSensitivity;
    unsigned ExpectedPolarity=Core.Pin[Input].ContextPolarity;
    memset(Registers,0,sizeof(Registers));
    CHECK(MgResume(&Core)==MgOk && Core.Active && !Core.Suspended);
    CHECK(((Registers[0][0x300/4+(Out/8)*4]>>((Out%8)*4))&7U)==ExpectedMode);
    CHECK(!!(Registers[0][(Out/32)*4]&(1U<<(Out%32)))==ExpectedDirection);
    CHECK(!!(Registers[0][0x100/4+(Out/32)*4]&(1U<<(Out%32)))==ExpectedOutput);
    CHECK(RawField(&MgPads[Out].First)==(ExpectedPad&1U));
    CHECK(RawField(&MgPads[Out].Input)==((ExpectedPad>>3)&1U));
    CHECK(RawField(&MgPads[Out].Schmitt)==ExpectedSm);
    if (MgPads[Out].Drive.Width) CHECK(RawField(&MgPads[Out].Drive)==ExpectedDrive);
    if (MgPads[Out].Rsel.Width) CHECK(RawField(&MgPads[Out].Rsel)==ExpectedRsel);
    if (MgPads[Out].Eh.Width) CHECK(RawField(&MgPads[Out].Eh)==ExpectedEh);
    CHECK(!!(Registers[1][0x140/4+Input/32U]&(1U<<(Input%32U)))==ExpectedSensitivity);
    CHECK(!!(Registers[1][0x300/4+Input/32U]&(1U<<(Input%32U)))==ExpectedPolarity);
    CHECK(!(Registers[1][0x80/4+Input/32U]&(1U<<(Input%32U))));
  }
  CHECK(MgStop(&Core)==MgOk && !Core.Active && !Core.Suspended);
}


static void ResumeFailures(void) {
  unsigned Out,N,Count; const unsigned Input=9;
  for (Out=152;Out<MG_PINS;Out++)
    if (!SameDescriptor(&MgPads[Out].Schmitt,&MgPads[Input].Schmitt)) break;
  CHECK(Out<MG_PINS);
  Start(); SafeSchmittGroup(Out); SafeSchmittGroup(Input);
  SetField(&MgPads[Out].Schmitt,1); SetField(&MgPads[Input].Schmitt,0);
  CHECK(MgConnectEx(&Core,Out,2,MgPullDown)==MgOk);
  CHECK(MgEnableEx(&Core,Input,1,0,MgPullUp)==MgOk);
  CHECK(MgSuspend(&Core)==MgOk); memset(Registers,0,sizeof(Registers));
  Operations=0; CHECK(MgResume(&Core)==MgOk); Count=Operations; CHECK(MgStop(&Core)==MgOk);
  for (N=1;N<=Count;N++) {
    Start(); SafeSchmittGroup(Out); SafeSchmittGroup(Input);
    SetField(&MgPads[Out].Schmitt,1); SetField(&MgPads[Input].Schmitt,0);
    CHECK(MgConnectEx(&Core,Out,2,MgPullDown)==MgOk);
    CHECK(MgEnableEx(&Core,Input,1,0,MgPullUp)==MgOk);
    CHECK(MgSuspend(&Core)==MgOk); memset(Registers,0,sizeof(Registers));
    Operations=0; FailOperation=N;
    CHECK(MgResume(&Core)==MgIoError && !Core.Active && Core.Suspended);
    FailOperation=0;
    CHECK(MgResume(&Core)==MgOk && Core.Active && !Core.Suspended);
    CHECK(MgStop(&Core)==MgOk);
  }
}

static void WakeFixture(void) {
  static const unsigned Pins[]={0,9,33,65,97,125}; unsigned I;
  Start();
  for (I=0;I<sizeof(Pins)/sizeof(Pins[0]);I++) CHECK(MgEnable(&Core,Pins[I],1,1)==MgOk);
  CHECK(MgConnect(&Core,0,1)==MgOk);
  /* Unowned mask and pending bits in every EINT port must survive. */
  for (I=0;I<5;I++) {
    Registers[1][0x80/4+I]&=~(1U<<10);
    Registers[1][I]=0x5A5A5A5AU;
  }
}
static void WakeSuspend(void) {
  uint32_t Wake[MG_BANKS]={1,2,0,1U<<29,0,0},V,A,E;
  unsigned B,P,N,Count,FirstWrite,Before;
  WakeFixture(); CHECK(MgMask(&Core,0,1)==MgOk);
  memcpy(PadOriginal,Registers,sizeof(Registers)); Before=Operations;
  for (B=0;B<MG_BANKS;B++) {
    uint32_t Invalid[MG_BANKS]={0}; Invalid[B]=1U<<31;
    CHECK(MgSuspendWake(&Core,Invalid)==MgInvalid && Operations==Before && Core.Active && !Core.Suspended);
  }
  CHECK(MgSuspendWake(NULL,Wake)==MgInvalid && Operations==Before);
  CHECK(MgSuspendWake(&Core,Wake)==MgOk && !Core.Active && Core.Suspended);
  for (B=0;B<MG_BANKS;B++)
    CHECK((Registers[1][0x80/4+B]&Core.Owned[B])==(Core.Owned[B]&~Wake[B]));
  CHECK(!(Registers[1][0x80/4]&1)); /* explicitly armed despite its runtime mask */
  CHECK(Registers[1][0]==PadOriginal[1][0]); /* no ACK of a pending edge */
  Before=Operations;
  CHECK(MgSuspendWake(&Core,Wake)==MgBusy && MgRead(&Core,0,0,&V)==MgNotReady && Operations==Before);
  CHECK(MgResume(&Core)==MgOk && Core.Active && !Core.Suspended);
  CHECK(!memcmp(PadOriginal,Registers,sizeof(Registers)));
  CHECK(MgQuery(&Core,0,UINT32_MAX,&A,&E)==MgOk && !(E&1) && (E&(1U<<9)));
  CHECK(Core.Pin[0].IoAlias && Core.Pin[0].Kind==3);
  CHECK(MgStop(&Core)==MgOk);

  WakeFixture(); memcpy(PadOriginal,Registers,sizeof(Registers));
  Operations=FirstEintWrite=0;
  CHECK(MgSuspendWake(&Core,Wake)==MgOk); Count=Operations; FirstWrite=FirstEintWrite;
  CHECK(FirstWrite>0 && FirstWrite<Count);
  CHECK(MgResume(&Core)==MgOk && MgStop(&Core)==MgOk);
  for (N=1;N<=Count;N++) {
    WakeFixture(); memcpy(PadOriginal,Registers,sizeof(Registers));
    Operations=0; FailOperation=N;
    CHECK(MgSuspendWake(&Core,Wake)==MgIoError && Core.Active && !Core.Suspended);
    CHECK(!memcmp(PadOriginal,Registers,sizeof(Registers)));
    for (P=0;P<MG_PINS;P++) CHECK(!Core.Pin[P].ContextValid);
    FailOperation=0;
    CHECK(MgSuspendWake(&Core,Wake)==MgOk && MgResume(&Core)==MgOk && MgStop(&Core)==MgOk);
  }
  /* A second error during recovery must retain the snapshot and block I/O. */
  WakeFixture(); memcpy(PadOriginal,Registers,sizeof(Registers));
  Operations=0; FailOperation=FirstWrite; FailOperation2=FirstWrite+1;
  CHECK(MgSuspendWake(&Core,Wake)==MgIoError && !Core.Active && Core.Suspended);
  CHECK(Core.Pin[0].ContextValid && Core.Pin[125].ContextValid);
  Before=Operations;
  CHECK(MgRead(&Core,0,0,&V)==MgNotReady && MgStop(&Core)==MgNotReady && Operations==Before);
  FailOperation=FailOperation2=0;
  CHECK(MgResume(&Core)==MgOk && !memcmp(PadOriginal,Registers,sizeof(Registers)));
  CHECK(MgStop(&Core)==MgOk);

  /* A bus write can appear successful without reaching the mask register. */
  for (N=0;N<2;N++) {
    Start(); CHECK(MgEnable(&Core,0,1,1)==MgOk);
    if (N) CHECK(MgMask(&Core,0,1)==MgOk);
    memcpy(PadOriginal,Registers,sizeof(Registers));
    DropEintWrite=1; Wake[0]=N?1:0; Wake[1]=Wake[3]=0;
    CHECK(MgSuspendWake(&Core,Wake)==MgIoError && Core.Active && !Core.Suspended);
    CHECK(!memcmp(PadOriginal,Registers,sizeof(Registers)));
    CHECK(MgStop(&Core)==MgOk);
  }
}

/* Audit every write on the retained path. The fixture has only physical
 * GPIO owners. Resume may change their masks, but may not ACK or touch pads. */
static unsigned RetainedMaskWrites,RetainedWriteFailure,RetainedRecoveryFailure;
static MG_STATUS RetainedMaskWrite(void *Context,unsigned Space,unsigned Offset,uint32_t Value) {
  unsigned Bank;
  CHECK(Space==1 && ((Offset>=0xC0U && Offset<0xC0U+4U*MG_EINT_BANKS) ||
                    (Offset>=0x100U && Offset<0x100U+4U*MG_EINT_BANKS)));
  Bank=(Offset&0x1FU)/4U;
  CHECK(Value && !(Value&~Core.Owned[Bank]));
  ++RetainedMaskWrites;
  if (Offset==RetainedWriteFailure) {
    RetainedWriteFailure=0;
    return MgIoError;
  }
  if (!RetainedWriteFailure && Offset==RetainedRecoveryFailure) {
    RetainedRecoveryFailure=0;
    return MgIoError;
  }
  return FakeWrite(Context,Space,Offset,Value);
}

#define RETAINED_MASK(B) Registers[1][0x80U/4U+(B)]
#define RETAINED_GPIO0   1U
#define RETAINED_GPIO12  (1U<<12)
#define RETAINED_GPIO33  (1U<<1)
#define RETAINED_PEER    (1U<<10)

static void RetainedFixture(void) {
  Start();
  CHECK(MgEnable(&Core,0,0,1)==MgOk && MgEnable(&Core,12,0,1)==MgOk);
  CHECK(MgEnable(&Core,33,0,0)==MgOk);
  CHECK(MgMask(&Core,0,RETAINED_GPIO12)==MgOk);
  RETAINED_MASK(0)&=~RETAINED_PEER;
  RETAINED_MASK(MG_PMIC_EINT_BANK)&=~RETAINED_PEER;
  Registers[1][MG_PMIC_EINT_BANK]=RETAINED_PEER;
  memcpy(PadOriginal,Registers,sizeof(Registers));
  Core.Io.Write=RetainedMaskWrite;
  RetainedMaskWrites=RetainedWriteFailure=RetainedRecoveryFailure=0;
}

static void RetainedStop(void) {
  Core.Io.Write=FakeWrite;
  CHECK(MgStop(&Core)==MgOk);
}

static void RetainedWake(void) {
  const uint32_t Wake[MG_BANKS]={RETAINED_GPIO0|RETAINED_GPIO12,0,0,0,0,0};
  const uint32_t Permit[MG_BANKS]={RETAINED_GPIO0|RETAINED_GPIO12|RETAINED_PEER,0,0,0,0,0};
  unsigned Before;
  uint32_t Active,Unmasked;

  for (unsigned Retain=0;Retain<2;Retain++) {
    RetainedFixture();
    if (Retain) {
      uint32_t Bad[MG_BANKS]={0};
      Bad[MG_PMIC_IRQ_BANK]=1U<<MG_PMIC_IRQ_NUMBER;
      Before=Operations;
      CHECK(MgSuspendRetainingWake(&Core,Bad)==MgInvalid && Operations==Before);
      CHECK(MgSuspendRetainingWake(&Core,Permit)==MgOk);
    } else {
      CHECK(MgSuspendWake(&Core,Wake)==MgOk);
    }
    CHECK(Core.Suspended && !Core.Active);
    CHECK(!(RETAINED_MASK(0)&RETAINED_GPIO0));
    CHECK(!!(RETAINED_MASK(0)&RETAINED_GPIO12)==Retain);
    CHECK(!(RETAINED_MASK(0)&RETAINED_PEER));
    CHECK(RETAINED_MASK(1)&RETAINED_GPIO33);
    CHECK(RETAINED_MASK(MG_PMIC_EINT_BANK)==(UINT32_MAX&~RETAINED_PEER));
    CHECK(Core.Pin[0].ContextUnmasked && !Core.Pin[12].ContextUnmasked &&
          Core.Pin[33].ContextUnmasked);

    /* A falling/rising edge latched in Dx is still pending after resume. */
    Registers[1][0]|=RETAINED_GPIO0|RETAINED_GPIO12;
    Registers[1][0xA00U/4U]|=RETAINED_GPIO0|RETAINED_GPIO12;
    PadOriginal[1][0]=Registers[1][0];
    PadOriginal[1][0xA00U/4U]=Registers[1][0xA00U/4U];

    Before=RetainedMaskWrites;
    RETAINED_MASK(0)^=RETAINED_GPIO0;
    CHECK(MgResumeRetained(&Core)==MgNotReady && RetainedMaskWrites==Before && Core.Suspended);
    RETAINED_MASK(0)^=RETAINED_GPIO0;
    RETAINED_MASK(0)^=RETAINED_PEER;
    CHECK(MgResumeRetained(&Core)==MgNotReady && RetainedMaskWrites==Before && Core.Suspended);
    RETAINED_MASK(0)^=RETAINED_PEER;
    Registers[1][0x400U/4U]^=RETAINED_GPIO0;
    CHECK(MgResumeRetained(&Core)==MgNotReady && RetainedMaskWrites==Before && Core.Suspended);
    Registers[1][0x400U/4U]^=RETAINED_GPIO0;

    CHECK(MgResumeRetained(&Core)==MgOk && Core.Active && !Core.Suspended);
    CHECK(!memcmp(PadOriginal,Registers,sizeof(Registers)));
    CHECK(MgQuery(&Core,0,RETAINED_GPIO0|RETAINED_GPIO12,&Active,&Unmasked)==MgOk &&
          (Active&RETAINED_GPIO0) && Unmasked==RETAINED_GPIO0);
    CHECK(!Core.Pin[0].ContextValid && !Core.Pin[12].ContextValid && !Core.Pin[33].ContextValid);
    RetainedStop();
  }
}

static void RetainedMaskRecovery(void) {
  const uint32_t Permit[MG_BANKS]={RETAINED_GPIO0,0,0,0,0,0};
  unsigned Before;

  for (unsigned FailKeep=0;FailKeep<2;FailKeep++) {
    RetainedFixture();
    CHECK(MgSuspendRetainingWake(&Core,Permit)==MgOk);
    Registers[1][0]|=RETAINED_GPIO0;
    PadOriginal[1][0]=Registers[1][0];

    /* Fail the runtime unmask on port 1, optionally with a second fault
     * when attempting to mask all owned lines back on port 0. */
    RetainedWriteFailure=0x104U;
    RetainedRecoveryFailure=FailKeep?0xC0U:0U;
    CHECK(MgResumeRetained(&Core)==MgIoError && Core.Suspended && !Core.Active);
    CHECK(!RetainedWriteFailure && !RetainedRecoveryFailure);
    CHECK(!!(RETAINED_MASK(0)&RETAINED_GPIO0)==!FailKeep);
    CHECK(Core.Pin[0].ContextValid && Core.Pin[12].ContextValid && Core.Pin[33].ContextValid);

    /* Failed rollback admits repair only of owned mask bits. It cannot
     * excuse changes to another owner's mask or a retained IRQ trigger. */
    Before=RetainedMaskWrites;
    if (!FailKeep) {
      RETAINED_MASK(0)^=RETAINED_GPIO0;
      CHECK(MgResumeRetained(&Core)==MgNotReady && RetainedMaskWrites==Before);
      RETAINED_MASK(0)^=RETAINED_GPIO0;
    }
    RETAINED_MASK(0)^=RETAINED_PEER;
    CHECK(MgResumeRetained(&Core)==MgNotReady && RetainedMaskWrites==Before);
    RETAINED_MASK(0)^=RETAINED_PEER;
    Registers[1][0x300U/4U]^=RETAINED_GPIO0;
    CHECK(MgResumeRetained(&Core)==MgNotReady && RetainedMaskWrites==Before);
    Registers[1][0x300U/4U]^=RETAINED_GPIO0;

    CHECK(MgResumeRetained(&Core)==MgOk && Core.Active && !Core.Suspended);
    CHECK(!memcmp(PadOriginal,Registers,sizeof(Registers)));
    RetainedStop();
  }

  /* Failure while entering Dx, followed by failure to restore the runtime
   * masks, also leaves a snapshot that retained resume can recover. */
  RetainedFixture();
  RetainedWriteFailure=0xC4U;
  RetainedRecoveryFailure=0x104U;
  CHECK(MgSuspendRetainingWake(&Core,Permit)==MgIoError && Core.Suspended && !Core.Active);
  CHECK(!RetainedWriteFailure && !RetainedRecoveryFailure);
  CHECK((RETAINED_MASK(0)&RETAINED_GPIO0) && (RETAINED_MASK(1)&RETAINED_GPIO33));
  CHECK(MgResumeRetained(&Core)==MgOk && Core.Active && !Core.Suspended);
  CHECK(!memcmp(PadOriginal,Registers,sizeof(Registers)));
  RetainedStop();
}

static void InputInterruptSharing(void) {
  unsigned Order,Release,Pull,N,Count,Before; uint32_t V,A,E;
  for (Order=0;Order<2;Order++) for (Release=0;Release<2;Release++) for (Pull=0;Pull<4;Pull++) {
    Start();
    if (Order) {
      CHECK(MgConnectEx(&Core,0,1,(MG_PULL)Pull)==MgOk);
      CHECK(MgEnableEx(&Core,0,1,1,(MG_PULL)Pull)==MgOk);
    } else {
      CHECK(MgEnableEx(&Core,0,1,1,(MG_PULL)Pull)==MgOk); Before=Writes;
      CHECK(MgConnectEx(&Core,0,1,(MG_PULL)Pull)==MgOk && Writes==Before);
    }
    CHECK(Core.Pin[0].Kind==3 && Core.Pin[0].IoAlias && Core.Owned[0]==1 && Core.SharedCount==1);
    Before=Writes;
    CHECK(MgConnectEx(&Core,0,1,(MG_PULL)Pull)==MgBusy && Writes==Before);
    CHECK(MgConnectEx(&Core,0,2,(MG_PULL)Pull)==MgBusy && Writes==Before);
    CHECK(MgEnableEx(&Core,0,1,1,(MG_PULL)Pull)==MgBusy && Writes==Before);
    Registers[0][0x200/4]=0; CHECK(MgRead(&Core,0,0,&V)==MgOk && V==0);
    Registers[0][0x200/4]=1; CHECK(MgRead(&Core,0,0,&V)==MgOk && V==1);
    CHECK(MgWrite(&Core,0,1,0)==MgInvalid && Writes==Before);
    if (Release) {
      CHECK(MgDisableInterrupt(&Core,0)==MgOk && Core.Pin[0].Kind==1 && !Core.Owned[0]);
      CHECK(MgRead(&Core,0,0,&V)==MgOk && V==1 && Core.Pin[0].Saved);
      CHECK(MgDisconnectInputOutput(&Core,0,0)==MgOk && !Core.Pin[0].Saved);
    } else {
      CHECK(MgDisconnectInputOutput(&Core,0,1)==MgOk && Writes==Before && Core.Pin[0].Kind==3);
      Registers[1][0]|=1; CHECK(MgQuery(&Core,0,UINT32_MAX,&A,&E)==MgOk && A==1 && E==1);
      CHECK(MgDisableInterrupt(&Core,0)==MgOk && !Core.Pin[0].Saved && !Core.Owned[0]);
    }
    CHECK(Registers[1][0x140/4]==0x55AA55AAU && Registers[1][0x300/4]==0xA55AA55AU);
    // Ignore the synthetic GPIO input level when comparing the inherited image.
    Registers[0][0x200/4]=Original[0x200/4];
    CHECK(!memcmp(Original,Registers[0],sizeof(Original)) && !Core.SharedCount);
    CHECK(MgStop(&Core)==MgOk);
  }
  Start(); CHECK(MgEnableEx(&Core,0,1,1,MgPullDefault)==MgOk); Before=Writes;
  CHECK(MgConnectEx(&Core,0,1,MgPullUp)==MgBusy && Writes==Before && !Core.Pin[0].IoAlias);
  CHECK(MgDisconnectInputOutput(&Core,0,0)==MgInvalid && Core.Owned[0]==1 && Writes==Before);
  CHECK(MgConnectEx(&Core,0,1,MgPullDefault)==MgOk);
  Operations=0; CHECK(MgDisableInterrupt(&Core,0)==MgOk); Count=Operations;
  CHECK(MgDisconnectInputOutput(&Core,0,0)==MgOk);
  for (N=1;N<=Count;N++) {
    Start(); CHECK(MgEnable(&Core,0,1,1)==MgOk); CHECK(MgConnect(&Core,0,1)==MgOk);
    Operations=0; FailOperation=N;
    CHECK(MgDisableInterrupt(&Core,0)==MgIoError && Core.Active && Core.Pin[0].IoAlias && Core.Owned[0]==1);
    FailOperation=0; CHECK(MgStop(&Core)==MgOk && !Core.Pin[0].Saved && !Core.Owned[0]);
  }
  /* A failure before interrupt ownership does not discard the input alias. */
  Start(); CHECK(MgConnect(&Core,0,1)==MgOk); FailOperation=Operations+1;
  CHECK(MgEnable(&Core,0,1,1)==MgIoError && Core.Active && Core.Pin[0].Saved &&
        Core.Pin[0].Kind==1 && !Core.Pin[0].IoAlias && !Core.Owned[0]);
  FailOperation=0; CHECK(MgRead(&Core,0,0,&V)==MgOk && MgStop(&Core)==MgOk);
  Start(); CHECK(MgConnect(&Core,0,1)==MgOk); Before=Writes;
  CHECK(MgEnableEx(&Core,0,1,1,MgPullUp)==MgBusy && Writes==Before && Core.Pin[0].Kind==1);
  CHECK(MgEnable(&Core,0,1,1)==MgOk); CHECK(MgSuspend(&Core)==MgOk); CHECK(MgResume(&Core)==MgOk);
  CHECK(Core.Pin[0].IoAlias && Core.Pin[0].Kind==3 && Core.Owned[0]==1);
  CHECK(MgStop(&Core)==MgOk && !Core.Pin[0].IoAlias && !Core.Pin[0].Saved);
  CHECK(MgDisableInterrupt(&Core,0)==MgInvalid && MgDisableInterrupt(&Core,126)==MgInvalid);
  CHECK(MgDisconnectInputOutput(&Core,188,0)==MgInvalid && MgDisconnectInputOutput(&Core,0,2)==MgInvalid);
}

static void LnaFixture(unsigned Pin,unsigned M,unsigned D,unsigned O,unsigned Schmitt) {
  uint32_t Bit=1U<<Pin;
  Start(); SetMode(Pin,M);
  Registers[0][0]=(Registers[0][0]&~Bit)|(D?Bit:0);
  Registers[0][0x100/4]=(Registers[0][0x100/4]&~Bit)|(O?Bit:0);
  SetField(&MgPads[Pin].Schmitt,Schmitt);
  memcpy(PadOriginal,Registers,sizeof(Registers));
}
static void GpsLna(void) {
  unsigned P,M,D,O,H,I,N,State,Count,Before,Latch; uint32_t V,Bit;
  static uint32_t Expected[MG_SPACES][MG_MMIO_LENGTH/4];
  for (P=25;P<=26;P++) for (M=0;M<8;M++) for (D=0;D<2;D++)
      for (O=0;O<2;O++) for (H=0;H<2;H++) {
    LnaFixture(P,M,D,O,H); Before=Writes; Bit=1U<<P;
    CHECK(MgGpsLnaAcquire(&Core,P)==MgOk && Core.Pin[P].Saved && Core.Pin[P].Kind==4);
    CHECK(Writes==Before && !memcmp(PadOriginal,Registers,sizeof(Registers)));
    CHECK(MgGpsLnaAcquire(&Core,P)==MgBusy && MgConnect(&Core,P,1)==MgBusy);
    CHECK(MgEnable(&Core,P,1,1)==MgBusy && MgDisconnect(&Core,P,1)==MgUnsupported);
    CHECK(MgWrite(&Core,0,Bit,0)==MgInvalid && Writes==Before);
    CHECK(MgRead(&Core,0,0,&V)==MgOk && V==0 && MgRead(&Core,0,1,&V)==MgOk && V==0);
    Before=Operations;
    CHECK(MgSuspend(&Core)==MgUnsupported && MgSuspendWake(&Core,0)==MgUnsupported);
    CHECK(Core.Active && !Core.Suspended && Operations==Before && !Core.Pin[P].ContextValid);
    memcpy(Expected,PadOriginal,sizeof(Expected)); Latch=O;
    for (I=0;I<9;I++) {
      State=(I+M)%3;
      CHECK(MgGpsLnaSet(&Core,P,(MG_GPS_LNA_STATE)State)==MgOk);
      Expected[0][0]=(Expected[0][0]&~Bit)|(State==MgGpsLnaDsp?0:Bit);
      Expected[0][0x300/4+(P/8)*4]=(Expected[0][0x300/4+(P/8)*4]&~(7U<<((P%8)*4)))|
          ((State==MgGpsLnaDsp?2U:0U)<<((P%8)*4));
      if (State!=MgGpsLnaDsp) Latch=State==MgGpsLnaOn;
      Expected[0][0x100/4]=(Expected[0][0x100/4]&~Bit)|(Latch?Bit:0);
      CHECK(!memcmp(Expected,Registers,sizeof(Registers)));
    }
    CHECK(MgDisconnect(&Core,P,0)==MgOk && !Core.Pin[P].Saved && !Core.SharedCount);
    CHECK(!memcmp(PadOriginal,Registers,sizeof(Registers)) && MgStop(&Core)==MgOk);
  }
  Start(); Before=Operations;
  CHECK(MgGpsLnaAcquire(0,25)==MgNotReady && MgGpsLnaSet(0,25,MgGpsLnaOff)==MgNotReady);
  CHECK(MgGpsLnaAcquire(&Core,24)==MgInvalid && MgGpsLnaAcquire(&Core,188)==MgInvalid);
  CHECK(MgGpsLnaSet(&Core,25,MgGpsLnaOff)==MgInvalid && MgGpsLnaSet(&Core,26,(MG_GPS_LNA_STATE)-1)==MgInvalid);
  CHECK(MgGpsLnaSet(&Core,27,MgGpsLnaDsp)==MgInvalid && Operations==Before);
  CHECK(MgGpsLnaAcquire(&Core,25)==MgOk && MgGpsLnaAcquire(&Core,26)==MgOk && Core.SharedCount==2);
  CHECK(MgGpsLnaSet(&Core,25,MgGpsLnaDsp)==MgOk && MgGpsLnaSet(&Core,26,MgGpsLnaOn)==MgOk);
  CHECK(MgStop(&Core)==MgOk && !Core.SharedCount && !memcmp(Original,Registers[0],sizeof(Original)));
  for (P=25;P<=26;P++) {
    LnaFixture(P,2,1,1,1); Operations=0; CHECK(MgGpsLnaAcquire(&Core,P)==MgOk); Count=Operations;
    for (N=1;N<=Count;N++) {
      LnaFixture(P,2,1,1,1); Operations=0; FailOperation=N;
      CHECK(MgGpsLnaAcquire(&Core,P)==MgIoError); FailOperation=0;
      CHECK(MgStop(&Core)==MgOk && !memcmp(PadOriginal,Registers,sizeof(Registers)));
    }
    for (State=0;State<3;State++) {
      LnaFixture(P,State==MgGpsLnaDsp?0:2,1,1,1);
      CHECK(MgGpsLnaAcquire(&Core,P)==MgOk); Operations=0;
      CHECK(MgGpsLnaSet(&Core,P,(MG_GPS_LNA_STATE)State)==MgOk); Count=Operations;
      for (N=1;N<=Count;N++) {
        LnaFixture(P,State==MgGpsLnaDsp?0:2,1,1,1); CHECK(MgGpsLnaAcquire(&Core,P)==MgOk);
        Operations=0; FailOperation=N;
        CHECK(MgGpsLnaSet(&Core,P,(MG_GPS_LNA_STATE)State)==MgIoError && Core.Active && Core.Pin[P].Faulted);
        CHECK(Core.Pin[P].Saved && Core.Pin[P].Kind==4); Before=Operations;
        CHECK(MgGpsLnaSet(&Core,P,MgGpsLnaOff)==MgNotReady && Operations==Before);
        FailOperation=0; CHECK(MgStop(&Core)==MgOk && !Core.Pin[P].Saved && !Core.SharedCount);
        CHECK(!memcmp(PadOriginal,Registers,sizeof(Registers)));
      }
    }
    for (State=0;State<3;State++) for (N=1;N<=(State==MgGpsLnaDsp?2U:4U);N++) {
      LnaFixture(P,State==MgGpsLnaDsp?0:2,1,State==MgGpsLnaOn?0:1,1);
      CHECK(MgGpsLnaAcquire(&Core,P)==MgOk); DropGpioWrite=N;
      CHECK(MgGpsLnaSet(&Core,P,(MG_GPS_LNA_STATE)State)==MgIoError && Core.Active && Core.Pin[P].Faulted);
      CHECK(MgStop(&Core)==MgOk && !memcmp(PadOriginal,Registers,sizeof(Registers)));
    }
    LnaFixture(P,7,1,0,1); CHECK(MgGpsLnaAcquire(&Core,P)==MgOk && MgGpsLnaSet(&Core,P,MgGpsLnaDsp)==MgOk);
    Operations=0; CHECK(MgDisconnect(&Core,P,0)==MgOk); Count=Operations;
    for (N=1;N<=Count;N++) {
      LnaFixture(P,7,1,0,1); CHECK(MgGpsLnaAcquire(&Core,P)==MgOk && MgGpsLnaSet(&Core,P,MgGpsLnaDsp)==MgOk);
      Operations=0; FailOperation=N;
      CHECK(MgDisconnect(&Core,P,0)==MgIoError && Core.Active && Core.Pin[P].Saved);
      FailOperation=0; CHECK(MgStop(&Core)==MgOk && !Core.Pin[P].Saved && !Core.SharedCount);
      CHECK(!memcmp(PadOriginal,Registers,sizeof(Registers)));
    }
  }
}

/* A failed GPIO read must not disable unrelated physical or PMIC IRQs. */
static void FailureDoesNotMaskOthers(void) {
  const unsigned H=MG_PMIC_EINT_BANK; const uint32_t Bit=MG_PMIC_EINT_BIT;
  const uint32_t Logical=1U<<MG_PMIC_IRQ_NUMBER,Lid=1U,Charger=1U<<12;
  uint32_t A,E,V=0x1234;
  Start(); CHECK(MgEnable(&Core,0,1,0)==MgOk && MgEnable(&Core,12,0,0)==MgOk);
  CHECK(MgEnableEx(&Core,MG_PMIC_IRQ_PIN,1,1,MgPullDefault)==MgOk);
  Registers[1][0]|=Lid|Charger; Registers[1][H]|=Bit;
  FailOperation=Operations+1;
  CHECK(MgRead(&Core,0,0,&V)==MgIoError && V==0x1234 && Core.Active);
  FailOperation=0;
  CHECK(!(Registers[1][0x80/4]&(Lid|Charger)) && !(Registers[1][0x80/4+H]&Bit));
  CHECK(MgQuery(&Core,0,Lid|Charger,&A,&E)==MgOk && A==(Lid|Charger) && E==(Lid|Charger));
  CHECK(MgQuery(&Core,5,Logical,&A,&E)==MgOk && A==Logical && E==Logical);
  CHECK(MgMask(&Core,0,Lid)==MgOk && MgAck(&Core,0,Lid)==MgOk && !(Registers[1][0]&Lid));
  CHECK(MgStop(&Core)==MgOk && !Core.PmicInterrupt.Saved && !Core.Owned[0]);
}
/* The diagnostic snapshot only reads, and a failed read leaves the core alone. */
static void Snapshot(void) {
  const uint32_t Pad=MG_SNAPSHOT_PENDING|MG_SNAPSHOT_MASKED|MG_SNAPSHOT_HIGH|MG_SNAPSHOT_DOMAIN|
                     MG_SNAPSHOT_INPUT|MG_SNAPSHOT_RAW|MG_SNAPSHOT_DEBOUNCE|MG_SNAPSHOT_PULL_UP|
                     MG_SNAPSHOT_INPUT_ENABLED|MG_SNAPSHOT_GPIO_MODE|MG_SNAPSHOT_VALID;
  const MG_PAD *P9=&MgPads[9];
  uint32_t Bits=1,Bit=1U<<9,Other=1U<<10,Pmic=MG_PMIC_EINT_BIT; unsigned H=MG_PMIC_EINT_BANK,Before,W,G,P;
  Start();
  CHECK(MgSnapshotInterrupt(&Core,9,NULL)==MgInvalid);
  CHECK(MgSnapshotInterrupt(&Core,MG_IRQ_PINS,&Bits)==MgInvalid && Bits==0);
  Bits=1; CHECK(MgSnapshotInterrupt(&Core,187,&Bits)==MgInvalid && Bits==0);
  CHECK(P9->Type==1);
  Registers[1][0]=Bit; Registers[1][0x80/4]=Bit; Registers[1][0x140/4]=Other;
  Registers[1][0x300/4]=Bit; Registers[1][0x400/4]=Bit; Registers[1][0xA00/4]=Bit; Registers[0][0x200/4]=Bit;
  Registers[1][0x508/4]=0x7100U; /* EINT9 is byte 1 of the EINT8..11 debounce word */
  SetField(&P9->First,1); SetField(&P9->Second,0); SetField(&P9->Input,1); SetMode(9,0);
  W=Writes; Before=Operations;
  /* Six EINT words, DIN, debounce, mux and the PU, PD and IES fields. */
  CHECK(MgSnapshotInterrupt(&Core,9,&Bits)==MgOk && Bits==Pad && Writes==W && Operations==Before+12);
  Registers[1][0]=Other; Registers[1][0x80/4]=Other; Registers[1][0x140/4]=Bit;
  Registers[1][0x300/4]=Other; Registers[1][0x400/4]=Other; Registers[1][0xA00/4]=Other; Registers[0][0x200/4]=Other;
  Registers[1][0x508/4]=0x00710071U; /* EINT8 and EINT10 only */
  SetField(&P9->First,0); SetField(&P9->Second,1); SetField(&P9->Input,0); SetMode(9,1);
  CHECK(MgSnapshotInterrupt(&Core,9,&Bits)==MgOk && Bits==(MG_SNAPSHOT_LEVEL|MG_SNAPSHOT_PULL_DOWN|MG_SNAPSHOT_VALID));
  SetMode(9,0);
  /* PUPD pads: PUPD selects the direction, R0/R1 enable the pull. */
  for (P=0;P<MG_IRQ_PINS && MgPads[P].Type!=4;P++) {}
  CHECK(P<MG_IRQ_PINS);
  SetField(&MgPads[P].Input,1);
  SetField(&MgPads[P].First,0); SetField(&MgPads[P].Second,1); SetField(&MgPads[P].Third,0);
  CHECK(MgSnapshotInterrupt(&Core,P,&Bits)==MgOk && (Bits&(MG_SNAPSHOT_PULL_UP|MG_SNAPSHOT_PULL_DOWN))==MG_SNAPSHOT_PULL_UP);
  SetField(&MgPads[P].First,1); SetField(&MgPads[P].Second,0); SetField(&MgPads[P].Third,1);
  CHECK(MgSnapshotInterrupt(&Core,P,&Bits)==MgOk && (Bits&(MG_SNAPSHOT_PULL_UP|MG_SNAPSHOT_PULL_DOWN))==MG_SNAPSHOT_PULL_DOWN);
  SetField(&MgPads[P].Third,0);
  CHECK(MgSnapshotInterrupt(&Core,P,&Bits)==MgOk && !(Bits&(MG_SNAPSHOT_PULL_UP|MG_SNAPSHOT_PULL_DOWN)));
  /* Bank 2 pin 70 reads its own bank registers and has no debouncer. */
  Registers[1][2]=1U<<6; Registers[0][0x200/4+2*4]=1U<<6; Registers[1][0x544/4]=0x7171U;
  Before=Operations;
  CHECK(MgSnapshotInterrupt(&Core,70,&Bits)==MgOk && !(Bits&MG_SNAPSHOT_DEBOUNCE) &&
        (Bits&(MG_SNAPSHOT_PENDING|MG_SNAPSHOT_INPUT))==(MG_SNAPSHOT_PENDING|MG_SNAPSHOT_INPUT));
  CHECK(Operations==Before+(MgPads[70].Type==4?12U:11U));
  /* The PMIC route has no pad: six EINT reads, no GPIO read. */
  Registers[1][H]=Pmic; Registers[1][0x80/4+H]=0; Registers[1][0x140/4+H]=Pmic;
  Registers[1][0x300/4+H]=0; Registers[1][0x400/4+H]=Pmic; Registers[1][0xA00/4+H]=0;
  W=Writes; Before=Operations; G=GpioOperations;
  CHECK(MgSnapshotInterrupt(&Core,MG_PMIC_IRQ_PIN,&Bits)==MgOk && Writes==W && Operations==Before+6 && GpioOperations==G);
  CHECK(Bits==(MG_SNAPSHOT_PENDING|MG_SNAPSHOT_LEVEL|MG_SNAPSHOT_DOMAIN|MG_SNAPSHOT_NO_PAD|MG_SNAPSHOT_VALID));
  for (P=1;P<=12;P++) {
    FailOperation=Operations+P; W=Writes;
    CHECK(MgSnapshotInterrupt(&Core,9,&Bits)==MgIoError && Bits==0 && Core.Active && Writes==W);
  }
  FailOperation=0;
  CHECK(MgStop(&Core)==MgOk);
}
/* GpioClx emulates debouncing and runs an ActiveBoth line, such as the cover
 * sensor on EINT0, as a level interrupt with a flipped polarity. The EINT
 * debouncer of EINT0..31 acts on level lines and stock resets it after every
 * interrupt, so an owned line must not keep an inherited debouncer. The
 * inherited byte comes back on release, programmed with a reset as stock. */
static void Debounce(void) {
  const uint32_t Inherited=0x00005171U; /* EINT0 0x71: enabled, prescaler 7; EINT1 0x51 */
  unsigned N,Count; uint32_t Bits;
  Start(); Registers[1][0x500/4]=Inherited; Registers[1][0x520/4]=0x7100U; /* EINT33 */
  CHECK(MgEnable(&Core,0,1,1)==MgOk && Registers[1][0x500/4]==0x5100U);
  CHECK(MgSnapshotInterrupt(&Core,0,&Bits)==MgOk && !(Bits&MG_SNAPSHOT_DEBOUNCE) && (Bits&MG_SNAPSHOT_LEVEL));
  /* EINT32 and up have no debouncer: never touched. */
  CHECK(MgEnable(&Core,33,1,1)==MgOk && Registers[1][0x520/4]==0x7100U);
  /* Polarity flips leave it off. */
  CHECK(MgConfigureInterrupt(&Core,0,1,0)==MgOk && Registers[1][0x500/4]==0x5100U);
  CHECK(MgDisconnect(&Core,0,0)==MgOk && Registers[1][0x500/4]==Inherited && DebounceResets==1);
  CHECK(MgStop(&Core)==MgOk && Registers[1][0x520/4]==0x7100U && DebounceResets==1);
  /* An inherited byte that is already zero causes no debounce write. */
  Start(); Registers[1][0x500/4]=0x5100U;
  CHECK(MgEnable(&Core,0,1,1)==MgOk && Registers[1][0x500/4]==0x5100U);
  CHECK(MgStop(&Core)==MgOk && Registers[1][0x500/4]==0x5100U && !DebounceResets);
  /* The OpRegion alias keeps the pad; dropping the interrupt still restores. */
  Start(); Registers[1][0x500/4]=Inherited;
  CHECK(MgConnect(&Core,0,1)==MgOk && MgEnable(&Core,0,1,1)==MgOk && Registers[1][0x500/4]==0x5100U);
  CHECK(MgDisableInterrupt(&Core,0)==MgOk && Core.Pin[0].Kind==1 && Registers[1][0x500/4]==Inherited);
  CHECK(MgEnable(&Core,0,1,1)==MgOk && Registers[1][0x500/4]==0x5100U);
  CHECK(MgStop(&Core)==MgOk && Registers[1][0x500/4]==Inherited);
  /* A retained resume refuses a debouncer that came back; a full resume clears it. */
  Start(); Registers[1][0x500/4]=Inherited;
  CHECK(MgEnable(&Core,0,1,1)==MgOk && MgSuspend(&Core)==MgOk && Core.Pin[0].ContextDebounce==0);
  Registers[1][0x500/4]=Inherited;
  CHECK(MgResumeRetained(&Core)==MgNotReady && Core.Suspended);
  CHECK(MgResume(&Core)==MgOk && Registers[1][0x500/4]==0x5100U && !(Registers[1][0x80/4]&1U));
  CHECK(MgStop(&Core)==MgOk && Registers[1][0x500/4]==Inherited);
  /* Preserving a disconnect keeps the hardware as it is. */
  Start(); Registers[1][0x500/4]=Inherited;
  CHECK(MgEnable(&Core,0,1,1)==MgOk && MgDisconnect(&Core,0,1)==MgOk && !Core.Pin[0].DebounceSaved);
  CHECK(Registers[1][0x500/4]==0x5100U && MgStop(&Core)==MgOk && Registers[1][0x500/4]==0x5100U);
  /* A failed enable leaves this line masked and unrelated interrupts live. */
  Start(); Registers[1][0x500/4]=Inherited;
  CHECK(MgEnable(&Core,9,1,1)==MgOk); DropDebounceClear=1;
  CHECK(MgEnable(&Core,0,1,1)==MgIoError && Core.Active && (Registers[1][0x80/4]&1U) &&
        !(Registers[1][0x80/4]&(1U<<9)) && !Core.Pin[0].Saved);
  CHECK(MgStop(&Core)==MgOk && Registers[1][0x500/4]==Inherited);
  /* An input shared with a failed interrupt enable remains connected. */
  Start(); Registers[1][0x500/4]=Inherited;
  CHECK(MgConnect(&Core,0,1)==MgOk && MgEnable(&Core,9,1,1)==MgOk); DropDebounceClear=1;
  CHECK(MgEnable(&Core,0,1,1)==MgIoError && Core.Active && Core.Pin[0].Saved &&
        Core.Pin[0].Kind==1 && !Core.Pin[0].IoAlias && !(Core.Owned[0]&1U) &&
        (Registers[1][0x80/4]&1U) && !(Registers[1][0x80/4]&(1U<<9)));
  CHECK(MgRead(&Core,0,0,&Bits)==MgOk && MgDisconnectInputOutput(&Core,0,0)==MgOk);
  CHECK(MgStop(&Core)==MgOk && Registers[1][0x500/4]==Inherited);
  /* Any failing step leaves the line masked, and stop restores everything. */
  Start(); Registers[1][0x500/4]=Inherited; Operations=0;
  CHECK(MgEnable(&Core,0,1,1)==MgOk); Count=Operations; CHECK(MgStop(&Core)==MgOk);
  for (N=1;N<=Count;N++) {
    Start(); Registers[1][0x500/4]=Inherited; Operations=0; FailOperation=N;
    CHECK(MgEnable(&Core,0,1,1)==MgIoError); FailOperation=0;
    CHECK(Registers[1][0x80/4]&1U);
    CHECK(MgStop(&Core)==MgOk && Registers[1][0x500/4]==Inherited);
    CHECK(!memcmp(Original,Registers[0],sizeof(Original)));
  }
}
static unsigned ModeOf(unsigned Pin) { return (Registers[0][0x300/4+(Pin/8)*4]>>((Pin%8)*4))&7U; }
static unsigned OriginalField(const MG_FIELD *F) {
  return (PadOriginal[F->Space][F->Offset/4]>>F->Bit)&((1U<<F->Width)-1U);
}
static int DriveShared(unsigned Pin) {
  const MG_FIELD *D=&MgPads[Pin].Drive; unsigned Q;
  for (Q=0;Q<MG_PINS;Q++) {
    const MG_PAD *O=&MgPads[Q];
    if (Q!=Pin && ((O->First.Width && SameDescriptor(&O->First,D)) || (O->Second.Width && SameDescriptor(&O->Second,D)) ||
        (O->Third.Width && SameDescriptor(&O->Third,D)) || (O->Input.Width && SameDescriptor(&O->Input,D)) ||
        (O->Schmitt.Width && SameDescriptor(&O->Schmitt,D)) || (O->Drive.Width && SameDescriptor(&O->Drive,D)) ||
        (O->Rsel.Width && SameDescriptor(&O->Rsel,D)) || (O->Eh.Width && SameDescriptor(&O->Eh,D)))) return 1;
  }
  return 0;
}
static void FunctionMux(void) {
  const MG_PAD *Pad=&MgPads[128]; unsigned P,N,Count,Before,F,Drive; uint32_t V;
  /* Camera MCLK: drive is changed and restored, pull disabled, input enabled. */
  Start(); SetRawField(&Pad->Drive,3); SetField(&Pad->First,1); SetField(&Pad->Input,0);
  memcpy(PadOriginal,Registers,sizeof(Registers));
  CHECK(MgConnectFunction(&Core,128,1,MgPullNone,1)==MgOk && Core.Pin[128].Kind==MG_FUNCTION_KIND);
  CHECK(ModeOf(128)==1 && RawField(&Pad->Drive)==1 && Field(&Pad->First)==0 && Field(&Pad->Second)==0);
  CHECK(Field(&Pad->Input)==1 && Core.Pin[128].SavedDrive==4 && !(Registers[0][4*4]&1U));
  CHECK(MgRead(&Core,4,0,&V)==MgOk && !(V&1U));
  Before=Writes;
  CHECK(MgWrite(&Core,4,1U,0)==MgInvalid && MgConnectFunction(&Core,128,2,MgPullNone,-1)==MgBusy);
  CHECK(MgConnect(&Core,128,1)==MgBusy && MgEnable(&Core,128,1,1)==MgUnsupported);
  CHECK(MgDisconnectInputOutput(&Core,128,0)==MgInvalid && Writes==Before);
  CHECK(MgDisconnectFunction(&Core,128)==MgOk && !Core.Pin[128].Saved && !Core.Pin[128].Kind);
  CHECK(!memcmp(Registers,PadOriginal,sizeof(Registers)));
  CHECK(MgDisconnectFunction(&Core,128)==MgInvalid);
  /* An unchanged drive request records nothing to restore. */
  CHECK(MgConnectFunction(&Core,128,1,MgPullDefault,3)==MgOk && Core.Pin[128].SavedDrive==0);
  CHECK(MgDisconnectFunction(&Core,128)==MgOk && !memcmp(Registers,PadOriginal,sizeof(Registers)));
  CHECK(MgStop(&Core)==MgOk);
  /* I2C4 SCL/SDA with the inherited pulls. */
  Start(); SetField(&MgPads[138].First,1); SetField(&MgPads[139].Second,1);
  memcpy(PadOriginal,Registers,sizeof(Registers));
  CHECK(MgConnectFunction(&Core,138,1,MgPullDefault,-1)==MgOk && MgConnectFunction(&Core,139,1,MgPullDefault,-1)==MgOk);
  CHECK(ModeOf(138)==1 && ModeOf(139)==1 && Field(&MgPads[138].First)==1 && Field(&MgPads[139].Second)==1);
  CHECK(RawField(&MgPads[138].Drive)==OriginalField(&MgPads[138].Drive) && !Core.Pin[138].SavedDrive);
  CHECK(MgDisconnectFunction(&Core,139)==MgOk && MgDisconnectFunction(&Core,138)==MgOk);
  CHECK(!memcmp(Registers,PadOriginal,sizeof(Registers)));
  CHECK(MgStop(&Core)==MgOk);
  /* Camera MCLK and camera I2C pads own their drive fields; GPIO15-22 share one. */
  CHECK(!DriveShared(126) && !DriveShared(128) && !DriveShared(129) && !DriveShared(138) && !DriveShared(139));
  CHECK(!DriveShared(146) && !DriveShared(147) && !DriveShared(134) && !DriveShared(135) && DriveShared(16));
  /* Every physical pin and function: exact restoration; shared drive refused. */
  for (P=0;P<MG_PINS;P++) {
    Start(); memcpy(PadOriginal,Registers,sizeof(Registers)); F=1+P%7;
    CHECK(MgConnectFunction(&Core,P,F,(MG_PULL)(P%4),-1)==MgOk && ModeOf(P)==F);
    CHECK(MgDisconnectFunction(&Core,P)==MgOk && !memcmp(Registers,PadOriginal,sizeof(Registers)));
    Before=Writes;
    if (!MgPads[P].Drive.Width || DriveShared(P)) {
      CHECK(MgConnectFunction(&Core,P,F,MgPullNone,(int)(P%8))==MgUnsupported && Writes==Before && !Core.Pin[P].Saved);
    } else {
      Drive=(OriginalField(&MgPads[P].Drive)+1U)%(1U<<MgPads[P].Drive.Width);
      CHECK(MgConnectFunction(&Core,P,F,MgPullNone,(int)Drive)==MgOk && RawField(&MgPads[P].Drive)==Drive);
      CHECK(Core.Pin[P].SavedDrive==OriginalField(&MgPads[P].Drive)+1U);
      CHECK(MgDisconnectFunction(&Core,P)==MgOk && !memcmp(Registers,PadOriginal,sizeof(Registers)));
    }
    CHECK(MgStop(&Core)==MgOk);
  }
  /* Validation happens before MMIO. */
  Start(); Before=Writes; Operations=0;
  CHECK(MgConnectFunction(&Core,128,0,MgPullNone,-1)==MgInvalid && MgConnectFunction(&Core,128,8,MgPullNone,-1)==MgInvalid);
  CHECK(MgConnectFunction(&Core,188,1,MgPullNone,-1)==MgInvalid && MgConnectFunction(&Core,999,1,MgPullNone,-1)==MgInvalid);
  CHECK(MgConnectFunction(&Core,128,1,(MG_PULL)4,-1)==MgInvalid && MgConnectFunction(&Core,128,1,MgPullNone,8)==MgInvalid);
  CHECK(MgConnectFunction(&Core,128,1,MgPullNone,-2)==MgInvalid && MgDisconnectFunction(&Core,188)==MgInvalid);
  CHECK(MgConnectFunction(0,128,1,MgPullNone,-1)==MgNotReady && MgDisconnectFunction(0,128)==MgInvalid);
  CHECK(Operations==0 && Writes==Before);
  /* A GPIO, interrupt, LNA or CONN owner keeps its pin. */
  CHECK(MgConnect(&Core,152,2)==MgOk && MgConnectFunction(&Core,152,1,MgPullNone,-1)==MgBusy);
  CHECK(MgDisconnectFunction(&Core,152)==MgInvalid && MgDisconnect(&Core,152,0)==MgOk);
  CHECK(MgEnable(&Core,9,1,0)==MgOk && MgConnectFunction(&Core,9,1,MgPullNone,-1)==MgBusy);
  CHECK(MgGpsLnaAcquire(&Core,25)==MgOk && MgConnectFunction(&Core,25,2,MgPullNone,-1)==MgBusy);
  CHECK(MgDisconnect(&Core,25,0)==MgOk);
  CHECK(MgConnPinsAcquire(&Core)==MgOk);
  Before=Writes; CHECK(MgConnectFunction(&Core,68,1,MgPullNone,-1)==MgBusy && MgConnectFunction(&Core,180,1,MgPullNone,-1)==MgBusy && Writes==Before);
  CHECK(MgConnPinsRelease(&Core)==MgOk && MgConnectFunction(&Core,68,1,MgPullNone,-1)==MgOk);
  CHECK(MgConnPinsAcquire(&Core)==MgBusy && MgDisconnectFunction(&Core,68)==MgOk);
  CHECK(MgStop(&Core)==MgOk);
  CHECK(MgConnectFunction(&Core,128,1,MgPullNone,-1)==MgNotReady);
  /* Failure at every connect and disconnect operation: Stop restores exactly. */
  Start(); Operations=0; CHECK(MgConnectFunction(&Core,128,1,MgPullUp,2)==MgOk); Count=Operations;
  for (N=1;N<=Count;N++) {
    Start(); memcpy(PadOriginal,Registers,sizeof(Registers)); Operations=0; FailOperation=N;
    CHECK(MgConnectFunction(&Core,128,1,MgPullUp,2)==MgIoError); FailOperation=0;
    CHECK(Core.Pin[128].Kind==0);
    CHECK(MgStop(&Core)==MgOk && !memcmp(Registers,PadOriginal,sizeof(Registers)) && !Core.Pin[128].Saved);
  }
  Start(); CHECK(MgConnectFunction(&Core,128,1,MgPullUp,2)==MgOk); Operations=0;
  CHECK(MgDisconnectFunction(&Core,128)==MgOk); Count=Operations;
  for (N=1;N<=Count;N++) {
    Start(); memcpy(PadOriginal,Registers,sizeof(Registers));
    CHECK(MgConnectFunction(&Core,128,1,MgPullUp,2)==MgOk);
    Operations=0; FailOperation=N; CHECK(MgDisconnectFunction(&Core,128)==MgIoError); FailOperation=0;
    CHECK(Core.Active && Core.Pin[128].Saved);
    CHECK(MgStop(&Core)==MgOk && !memcmp(Registers,PadOriginal,sizeof(Registers)) && !Core.Pin[128].Saved);
  }
  /* A lost mux write fails the connection. Verified restoration leaves
   * an unrelated interrupt enabled. */
  Start(); CHECK(MgEnable(&Core,0,1,1)==MgOk);
  memcpy(PadOriginal,Registers,sizeof(Registers)); Operations=0; DropGpioWrite=2;
  CHECK(MgConnectFunction(&Core,128,1,MgPullNone,1)==MgIoError && Core.Active && !Core.Pin[128].Saved);
  unsigned DropAt=DroppedGpioOperation;
  CHECK(DropAt && !memcmp(Registers,PadOriginal,sizeof(Registers)) && !(Registers[1][0x80/4]&1U));
  CHECK(MgStop(&Core)==MgOk);

  /* A failed restoration keeps its snapshot and leaves GPIO0 available. */
  Start(); CHECK(MgEnable(&Core,0,1,1)==MgOk);
  Operations=0; DropGpioWrite=2; FailOperation=DropAt+2;
  CHECK(MgConnectFunction(&Core,128,1,MgPullNone,1)==MgIoError && Core.Active && Core.Pin[128].Saved);
  CHECK(!(Registers[1][0x80/4]&1U));
  FailOperation=0;
  CHECK(MgStop(&Core)==MgOk && !Core.Pin[128].Saved);
  /* Stop restores every function pin. */
  Start(); SetRawField(&Pad->Drive,0); memcpy(PadOriginal,Registers,sizeof(Registers));
  CHECK(MgConnectFunction(&Core,128,1,MgPullNone,1)==MgOk && MgConnectFunction(&Core,126,1,MgPullNone,1)==MgOk);
  CHECK(MgConnectFunction(&Core,146,1,MgPullDefault,-1)==MgOk && MgConnectFunction(&Core,147,1,MgPullDefault,-1)==MgOk);
  CHECK(MgStop(&Core)==MgOk && !memcmp(Registers,PadOriginal,sizeof(Registers)));
  for (P=0;P<MG_PINS;P++) CHECK(!Core.Pin[P].Saved && !Core.Pin[P].Kind);
  /* Suspend keeps function pins in the context; resume restores mux and drive
   * after register loss, and a retained resume accepts them unchanged. */
  Start(); SetRawField(&Pad->Drive,3); memcpy(PadOriginal,Registers,sizeof(Registers));
  CHECK(MgConnectFunction(&Core,128,1,MgPullNone,1)==MgOk);
  CHECK(MgConnectFunction(&Core,138,1,MgPullUp,-1)==MgOk && MgConnectFunction(&Core,139,1,MgPullUp,-1)==MgOk);
  CHECK(MgSuspend(&Core)==MgOk && Core.Suspended);
  CHECK(Core.Pin[128].ContextValid && Core.Pin[128].ContextMode==1 && Core.Pin[128].ContextDrive==1);
  CHECK(Core.Pin[139].ContextValid && Core.Pin[139].ContextMode==1);
  CHECK(MgResumeRetained(&Core)==MgOk && Core.Active && ModeOf(128)==1);
  CHECK(MgSuspend(&Core)==MgOk);
  memset(Registers,0,sizeof(Registers));
  CHECK(MgResume(&Core)==MgOk && Core.Active && !Core.Suspended);
  CHECK(ModeOf(128)==1 && RawField(&Pad->Drive)==1 && Field(&Pad->Input)==1);
  CHECK(ModeOf(138)==1 && ModeOf(139)==1 && Field(&MgPads[138].First)==1 && Field(&MgPads[139].First)==1);
  CHECK(Core.Pin[128].Kind==MG_FUNCTION_KIND && Core.Pin[128].SavedDrive==4);
  CHECK(MgDisconnectFunction(&Core,128)==MgOk && RawField(&Pad->Drive)==3 && ModeOf(128)==0);
  CHECK(MgStop(&Core)==MgOk);
}
int main(void) {
  Pins(); Interrupts(); PmicInterrupts(); PmicGate(); PmicTriggerIsolation(); PmicAckFailure(); InterruptFaultIsolation(); PmicFailures(); Failures(); Pads(); SharedFields(); Power(); ResumeFailures(); WakeSuspend(); RetainedWake(); RetainedMaskRecovery(); InputInterruptSharing(); GpsLna(); FailureDoesNotMaskOthers(); Debounce(); Snapshot(); FunctionMux();
  printf("GPIO/EINT hardware: %u checks passed (188 physical GPIOs, 126 pad interrupt routes, logical PMIC EINT137 route, inherited EINT restoration, suspend/resume, pad isolation, aliases, ownership failures, EINT debounce ownership, read-only diagnostic snapshot, function-config pin muxing)\n",Checks); return 0;
}
