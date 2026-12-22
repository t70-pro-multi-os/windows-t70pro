/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "Hardware.h"
#include "PinMap.h"
#define SIGNATURE 0x4D473031U
#define GPIO 0U
#define GPS_LNA_KIND 4U
#define EINT 1U
#define IOCFG_RT 7U
#define ACK 0x040U
#define MASK 0x080U
#define MASK_SET 0x0C0U
#define MASK_CLR 0x100U
#define SENS 0x140U
#define SENS_SET 0x180U
#define SENS_CLR 0x1C0U
#define SOFT_CLR 0x280U
#define POL 0x300U
#define POL_SET 0x340U
#define POL_CLR 0x380U
#define DOMAIN 0x400U
#define DBNC_CTRL 0x500U
#define DBNC_SET 0x600U
#define DBNC_CLR 0x700U
#define RAW_STAT 0xA00U
#define DBNC_EN 0x01U
#define DBNC_RST 0x02U
static int Valid(const MG_CORE *C) { return C && C->Signature==SIGNATURE; }
static int Ready(const MG_CORE *C) { return Valid(C) && C->Active; }
uint32_t MgValidMask(unsigned Bank) { return Bank>=MG_BANKS?0:Bank==5?0x1FFFFFFFU:UINT32_MAX; }
static uint32_t IrqMask(unsigned Bank) { return Bank<3?UINT32_MAX:Bank==3?0x3FFFFFFFU:0; }
static MG_STATUS Read(MG_CORE *C,unsigned Space,unsigned Offset,uint32_t *Value) {
  if (Space>=MG_SPACES || (Offset&3U) || Offset>MG_MMIO_LENGTH-4) return MgInvalid;
  return C->Io.Read(C->Io.Context,Space,Offset,Value);
}
static MG_STATUS Write(MG_CORE *C,unsigned Space,unsigned Offset,uint32_t Value) {
  if (Space>=MG_SPACES || (Offset&3U) || Offset>MG_MMIO_LENGTH-4) return MgInvalid;
  return C->Io.Write(C->Io.Context,Space,Offset,Value);
}
/* mtk-eint.c mask, unmask, ack, soft_clr and set_type: one write each. */
static MG_STATUS BankWrite(MG_CORE *C,unsigned Register,unsigned Bank,uint32_t Bits) {
  return Write(C,EINT,Register+Bank*4,Bits);
}
/* Trigger of an owned, masked line in MgResume. D3 keeps the registers:
 * nothing changes and an edge latched meanwhile is delivered. A firmware boot
 * (S4, fast startup) resets them, and writing them back may latch an edge,
 * which ACK drops as in MgConfigureInterrupt. SOFT_CLR removes a soft trigger
 * of that firmware, which ACK leaves (MgEnableEx); nothing here sets one. */
static MG_STATUS RestoreTrigger(MG_CORE *C,unsigned Port,uint32_t Bit,unsigned Level,unsigned High) {
  uint32_t Sensitivity,Polarity; MG_STATUS S=Read(C,EINT,SENS+Port*4U,&Sensitivity);
  if (S==MgOk) S=Read(C,EINT,POL+Port*4U,&Polarity);
  if (S==MgOk) S=BankWrite(C,SOFT_CLR,Port,Bit);
  if (S!=MgOk || (!!(Sensitivity&Bit)==Level && !!(Polarity&Bit)==High)) return S;
  S=BankWrite(C,High?POL_SET:POL_CLR,Port,Bit);
  if (S==MgOk) S=BankWrite(C,Level?SENS_SET:SENS_CLR,Port,Bit);
  return S==MgOk?BankWrite(C,ACK,Port,Bit):S;
}
/* GpioClx emulates debouncing for this controller (EmulateDebouncing) and
 * runs ActiveBoth lines as level interrupts with a flipped polarity. The
 * MediaTek EINT debouncer acts on level lines only, and stock resets it after
 * every interrupt it delivers; nothing here does. An owned line therefore
 * never also passes through the hardware debouncer: enable saves the
 * inherited byte of EINT0..31 and clears it, Restore puts it back. */
static unsigned DebounceOffset(unsigned Pin) { return (Pin/4U)*4U; }
static unsigned DebounceShift(unsigned Pin) { return (Pin%4U)*8U; }
static MG_STATUS DebounceSave(MG_CORE *C,unsigned Pin) {
  uint32_t V; MG_STATUS S;
  C->Pin[Pin].Debounce=0; C->Pin[Pin].DebounceSaved=0;
  if (Pin>=MG_DEBOUNCE_EINTS) return MgOk;
  S=Read(C,EINT,DBNC_CTRL+DebounceOffset(Pin),&V); if (S!=MgOk) return S;
  C->Pin[Pin].Debounce=(uint8_t)(V>>DebounceShift(Pin)); C->Pin[Pin].DebounceSaved=1;
  return MgOk;
}
static MG_STATUS DebounceOff(MG_CORE *C,unsigned Pin) {
  return Pin>=MG_DEBOUNCE_EINTS?MgOk:
      Write(C,EINT,DBNC_CLR+DebounceOffset(Pin),0xFFU<<DebounceShift(Pin));
}
static MG_STATUS DebounceRestore(MG_CORE *C,unsigned Pin) {
  MG_PIN *P=&C->Pin[Pin]; unsigned Shift=DebounceShift(Pin); MG_STATUS S=MgOk;
  if (!P->DebounceSaved) return MgOk;
  if (P->Debounce) {
    S=Write(C,EINT,DBNC_CLR+DebounceOffset(Pin),0xFFU<<Shift);
    /* As stock: program the setting together with a debouncer reset. */
    if (S==MgOk)
      S=Write(C,EINT,DBNC_SET+DebounceOffset(Pin),
              (uint32_t)((P->Debounce&~DBNC_RST)|((P->Debounce&DBNC_EN)?DBNC_RST:0U))<<Shift);
  }
  if (S==MgOk) { P->Debounce=0; P->DebounceSaved=0; }
  return S;
}
/* EINT137 is the PMIC parent: no pad, always an active-high level line. */
static MG_STATUS PmicWrite(MG_CORE *C,unsigned Register) {
  return BankWrite(C,Register,MG_PMIC_EINT_BANK,MG_PMIC_EINT_BIT);
}
static MG_STATUS PmicTrigger(MG_CORE *C) {
  MG_STATUS S=PmicWrite(C,POL_SET);
  return S==MgOk?PmicWrite(C,SENS_SET):S;
}
/* Leaves the line masked: nothing serves it any more. */
static MG_STATUS PmicRestore(MG_CORE *C) {
  MG_VIRTUAL_IRQ *P=&C->PmicInterrupt; MG_STATUS S;
  S=PmicWrite(C,MASK_SET);
  if (S==MgOk) S=PmicWrite(C,ACK);
  if (S==MgOk) S=PmicWrite(C,P->Polarity?POL_SET:POL_CLR);
  if (S==MgOk) S=PmicWrite(C,P->Sensitivity?SENS_SET:SENS_CLR);
  if (S==MgOk) P->Saved=P->FrameworkMasked=P->Quarantined=0;
  return S;
}
static MG_STATUS PmicEnable(MG_CORE *C,MG_PULL Pull) {
  MG_VIRTUAL_IRQ *P=&C->PmicInterrupt; uint32_t Sensitivity,Polarity; MG_STATUS S;
  if (Pull!=MgPullDefault) return MgUnsupported;
  if (P->Saved) return MgBusy;
  S=Read(C,EINT,SENS+MG_PMIC_EINT_BANK*4U,&Sensitivity); if (S!=MgOk) return S;
  S=Read(C,EINT,POL+MG_PMIC_EINT_BANK*4U,&Polarity); if (S!=MgOk) return S;
  P->Sensitivity=(uint8_t)!!(Sensitivity&MG_PMIC_EINT_BIT);
  P->Polarity=(uint8_t)!!(Polarity&MG_PMIC_EINT_BIT);
  P->FrameworkMasked=P->Quarantined=0; P->Saved=1;
  S=PmicWrite(C,MASK_SET);
  /* ACK does not clear a firmware soft trigger, SOFT_CLR does. */
  if (S==MgOk) S=PmicWrite(C,SOFT_CLR);
  if (S==MgOk) S=PmicTrigger(C);
  if (S==MgOk) S=PmicWrite(C,ACK);
  if (S==MgOk) S=PmicWrite(C,MASK_CLR);
  if (S!=MgOk) (void)PmicRestore(C);
  return S;
}
static MG_STATUS Mode(MG_CORE *C,unsigned Pin,unsigned Value) {
  /* The bit above each 3-bit mode field enables its atomic masked write. */
  unsigned Offset=0x300U+(Pin/8U)*16U,Shift=(Pin%8U)*4U; uint32_t V;
  MG_STATUS S=Write(C,GPIO,Offset+12U,(8U|Value)<<Shift);
  if (S==MgOk) S=Read(C,GPIO,Offset,&V);
  return S!=MgOk?S:((V>>Shift)&7U)==Value?MgOk:MgIoError;
}
static MG_STATUS Direction(MG_CORE *C,unsigned Pin,unsigned Output) {
  unsigned Offset=(Pin/32U)*16U,Shift=Pin%32U; uint32_t V;
  MG_STATUS S=Write(C,GPIO,Offset+(Output?4U:8U),1U<<Shift);
  if (S==MgOk) S=Read(C,GPIO,Offset,&V);
  return S!=MgOk?S:((V>>Shift)&1U)==Output?MgOk:MgIoError;
}
static MG_STATUS Output(MG_CORE *C,unsigned Pin,unsigned Value) {
  unsigned Offset=0x100U+(Pin/32U)*16U,Shift=Pin%32U; uint32_t V;
  MG_STATUS S=Write(C,GPIO,Offset+(Value?4U:8U),1U<<Shift);
  if (S==MgOk) S=Read(C,GPIO,Offset,&V);
  return S!=MgOk?S:((V>>Shift)&1U)==Value?MgOk:MgIoError;
}
/* The board DT assigns these active-high switch controls to ACCDET.
 * Only take GPIO-mode pads. Keep the switch isolated (both outputs low)
 * across detach instead of restoring a potentially connected boot route.
 * The caller holds the configuration and bank 1 interrupt locks. */
#define HS_LR 46U
#define HS_MIC 47U
MG_STATUS MgHeadsetEnd(MG_CORE *C) {
  if (!Valid(C) || C->Suspended) return MgNotReady;
  if (C->Pin[HS_LR].Kind!=MG_HEADSET_KIND || C->Pin[HS_MIC].Kind!=MG_HEADSET_KIND) return MgInvalid;
  MG_STATUS L=Output(C,HS_LR,0);
  MG_STATUS M=Output(C,HS_MIC,0);
  if (L!=MgOk || M!=MgOk) return L!=MgOk?L:M;
  C->Pin[HS_LR].Kind=C->Pin[HS_MIC].Kind=0;
  return MgOk;
}
MG_STATUS MgHeadsetBegin(MG_CORE *C) {
  uint32_t M;
  if (!Ready(C)) return MgNotReady;
  for (unsigned N=HS_LR;N<=HS_MIC;N++)
    if (C->Pin[N].Kind || C->Pin[N].Saved || MgConnPinsOwns(C,N) ||
        (C->Owned[1]&(1U<<(N-32)))) return MgBusy;
  MG_STATUS S=Read(C,GPIO,0x350U,&M);
  if (S!=MgOk) return S;
  if (M&0x77000000U) return MgBusy;
  C->Pin[HS_LR].Kind=C->Pin[HS_MIC].Kind=MG_HEADSET_KIND;
  S=Output(C,HS_LR,0);
  if (S==MgOk) S=Output(C,HS_MIC,0);
  if (S==MgOk) S=Direction(C,HS_MIC,1);
  if (S==MgOk) S=Direction(C,HS_LR,1);
  if (S==MgOk) S=Output(C,HS_LR,1);
  if (S!=MgOk) (void)MgHeadsetEnd(C);
  return S;
}
MG_STATUS MgHeadsetMic(MG_CORE *C,unsigned Swap) {
  if (!Ready(C)) return MgNotReady;
  if (Swap>1 || C->Pin[HS_LR].Kind!=MG_HEADSET_KIND ||
      C->Pin[HS_MIC].Kind!=MG_HEADSET_KIND) return MgInvalid;
  return Output(C,HS_MIC,Swap);
}
/* SET/CLR aliases preserve unrelated IOCFG bits. Schmitt fields are shared
 * descriptors and are tracked with one baseline and a compatible-user count. */
static uint32_t FieldMask(const MG_FIELD *F) {
  if (!F || !F->Width || F->Width>8 || F->Bit+F->Width>32) return 0;
  return ((1U<<F->Width)-1U)<<F->Bit;
}
static MG_STATUS FieldRead(MG_CORE *C,const MG_FIELD *F,uint8_t *Value) {
  uint32_t V,Mask=FieldMask(F); MG_STATUS S;
  if (!Mask || !Value) return MgInvalid;
  S=Read(C,F->Space,F->Offset,&V);
  if (S==MgOk) *Value=(uint8_t)((V>>F->Bit)&((1U<<F->Width)-1U));
  return S;
}
static MG_STATUS FieldWrite(MG_CORE *C,const MG_FIELD *F,unsigned Value) {
  uint32_t Mask=FieldMask(F),Set,Clear; uint8_t ReadBack=0; MG_STATUS S;
  if (!Mask || Value>=(1U<<F->Width)) return MgInvalid;
  S=FieldRead(C,F,&ReadBack);
  if (S!=MgOk || ReadBack==Value) return S;
  Set=Value<<F->Bit; Clear=Mask&~Set;
  /* Match stock mtk_hw_set_value_race_free: assert set bits, then clear bits. */
  S=Set?Write(C,F->Space,F->Offset+4U,Set):MgOk;
  if (S==MgOk && Clear) S=Write(C,F->Space,F->Offset+8U,Clear);
  if (S==MgOk) S=FieldRead(C,F,&ReadBack);
  return S!=MgOk?S:ReadBack==Value?MgOk:MgIoError;
}
static int SameField(const MG_FIELD *A,const MG_FIELD *B) {
  return A->Offset==B->Offset && A->Space==B->Space &&
      A->Bit==B->Bit && A->Width==B->Width;
}
static int SharedFind(const MG_CORE *C,const MG_FIELD *F) {
  unsigned I;
  for (I=0;I<MG_PINS;I++)
    if (C->Shared[I].Valid && SameField(&C->Shared[I].Field,F)) return (int)I;
  return -1;
}
static int PadUses(const MG_PAD *P,const MG_FIELD *F) {
  return (P->First.Width && SameField(&P->First,F)) ||
      (P->Second.Width && SameField(&P->Second,F)) ||
      (P->Third.Width && SameField(&P->Third,F)) ||
      (P->Input.Width && SameField(&P->Input,F)) ||
      (P->Schmitt.Width && SameField(&P->Schmitt,F)) ||
      (P->Drive.Width && SameField(&P->Drive,F)) ||
      (P->Rsel.Width && SameField(&P->Rsel,F)) ||
      (P->Eh.Width && SameField(&P->Eh,F));
}
static MG_STATUS PinModeRead(MG_CORE *C,unsigned Pin,uint8_t *Value) {
  uint32_t V; MG_STATUS S=Read(C,GPIO,0x300U+(Pin/8U)*16U,&V);
  if (S==MgOk) *Value=(uint8_t)((V>>((Pin%8U)*4U))&7U);
  return S;
}
/* A pad field may be shared with a pin outside this driver's current set.
 * Do not change it while such a pin is muxed to a peripheral. GpioClx-owned
 * siblings are tracked here and may share only the same captured raw value. */
static MG_STATUS FieldConsumersSafe(MG_CORE *C,unsigned Pin,const MG_FIELD *F,int CheckBaseline) {
  unsigned Q; uint8_t M; MG_STATUS S;
  /* This driver owns the mux of a function pin; only its siblings matter. */
  if (C->Pin[Pin].Kind!=MG_FUNCTION_KIND) {
    if (CheckBaseline && C->Pin[Pin].Saved && C->Pin[Pin].Mode!=0) return MgBusy;
    S=PinModeRead(C,Pin,&M); if (S!=MgOk) return S;
    if (M!=0) return MgBusy;
  }
  for (Q=0;Q<MG_PINS;Q++) if (Q!=Pin && PadUses(&MgPads[Q],F)) {
    if (C->Pin[Q].Saved && CheckBaseline && C->Pin[Q].Mode!=0) return MgBusy;
    S=PinModeRead(C,Q,&M); if (S!=MgOk) return S;
    if (M!=0) return MgBusy;
  }
  return MgOk;
}
static MG_STATUS FieldWriteGuarded(MG_CORE *C,unsigned Pin,const MG_FIELD *F,unsigned Value) {
  uint8_t Current; MG_STATUS S=FieldRead(C,F,&Current);
  if (S!=MgOk || Current==Value) return S;
  S=FieldConsumersSafe(C,Pin,F,0);
  return S==MgOk?FieldWrite(C,F,Value):S;
}
/* Stock mtk_xt_set_gpio_as_eint enables SMT unconditionally, although
 * GPIO0-7 and other groups share one bit with pins on other functions.
 * Enabling Schmitt input never drives a pad, so do the same; only clearing
 * a shared SMT bit still requires every other consumer to be a GPIO. */
static MG_STATUS SharedWrite(MG_CORE *C,unsigned Pin,const MG_FIELD *F,unsigned Value) {
  return Value==1U?FieldWrite(C,F,Value):FieldWriteGuarded(C,Pin,F,Value);
}
static MG_STATUS SharedCanAcquire(const MG_CORE *C,unsigned Pin,unsigned Target) {
  const MG_FIELD *F=&MgPads[Pin].Schmitt; int I=SharedFind(C,F);
  if (!FieldMask(F)) return MgInvalid;
  return I>=0 && C->Shared[I].Target!=Target?MgBusy:MgOk;
}
static MG_STATUS SharedAcquire(MG_CORE *C,unsigned Pin,unsigned Target) {
  MG_PIN *P=&C->Pin[Pin]; const MG_FIELD *F=&MgPads[Pin].Schmitt;
  int Found=SharedFind(C,F); unsigned I; uint8_t Baseline; MG_STATUS S;
  if (Found>=0) {
    MG_SHARED_FIELD *Shared=&C->Shared[Found];
    if (Shared->Target!=Target || Shared->Users==UINT8_MAX) return MgBusy;
    if (Shared->Baseline!=Target && Target!=1U) {
      S=FieldConsumersSafe(C,Pin,F,1); if (S!=MgOk) return S;
    }
    Shared->Users++; P->SharedIndex=(uint8_t)(Found+1); P->SharedTarget=(uint8_t)Target;
    return MgOk;
  }
  for (I=0;I<MG_PINS;I++) if (!C->Shared[I].Valid) break;
  if (I==MG_PINS) return MgBusy;
  S=FieldRead(C,F,&Baseline); if (S!=MgOk) return S;
  if (Baseline!=Target && Target!=1U) {
    S=FieldConsumersSafe(C,Pin,F,1); if (S!=MgOk) return S;
  }
  C->Shared[I].Field=*F; C->Shared[I].Baseline=Baseline;
  C->Shared[I].Target=(uint8_t)Target; C->Shared[I].Users=1; C->Shared[I].Valid=1;
  C->SharedCount++; P->SharedIndex=(uint8_t)(I+1); P->SharedTarget=(uint8_t)Target;
  return Baseline==Target?MgOk:SharedWrite(C,Pin,F,Target);
}
static MG_STATUS SharedRelease(MG_CORE *C,unsigned Pin,int Preserve) {
  MG_PIN *P=&C->Pin[Pin]; unsigned I; MG_SHARED_FIELD *Shared; MG_STATUS S;
  if (!P->SharedIndex) return MgOk;
  I=(unsigned)P->SharedIndex-1U;
  if (I>=MG_PINS || !C->Shared[I].Valid || !C->Shared[I].Users) return MgInvalid;
  Shared=&C->Shared[I];
  if (Shared->Users>1) {
    Shared->Users--; P->SharedIndex=0; P->SharedTarget=0; return MgOk;
  }
  if (!Preserve) {
    S=FieldWriteGuarded(C,Pin,&Shared->Field,Shared->Baseline);
    /* A sibling now uses another function: leave SMT enabled, as stock does. */
    if (S==MgBusy && Shared->Target==1U) S=MgOk;
    if (S!=MgOk) return S;
  }
  Shared->Valid=0; Shared->Users=0; P->SharedIndex=0; P->SharedTarget=0;
  if (C->SharedCount) C->SharedCount--;
  return MgOk;
}
static MG_STATUS PadRead(MG_CORE *C,unsigned Pin,uint8_t *Value) {
  const MG_PAD *P=&MgPads[Pin]; uint8_t A=0,B=0,R=0,I=0; MG_STATUS S;
  S=FieldRead(C,&P->First,&A);
  if (S==MgOk) S=FieldRead(C,&P->Second,&B);
  if (S==MgOk && P->Type==4) S=FieldRead(C,&P->Third,&R);
  if (S==MgOk) S=FieldRead(C,&P->Input,&I);
  if (S==MgOk) *Value=(uint8_t)(A|(B<<1)|(R<<2)|(I<<3));
  return S;
}
static MG_STATUS PadPull(MG_CORE *C,unsigned Pin,unsigned A,unsigned B,unsigned R) {
  const MG_PAD *P=&MgPads[Pin]; MG_STATUS S;
  /* Break before make: never briefly enable opposite pulls together or
   * change PUPD direction while R0/R1 are still sourcing a pull. */
  if (P->Type==4) {
    S=FieldWrite(C,&P->Second,0);
    if (S==MgOk) S=FieldWrite(C,&P->Third,0);
    if (S==MgOk) S=FieldWrite(C,&P->First,A);
    if (S==MgOk && B) S=FieldWrite(C,&P->Second,1);
    if (S==MgOk && R) S=FieldWrite(C,&P->Third,1);
  } else {
    S=FieldWrite(C,&P->First,0);
    if (S==MgOk) S=FieldWrite(C,&P->Second,0);
    if (S==MgOk && A) S=FieldWrite(C,&P->First,1);
    if (S==MgOk && B) S=FieldWrite(C,&P->Second,1);
  }
  return S;
}
static MG_STATUS PadConfigure(MG_CORE *C,unsigned Pin,int Input,MG_PULL Pull) {
  const MG_PAD *P=&MgPads[Pin]; MG_STATUS S=MgOk; unsigned A,B,R;
  if (Input) S=FieldWrite(C,&P->Input,1);
  if (S!=MgOk || Pull==MgPullDefault) return S;
  A=Pull==MgPullUp; B=Pull==MgPullDown; R=0;
  if (P->Type==4) {
    A=Pull!=MgPullUp; B=(C->Pin[Pin].Pad>>1)&1U; R=(C->Pin[Pin].Pad>>2)&1U;
    /* Retain the inherited R1/R0 strength when it is enabled. If disabled,
     * R1:R0=01 is the stock driver's explicit basic enabled selection.
     * No resistance in ohms is claimed or RSEL strength changed. */
    if (Pull==MgPullNone) B=R=0;
    else if (!(B|R)) B=1;
  }
  return PadPull(C,Pin,A,B,R);
}
static MG_STATUS PadRestore(MG_CORE *C,unsigned Pin) {
  unsigned V=C->Pin[Pin].Pad;
  MG_STATUS S=PadPull(C,Pin,V&1U,(V>>1)&1U,(V>>2)&1U);
  if (S==MgOk) S=FieldWrite(C,&MgPads[Pin].Input,(V>>3)&1U);
  return S;
}
static MG_STATUS Save(MG_CORE *C,unsigned Pin) {
  uint32_t M,D,O; MG_STATUS S; MG_PIN *P=&C->Pin[Pin];
  if (P->Saved || P->Kind) return MgBusy;
  S=Read(C,GPIO,0x300U+(Pin/8U)*16U,&M); if (S!=MgOk) return S;
  S=Read(C,GPIO,(Pin/32U)*16U,&D); if (S!=MgOk) return S;
  S=Read(C,GPIO,0x100U+(Pin/32U)*16U,&O); if (S!=MgOk) return S;
  S=PadRead(C,Pin,&P->Pad); if (S!=MgOk) return S;
  P->Mode=(uint8_t)((M>>((Pin%8U)*4U))&7U);
  P->Direction=(uint8_t)((D>>(Pin%32U))&1U);
  P->Output=(uint8_t)((O>>(Pin%32U))&1U);
  P->Saved=1; P->SharedIndex=0; P->SharedTarget=0; P->SavedDrive=0;
  return MgOk;
}
static MG_STATUS ContextFieldRead(MG_CORE *C,const MG_FIELD *F,uint8_t *Value) {
  if (!F->Width) { *Value=0; return MgOk; }
  return FieldRead(C,F,Value);
}
static MG_STATUS SaveContext(MG_CORE *C,unsigned Pin) {
  const MG_PAD *Pad=&MgPads[Pin]; MG_PIN *P=&C->Pin[Pin];
  uint32_t V,Bit=1U<<(Pin%32U); unsigned Bank=Pin/32U; MG_STATUS S;
  S=PinModeRead(C,Pin,&P->ContextMode); if (S!=MgOk) return S;
  S=Read(C,GPIO,Bank*16U,&V); if (S!=MgOk) return S;
  P->ContextDirection=(uint8_t)!!(V&Bit);
  S=Read(C,GPIO,0x100U+Bank*16U,&V); if (S!=MgOk) return S;
  P->ContextOutput=(uint8_t)!!(V&Bit);
  S=PadRead(C,Pin,&P->ContextPad); if (S!=MgOk) return S;
  S=ContextFieldRead(C,&Pad->Schmitt,&P->ContextSchmitt); if (S!=MgOk) return S;
  S=ContextFieldRead(C,&Pad->Drive,&P->ContextDrive); if (S!=MgOk) return S;
  S=ContextFieldRead(C,&Pad->Rsel,&P->ContextRsel); if (S!=MgOk) return S;
  S=ContextFieldRead(C,&Pad->Eh,&P->ContextEh); if (S!=MgOk || P->Kind!=3) return S;
  S=Read(C,EINT,SENS+Bank*4U,&V); if (S!=MgOk) return S;
  P->ContextSensitivity=(uint8_t)!!(V&Bit);
  S=Read(C,EINT,POL+Bank*4U,&V);
  P->ContextPolarity=(uint8_t)!!(V&Bit);
  return S;
}
static MG_STATUS ContextFieldWrite(MG_CORE *C,const MG_FIELD *F,unsigned Value) {
  return F->Width?FieldWrite(C,F,Value):MgOk;
}
/* D3 keeps the GPIO domain, but S4 and fast startup reach this point through
 * firmware with fresh registers. Pad fields are written only when they differ,
 * then latch, direction and mux in this order, so a retained output is never
 * disturbed and a lost one never drives a stale level. */
static MG_STATUS RestoreContext(MG_CORE *C,unsigned Pin) {
  const MG_PAD *Pad=&MgPads[Pin]; const MG_PIN *P=&C->Pin[Pin];
  uint32_t Bit=1U<<(Pin%32U); unsigned Bank=Pin/32U,V=P->ContextPad; uint8_t Live;
  MG_STATUS S=PadRead(C,Pin,&Live);
  if (S==MgOk && ((Live^V)&7U)) S=PadPull(C,Pin,V&1U,(V>>1)&1U,(V>>2)&1U);
  if (S==MgOk) S=FieldWrite(C,&Pad->Input,(V>>3)&1U);
  if (S==MgOk) S=ContextFieldWrite(C,&Pad->Schmitt,P->ContextSchmitt);
  if (S==MgOk) S=ContextFieldWrite(C,&Pad->Drive,P->ContextDrive);
  if (S==MgOk) S=ContextFieldWrite(C,&Pad->Rsel,P->ContextRsel);
  if (S==MgOk) S=ContextFieldWrite(C,&Pad->Eh,P->ContextEh);
  if (S==MgOk) S=Output(C,Pin,P->ContextOutput);
  if (S==MgOk) S=Direction(C,Pin,P->ContextDirection);
  if (S==MgOk) S=Mode(C,Pin,P->ContextMode);
  if (S!=MgOk || P->Kind!=3) return S;
  S=RestoreTrigger(C,Bank,Bit,P->ContextSensitivity,P->ContextPolarity);
  return S==MgOk?DebounceOff(C,Pin):S;
}
static MG_STATUS Restore(MG_CORE *C,unsigned Pin) {
  MG_PIN *P=&C->Pin[Pin]; MG_STATUS S,T;
  if (!P->Saved) return MgOk;
  S=MgOk;
  if (P->IrqSaved) {
    uint32_t Bit=1U<<(Pin%32U); unsigned B=Pin/32U;
    S=BankWrite(C,P->Polarity?POL_SET:POL_CLR,B,Bit);
    T=BankWrite(C,P->Sensitivity?SENS_SET:SENS_CLR,B,Bit); if (S==MgOk) S=T;
    T=DebounceRestore(C,Pin); if (S==MgOk) S=T;
  }
  T=Direction(C,Pin,0); if (T!=MgOk) return S==MgOk?T:S;
  /* Disconnect the DSP mux before releasing a possibly shared pad field. */
  if (P->Kind==GPS_LNA_KIND) {
    T=Mode(C,Pin,0); if (T!=MgOk) return S==MgOk?T:S;
  }
  T=PadRestore(C,Pin); if (T!=MgOk) return S==MgOk?T:S;
  if (P->SavedDrive) {
    T=FieldWrite(C,&MgPads[Pin].Drive,P->SavedDrive-1U); if (T!=MgOk) return S==MgOk?T:S;
    P->SavedDrive=0;
  }
  T=Output(C,Pin,P->Output); if (S==MgOk) S=T;
  if (S==MgOk) S=SharedRelease(C,Pin,0);
  T=Mode(C,Pin,P->Mode); if (S==MgOk) S=T;
  /* Do not drive the pin after a failed data/mux restoration. */
  if (S==MgOk) S=Direction(C,Pin,P->Direction);
  if (S==MgOk) {
    P->Saved=0; P->Kind=0; P->IrqSaved=0; P->IoAlias=0; P->Pull=0;
    P->Debounce=P->DebounceSaved=0;
  }
  return S;
}
MG_STATUS MgInitialize(MG_CORE *C,const MG_IO *Io) {
  unsigned I;
  if (!C || !Io || !Io->Read || !Io->Write) return MgInvalid;
  C->Io=*Io; C->Active=0; C->Suspended=0; C->SharedCount=0;
  C->ConnPinsOwned=0;
  for (I=0;I<MG_BANKS;I++) C->Owned[I]=0;
  for (I=0;I<MG_PINS;I++) {
    C->Pin[I]=(MG_PIN){0};
    C->Shared[I].Valid=C->Shared[I].Users=0;
  }
  C->PmicInterrupt.Saved=C->PmicInterrupt.FrameworkMasked=C->PmicInterrupt.Quarantined=0;
  C->Signature=SIGNATURE; return MgOk;
}
/* Known initial state for CLIENT_StartController. mtk_eint_hw_init assigns the
 * AP domain (DOM_EN); do so for GPIO EINT0..125 and the EINT137 PMIC route.
 * GSIV 276 is the level parent of every AP-domain line, and a line nobody
 * requested gets masked by handle_level_irq in stock, so mask them all first,
 * the unused EINT126..159 included. Lines of another domain stay untouched. */
static MG_STATUS PrepareEint(MG_CORE *C) {
  unsigned B; uint32_t Domain; MG_STATUS S;
  for (B=0;B<MG_EINT_BANKS;B++) {
    uint32_t Lines=B==MG_PMIC_EINT_BANK?MG_PMIC_EINT_BIT:IrqMask(B);
    S=Read(C,EINT,DOMAIN+B*4U,&Domain); if (S!=MgOk) return S;
    S=BankWrite(C,MASK_SET,B,Domain|Lines); if (S!=MgOk) return S;
    if ((Domain&Lines)==Lines) continue;
    S=Write(C,EINT,DOMAIN+B*4U,Domain|Lines); if (S!=MgOk) return S;
  }
  return MgOk;
}
MG_STATUS MgStart(MG_CORE *C) {
  unsigned B,I; MG_STATUS S;
  if (!Valid(C)) return MgInvalid;
  if (C->Active || C->Suspended || C->SharedCount || C->PmicInterrupt.Saved || C->ConnPinsOwned)
    return MgBusy;
  for (I=0;I<MG_PINS;I++) if (C->Pin[I].Saved) return MgBusy;
  for (B=0;B<MG_BANKS;B++) if (C->Owned[B]) return MgBusy;
  S=PrepareEint(C);
  if (S==MgOk) C->Active=1;
  return S;
}
MG_STATUS MgGpsLnaAcquire(MG_CORE *C,unsigned Pin) {
  uint8_t Schmitt; MG_STATUS S,T;
  if (!Ready(C)) return MgNotReady;
  if (Pin!=25 && Pin!=26) return MgInvalid;
  if (C->Pin[Pin].Saved || C->Pin[Pin].Kind) return MgBusy;
  S=FieldRead(C,&MgPads[Pin].Schmitt,&Schmitt); if (S!=MgOk) return S;
  S=SharedCanAcquire(C,Pin,Schmitt); if (S!=MgOk) return S;
  S=Save(C,Pin); if (S!=MgOk) return S;
  C->Pin[Pin].Kind=GPS_LNA_KIND;
  /* Keep the inherited Schmitt value while the DSP owns this pin. */
  S=SharedAcquire(C,Pin,Schmitt);
  if (S==MgBusy) {
    T=Restore(C,Pin); return T==MgOk?MgBusy:T;
  }
  return S;
}
MG_STATUS MgGpsLnaSet(MG_CORE *C,unsigned Pin,MG_GPS_LNA_STATE State) {
  MG_STATUS S;
  if (!Ready(C)) return MgNotReady;
  if ((Pin!=25 && Pin!=26) || (unsigned)State>MgGpsLnaOn) return MgInvalid;
  if (!C->Pin[Pin].Saved || C->Pin[Pin].Kind!=GPS_LNA_KIND) return MgInvalid;
  /* Preload the latch while GPIO is input; never drive an old GPIO value when
   * leaving DSP mode. All three registers are read back by the helpers. */
  S=Direction(C,Pin,0);
  if (State==MgGpsLnaDsp) {
    if (S==MgOk) S=Mode(C,Pin,2);
  } else {
    if (S==MgOk) S=Output(C,Pin,State==MgGpsLnaOn);
    if (S==MgOk) S=Mode(C,Pin,0);
    if (S==MgOk) S=Direction(C,Pin,1);
  }
  return S;
}
/* MtkConnBoot and MtkConnRails use these stock mux, drive and output fields.
 * Keep the GPIO aliases for DIR/DOUT, which also serve other pins at DIRQL. */
static const struct {
  unsigned Space, Offset;
  uint32_t Mask, Target, Alternate;
  int AtomicBit;
} ConnPinFields[MG_CONN_PIN_FIELDS] = {
  {GPIO,     0x380U, 0x000f0000U, 0,           0, 0},
  {GPIO,     0x020U, 0x00000010U, 0x10U,       0, 1},
  {GPIO,     0x120U, 0x00000010U, 0x10U,       0, 1},
  {GPIO,     0x460U, 0x77777770U, 0x11111110U, 0x11111110U, 0},
  {GPIO,     0x470U, 0x00000077U, 0x11U,       0x01U, 0},
  {IOCFG_RT, 0x010U, 0x3ffffff8U, 0x1209U<<3,  0x1209U<<3, 0},
  {GPIO,     0x050U, 0x02000000U, 0x02000000U, 0, 1},
  {GPIO,     0x150U, 0x02000000U, 0x02000000U, 0, 1}
};
static int IsConnPin(unsigned Pin) {
  return Pin==68U || (Pin>=177U && Pin<=185U);
}
int MgConnPinsOwns(const MG_CORE *C,unsigned Pin) {
  return C->ConnPinsOwned && IsConnPin(Pin);
}
MG_STATUS MgConnPinsAcquire(MG_CORE *C) {
  if (!Ready(C)) return MgNotReady;
  if (C->ConnPinsOwned) return MgBusy;
  for (unsigned Pin=68;Pin<=185;Pin++) {
    if (IsConnPin(Pin) && (C->Pin[Pin].Saved || C->Pin[Pin].Kind)) return MgBusy;
  }
  for (unsigned I=0;I<MG_CONN_PIN_FIELDS;I++) {
    uint32_t Live;
    MG_STATUS S=Read(C,ConnPinFields[I].Space,ConnPinFields[I].Offset,&Live);
    if (S!=MgOk) return S;
    C->ConnPinBaseline[I]=Live&ConnPinFields[I].Mask;
  }
  C->ConnPinsOwned=1;
  return MgOk;
}
MG_STATUS MgConnPinsRead(MG_CORE *C,unsigned Space,unsigned Offset,uint32_t *Value) {
  if (!Value) return MgInvalid;
  if (!Valid(C) || !C->ConnPinsOwned) return MgNotReady;
  for (unsigned I=0;I<MG_CONN_PIN_FIELDS;I++) {
    if (ConnPinFields[I].Space==Space && ConnPinFields[I].Offset==Offset) {
      uint32_t Live;
      MG_STATUS S=Read(C,Space,Offset,&Live);
      if (S==MgOk) *Value=Live&ConnPinFields[I].Mask;
      return S;
    }
  }
  return MgInvalid;
}
static MG_STATUS ConnPinSet(MG_CORE *C,unsigned I,uint32_t Value) {
  unsigned Space=ConnPinFields[I].Space,Register=ConnPinFields[I].Offset;
  uint32_t Mask=ConnPinFields[I].Mask,Live;
  MG_STATUS S=Read(C,Space,Register,&Live);
  if (S!=MgOk || (Live&Mask)==Value) return S;
  if (ConnPinFields[I].AtomicBit)
    S=Write(C,Space,Register+(Value?4U:8U),Mask);
  else
    S=Write(C,Space,Register,(Live&~Mask)|Value);
  if (S==MgOk) S=Read(C,Space,Register,&Live);
  return S!=MgOk?S:(Live&Mask)==Value?MgOk:MgIoError;
}
MG_STATUS MgConnPinsWrite(MG_CORE *C,unsigned Space,unsigned Offset,uint32_t Value) {
  if (!Valid(C) || !C->ConnPinsOwned) return MgNotReady;
  for (unsigned I=0;I<MG_CONN_PIN_FIELDS;I++) {
    unsigned Register=ConnPinFields[I].Offset;
    uint32_t Mask=ConnPinFields[I].Mask;
    if (ConnPinFields[I].Space!=Space) continue;
    if (Offset!=Register) {
      if (!ConnPinFields[I].AtomicBit || (Offset!=Register+4U && Offset!=Register+8U))
        continue;
      if (Value!=Mask) return MgInvalid;
      Value=Offset==Register+4U?Mask:0;
    }
    if (Value!=C->ConnPinBaseline[I]) {
      if (Value!=ConnPinFields[I].Target && Value!=ConnPinFields[I].Alternate)
        return MgInvalid;
      if (!C->Active) return MgNotReady;
    }
    return ConnPinSet(C,I,Value);
  }
  return MgInvalid;
}
MG_STATUS MgConnPinsRelease(MG_CORE *C) {
  if (!Valid(C) || !C->ConnPinsOwned) return MgNotReady;
  for (unsigned I=0;I<MG_CONN_PIN_FIELDS;I++) {
    uint32_t Live;
    MG_STATUS S=Read(C,ConnPinFields[I].Space,ConnPinFields[I].Offset,&Live);
    if (S!=MgOk) return S;
    if ((Live&ConnPinFields[I].Mask)!=C->ConnPinBaseline[I]) return MgBusy;
  }
  C->ConnPinsOwned=0;
  return MgOk;
}
MG_STATUS MgConnect(MG_CORE *C,unsigned Pin,int Kind) {
  return MgConnectEx(C,Pin,Kind,MgPullDefault);
}
MG_STATUS MgConnectEx(MG_CORE *C,unsigned Pin,int Kind,MG_PULL Pull) {
  return MgConnectWithLevel(C,Pin,Kind,Pull,-1);
}
MG_STATUS MgConnectWithLevel(MG_CORE *C,unsigned Pin,int Kind,MG_PULL Pull,int Initial) {
  MG_STATUS S,T;
  if (Initial!=-1 && (Kind!=2 || (unsigned)Initial>1U)) return MgInvalid;
  if (!Ready(C)) return MgNotReady;
  if (Pin>=MG_PINS || Kind<1 || Kind>3 || (unsigned)Pull>MgPullNone) return MgInvalid;
  if (Kind==3 && Pin>=MG_IRQ_PINS) return MgUnsupported;
  if (MgConnPinsOwns(C,Pin)) return MgBusy;
  /* A read-only OpRegion may share an interrupt input. Keep one pad snapshot
   * and never reconfigure it when adding the second connection. */
  if (C->Pin[Pin].Saved || C->Pin[Pin].Kind) {
    MG_PIN *P=&C->Pin[Pin];
    if (P->Saved && P->Pull==(unsigned)Pull && !P->IoAlias &&
        ((Kind==1 && P->Kind==3 && (C->Owned[Pin/32U]&(1U<<(Pin%32U)))) ||
         (Kind==3 && P->Kind==1))) {
      P->IoAlias=1; P->Kind=3; return MgOk;
    }
    return MgBusy;
  }
  /* Stock changes SMT only for EINT inputs; an output leaves it untouched. */
  if (Kind!=2) { S=SharedCanAcquire(C,Pin,1U); if (S!=MgOk) return S; }
  S=Save(C,Pin); if (S!=MgOk) return S;
  /* Put the pad in GPIO input mode before changing a shared Schmitt field. */
  S=Direction(C,Pin,0);
  if (S==MgOk) S=Mode(C,Pin,0);
  if (S==MgOk && Kind!=2) S=SharedAcquire(C,Pin,1U);
  if (S==MgOk) S=PadConfigure(C,Pin,Kind!=2,Pull);
  if (S==MgOk && Initial!=-1) S=Output(C,Pin,(unsigned)Initial);
  if (S==MgOk && Kind==2) S=Direction(C,Pin,1);
  if (S==MgOk) {
    C->Pin[Pin].Kind=(uint8_t)Kind; C->Pin[Pin].Pull=(uint8_t)Pull;
    return MgOk;
  }
  /* A failed connection has not enabled its interrupt. Restore and verify
   * the saved pad before allowing unrelated owned interrupts to continue. */
  T=Restore(C,Pin);
  return T==MgOk?S:T;
}
MG_STATUS MgDisconnect(MG_CORE *C,unsigned Pin,int Preserve) {
  MG_STATUS S; unsigned B; uint32_t Bit;
  if (!Valid(C) || Pin>=MG_PINS || (Preserve!=0 && Preserve!=1)) return MgInvalid;
  if (!C->Pin[Pin].Saved) return MgInvalid;
  if (Preserve && C->Pin[Pin].Kind==GPS_LNA_KIND) return MgUnsupported;
  B=Pin/32U; Bit=1U<<(Pin%32U);
  if (C->Owned[B]&Bit) {
    S=BankWrite(C,MASK_SET,B,Bit);
    if (S==MgOk) S=BankWrite(C,ACK,B,Bit);
    if (S!=MgOk) return S;
    C->Owned[B]&=~Bit;
  }
  if (Preserve) {
    S=SharedRelease(C,Pin,1);
    if (S!=MgOk) return S;
    C->Pin[Pin].Saved=0; C->Pin[Pin].Kind=0; C->Pin[Pin].IrqSaved=0;
    C->Pin[Pin].IoAlias=C->Pin[Pin].Pull=0; C->Pin[Pin].Debounce=C->Pin[Pin].DebounceSaved=0;
    return MgOk;
  }
  return Restore(C,Pin);
}
MG_STATUS MgDisconnectInputOutput(MG_CORE *C,unsigned Pin,int Preserve) {
  if (!Valid(C) || Pin>=MG_PINS || (Preserve!=0 && Preserve!=1) || !C->Pin[Pin].Saved) return MgInvalid;
  if (C->Pin[Pin].Kind==3 && C->Pin[Pin].IoAlias) {
    C->Pin[Pin].IoAlias=0; return MgOk;
  }
  if (C->Pin[Pin].Kind!=1 && C->Pin[Pin].Kind!=2) return MgInvalid;
  return MgDisconnect(C,Pin,Preserve);
}
MG_STATUS MgConnectFunction(MG_CORE *C,unsigned Pin,unsigned Function,MG_PULL Pull,int Drive) {
  const MG_PAD *Pad; MG_PIN *P; uint8_t Current; unsigned Q; MG_STATUS S,T;
  if (!Ready(C)) return MgNotReady;
  if (Pin>=MG_PINS || Function<1U || Function>7U || (unsigned)Pull>MgPullNone || Drive<-1 || Drive>7)
    return MgInvalid;
  Pad=&MgPads[Pin]; P=&C->Pin[Pin];
  if (MgConnPinsOwns(C,Pin) || P->Saved || P->Kind) return MgBusy;
  /* Retuning a shared drive field would change a sibling pad as well. */
  if (Drive>=0) {
    if (!Pad->Drive.Width) return MgUnsupported;
    for (Q=0;Q<MG_PINS;Q++) if (Q!=Pin && PadUses(&MgPads[Q],&Pad->Drive)) return MgUnsupported;
  }
  S=Save(C,Pin); if (S!=MgOk) return S;
  /* Configure the pad while it is a GPIO input, then switch the mux. */
  S=Direction(C,Pin,0);
  if (S==MgOk) S=PadConfigure(C,Pin,1,Pull);
  if (S==MgOk && Drive>=0) {
    S=FieldRead(C,&Pad->Drive,&Current);
    if (S==MgOk && Current!=(unsigned)Drive) {
      P->SavedDrive=(uint8_t)(Current+1U); S=FieldWrite(C,&Pad->Drive,(unsigned)Drive);
    }
  }
  if (S==MgOk) S=Mode(C,Pin,Function);
  if (S==MgOk) { P->Kind=(uint8_t)MG_FUNCTION_KIND; P->Pull=(uint8_t)Pull; return MgOk; }
  /* A failed restore keeps the snapshot (Kind 0) for MgDisconnect or Stop. */
  T=Restore(C,Pin);
  return T==MgOk?S:T;
}
MG_STATUS MgDisconnectFunction(MG_CORE *C,unsigned Pin) {
  if (!Valid(C) || Pin>=MG_PINS) return MgInvalid;
  if (!C->Pin[Pin].Saved || C->Pin[Pin].Kind!=MG_FUNCTION_KIND) return MgInvalid;
  return Restore(C,Pin);
}
MG_STATUS MgDisableInterrupt(MG_CORE *C,unsigned Pin) {
  MG_PIN *P; MG_STATUS S; unsigned B; uint32_t Bit;
  if (!Valid(C)) return MgInvalid;
  if (Pin==MG_PMIC_IRQ_PIN) return C->PmicInterrupt.Saved?PmicRestore(C):MgInvalid;
  if (Pin>=MG_IRQ_PINS) return MgInvalid;
  P=&C->Pin[Pin]; if (!P->Saved || P->Kind!=3) return MgInvalid;
  if (!P->IoAlias) return MgDisconnect(C,Pin,0);
  B=Pin/32U; Bit=1U<<(Pin%32U);
  S=BankWrite(C,MASK_SET,B,Bit);
  if (S==MgOk) S=BankWrite(C,ACK,B,Bit);
  if (S==MgOk && P->IrqSaved) S=BankWrite(C,P->Polarity?POL_SET:POL_CLR,B,Bit);
  if (S==MgOk && P->IrqSaved) S=BankWrite(C,P->Sensitivity?SENS_SET:SENS_CLR,B,Bit);
  if (S==MgOk) S=DebounceRestore(C,Pin);
  if (S!=MgOk) return S;
  C->Owned[B]&=~Bit; P->Kind=1; P->IoAlias=0; P->IrqSaved=0;
  return MgOk;
}
MG_STATUS MgConfigureInterrupt(MG_CORE *C,unsigned Pin,int Level,int High) {
  unsigned B; uint32_t Bit,M; MG_STATUS S;
  if (!Ready(C)) return MgNotReady;
  if (Pin==MG_PMIC_IRQ_PIN) {
    if ((Level!=0 && Level!=1) || (High!=0 && High!=1)) return MgInvalid;
    if (!C->PmicInterrupt.Saved) return MgInvalid;
    return Level && High?PmicTrigger(C):MgUnsupported;
  }
  if (Pin>=MG_IRQ_PINS || (Level!=0 && Level!=1) || (High!=0 && High!=1)) return MgInvalid;
  B=Pin/32U; Bit=1U<<(Pin%32U);
  if (C->Pin[Pin].Kind!=3 || !(C->Owned[B]&Bit)) return MgInvalid;
  S=Read(C,EINT,MASK+B*4,&M);
  /* The line stays masked while its trigger changes, and ACK drops the edge the
   * change itself may latch. A level that is already asserted refires. */
  if (S==MgOk) S=BankWrite(C,MASK_SET,B,Bit);
  if (S==MgOk) S=BankWrite(C,High?POL_SET:POL_CLR,B,Bit);
  if (S==MgOk) S=BankWrite(C,Level?SENS_SET:SENS_CLR,B,Bit);
  if (S==MgOk) S=BankWrite(C,ACK,B,Bit);
  return S==MgOk && !(M&Bit)?BankWrite(C,MASK_CLR,B,Bit):S;
}
MG_STATUS MgEnable(MG_CORE *C,unsigned Pin,int Level,int High) {
  return MgEnableEx(C,Pin,Level,High,MgPullDefault);
}
MG_STATUS MgEnableEx(MG_CORE *C,unsigned Pin,int Level,int High,MG_PULL Pull) {
  MG_STATUS S; unsigned B; uint32_t Bit,Sensitivity,Polarity;
  if (!Ready(C)) return MgNotReady;
  if (Pin==MG_PMIC_IRQ_PIN) {
    if ((Level!=0 && Level!=1) || (High!=0 && High!=1)) return MgInvalid;
    if (!Level || !High) return MgUnsupported;
    return PmicEnable(C,Pull);
  }
  if (Pin>=MG_IRQ_PINS || (Level!=0 && Level!=1) || (High!=0 && High!=1)) return MgUnsupported;
  S=MgConnectEx(C,Pin,3,Pull); if (S!=MgOk) return S;
  B=Pin/32U; Bit=1U<<(Pin%32U);
  S=Read(C,EINT,SENS+B*4,&Sensitivity);
  if (S==MgOk) S=Read(C,EINT,POL+B*4,&Polarity);
  if (S==MgOk) S=DebounceSave(C,Pin);
  if (S==MgOk) {
    C->Pin[Pin].Sensitivity=(uint8_t)!!(Sensitivity&Bit);
    C->Pin[Pin].Polarity=(uint8_t)!!(Polarity&Bit); C->Pin[Pin].IrqSaved=1;
    C->Owned[B]|=Bit;
    S=BankWrite(C,MASK_SET,B,Bit);
  }
  /* ACK does not clear a firmware soft trigger, SOFT_CLR does. */
  if (S==MgOk) S=BankWrite(C,SOFT_CLR,B,Bit);
  if (S==MgOk) S=DebounceOff(C,Pin);
  if (S==MgOk) S=MgConfigureInterrupt(C,Pin,Level,High);
  if (S==MgOk) S=BankWrite(C,MASK_CLR,B,Bit);
  if (S!=MgOk) (void)MgDisableInterrupt(C,Pin);
  return S;
}
MG_STATUS MgMask(MG_CORE *C,unsigned Bank,uint32_t Bits) {
  if (!Ready(C)) return MgNotReady;
  if (Bank==MG_PMIC_IRQ_BANK) {
    if (Bits&~(1U<<MG_PMIC_IRQ_NUMBER)) return MgInvalid;
    if (!Bits) return MgOk;
    if (!C->PmicInterrupt.Saved) return MgInvalid;
    C->PmicInterrupt.FrameworkMasked=1;
    return PmicWrite(C,MASK_SET);
  }
  if (Bank>=MG_BANKS || (Bits&~C->Owned[Bank])) return MgInvalid;
  return Bits?BankWrite(C,MASK_SET,Bank,Bits):MgOk;
}
MG_STATUS MgAck(MG_CORE *C,unsigned Bank,uint32_t Bits) {
  if (!Ready(C)) return MgNotReady;
  if (Bank==MG_PMIC_IRQ_BANK) {
    if (Bits&~(1U<<MG_PMIC_IRQ_NUMBER)) return MgInvalid;
    if (!Bits) return MgOk;
    return C->PmicInterrupt.Saved?PmicWrite(C,ACK):MgInvalid;
  }
  if (Bank>=MG_BANKS || (Bits&~C->Owned[Bank])) return MgInvalid;
  return Bits?BankWrite(C,ACK,Bank,Bits):MgOk;
}
MG_STATUS MgUnmask(MG_CORE *C,unsigned Pin) {
  if (!Ready(C)) return MgNotReady;
  if (Pin==MG_PMIC_IRQ_PIN) {
    if (!C->PmicInterrupt.Saved) return MgInvalid;
    C->PmicInterrupt.FrameworkMasked=0;
    return C->PmicInterrupt.Quarantined?MgOk:PmicWrite(C,MASK_CLR);
  }
  if (Pin>=MG_IRQ_PINS || !(C->Owned[Pin/32U]&(1U<<(Pin%32U)))) return MgInvalid;
  return BankWrite(C,MASK_CLR,Pin/32U,1U<<(Pin%32U));
}
MG_STATUS MgPmicQuarantine(MG_CORE *C,int Hold) {
  MG_VIRTUAL_IRQ *P=&C->PmicInterrupt; uint32_t Raw; MG_STATUS S;
  if (!Ready(C)) return MgNotReady;
  if ((Hold!=0 && Hold!=1) || !P->Saved) return MgInvalid;
  if (Hold==P->Quarantined) return MgOk;
  if (!Hold) {
    S=Read(C,EINT,RAW_STAT+MG_PMIC_EINT_BANK*4U,&Raw); if (S!=MgOk) return S;
    if (Raw&MG_PMIC_EINT_BIT) return MgBusy;
  }
  S=PmicWrite(C,Hold || P->FrameworkMasked?MASK_SET:MASK_CLR);
  if (S==MgOk) P->Quarantined=(uint8_t)Hold;
  return S;
}
MG_STATUS MgQuery(MG_CORE *C,unsigned Bank,uint32_t Enabled,uint32_t *Active,uint32_t *Unmasked) {
  uint32_t M,S; MG_STATUS R;
  if (!Ready(C)) return MgNotReady;
  if (Bank>=MG_BANKS || !Active || !Unmasked || (Enabled&~MgValidMask(Bank))) return MgInvalid;
  if (Bank==MG_PMIC_IRQ_BANK) {
    uint32_t LogicalBit=1U<<MG_PMIC_IRQ_NUMBER;
    if (!C->PmicInterrupt.Saved) {
      *Active=0; *Unmasked=0; return MgOk;
    }
    R=Read(C,EINT,MASK+MG_PMIC_EINT_BANK*4U,&M); if (R!=MgOk) return R;
    R=Read(C,EINT,MG_PMIC_EINT_BANK*4U,&S); if (R!=MgOk) return R;
    *Unmasked=(M&MG_PMIC_EINT_BIT)?0:LogicalBit;
    *Active=(Enabled&LogicalBit) && (S&MG_PMIC_EINT_BIT) && !(M&MG_PMIC_EINT_BIT)?LogicalBit:0;
    return MgOk;
  }
  if (!IrqMask(Bank)) { *Active=0; *Unmasked=0; return MgOk; }
  R=Read(C,EINT,MASK+Bank*4,&M); if (R!=MgOk) return R;
  R=Read(C,EINT,Bank*4,&S); if (R!=MgOk) return R;
  *Unmasked=(~M)&C->Owned[Bank]; *Active=S&(*Unmasked)&Enabled; return MgOk;
}
MG_STATUS MgSnapshotInterrupt(MG_CORE *C,unsigned Pin,uint32_t *Bits) {
  static const struct { unsigned Offset; uint32_t Flag; } Eint[]={
    {0x000U,MG_SNAPSHOT_PENDING},{MASK,MG_SNAPSHOT_MASKED},{SENS,MG_SNAPSHOT_LEVEL},
    {POL,MG_SNAPSHOT_HIGH},{DOMAIN,MG_SNAPSHOT_DOMAIN},{RAW_STAT,MG_SNAPSHOT_RAW}};
  unsigned Bank,I; uint32_t Bit,V,Out=0; MG_STATUS S;
  if (!Bits) return MgInvalid;
  *Bits=0;
  if (!Valid(C)) return MgInvalid;
  if (Pin==MG_PMIC_IRQ_PIN) { Bank=MG_PMIC_EINT_BANK; Bit=MG_PMIC_EINT_BIT; Out=MG_SNAPSHOT_NO_PAD; }
  else if (Pin<MG_IRQ_PINS) { Bank=Pin/32U; Bit=1U<<(Pin%32U); }
  else return MgInvalid;
  for (I=0;I<sizeof(Eint)/sizeof(Eint[0]);I++) {
    S=Read(C,EINT,Eint[I].Offset+Bank*4U,&V); if (S!=MgOk) return S;
    if (V&Bit) Out|=Eint[I].Flag;
  }
  if (Pin!=MG_PMIC_IRQ_PIN) {
    uint8_t Pad;
    S=Read(C,GPIO,0x200U+Bank*16U,&V); if (S!=MgOk) return S;
    if (V&Bit) Out|=MG_SNAPSHOT_INPUT;
    if (Pin<MG_DEBOUNCE_EINTS) {
      S=Read(C,EINT,DBNC_CTRL+DebounceOffset(Pin),&V); if (S!=MgOk) return S;
      if ((V>>DebounceShift(Pin))&DBNC_EN) Out|=MG_SNAPSHOT_DEBOUNCE;
    }
    S=Read(C,GPIO,0x300U+(Pin/8U)*16U,&V); if (S!=MgOk) return S;
    if (!((V>>((Pin%8U)*4U))&7U)) Out|=MG_SNAPSHOT_GPIO_MODE;
    S=PadRead(C,Pin,&Pad); if (S!=MgOk) return S;
    /* PadRead packs First|Second<<1|Third<<2|IES<<3. PU/PD pads: First is
     * pull-up, Second pull-down. PUPD pads: First selects down, R0/R1 enable. */
    if (MgPads[Pin].Type==4) {
      if (Pad&6U) Out|=(Pad&1U)?MG_SNAPSHOT_PULL_DOWN:MG_SNAPSHOT_PULL_UP;
    } else {
      if (Pad&1U) Out|=MG_SNAPSHOT_PULL_UP;
      if (Pad&2U) Out|=MG_SNAPSHOT_PULL_DOWN;
    }
    if (Pad&8U) Out|=MG_SNAPSHOT_INPUT_ENABLED;
  }
  *Bits=Out|MG_SNAPSHOT_VALID; return MgOk;
}
MG_STATUS MgRead(MG_CORE *C,unsigned Bank,int Latch,uint32_t *Value) {
  uint32_t D,O=0,Input=0,OutputMask=0; unsigned P; MG_STATUS S;
  if (!Ready(C)) return MgNotReady;
  if (Bank>=MG_BANKS || !Value || (Latch!=0 && Latch!=1)) return MgInvalid;
  for (P=Bank*32U;P<MG_PINS && P<(Bank+1)*32U;P++) {
    if (C->Pin[P].Kind==2) OutputMask|=1U<<(P%32U);
    else if (C->Pin[P].Kind==1 || C->Pin[P].Kind==3) Input|=1U<<(P%32U);
  }
  S=Read(C,GPIO,0x200U+Bank*16U,&D); if (S!=MgOk) return S;
  if (Latch && OutputMask) { S=Read(C,GPIO,0x100U+Bank*16U,&O); if (S!=MgOk) return S; }
  *Value=Latch?(D&Input)|(O&OutputMask):D&(Input|OutputMask); return MgOk;
}
MG_STATUS MgWrite(MG_CORE *C,unsigned Bank,uint32_t Set,uint32_t Clear) {
  unsigned P; uint32_t Allowed=0; MG_STATUS S=MgOk;
  if (!Ready(C)) return MgNotReady;
  if (Bank>=MG_BANKS || (Set&Clear) || ((Set|Clear)&~MgValidMask(Bank))) return MgInvalid;
  for (P=Bank*32U;P<MG_PINS && P<(Bank+1)*32U;P++)
    if (C->Pin[P].Kind==2) Allowed|=1U<<(P%32U);
  if ((Set|Clear)&~Allowed) return MgInvalid;
  if (Clear) S=Write(C,GPIO,0x108U+Bank*16U,Clear);
  return S==MgOk && Set?Write(C,GPIO,0x104U+Bank*16U,Set):S;
}
MG_STATUS MgStop(MG_CORE *C) {
  unsigned B,P; MG_STATUS S=MgOk,T;
  if (!Valid(C)) return MgInvalid;
  if (C->Suspended) return MgNotReady;
  if (C->Pin[HS_LR].Kind==MG_HEADSET_KIND) {
    S=MgHeadsetEnd(C); if (S!=MgOk) return S;
  }
  /* Latch before direction before mux, as in MgResume. */
  for (B=MG_CONN_PIN_FIELDS;S==MgOk && C->ConnPinsOwned && B--;) S=ConnPinSet(C,B,C->ConnPinBaseline[B]);
  if (S!=MgOk) return S;
  C->ConnPinsOwned=0;
  C->Active=0;
  if (C->PmicInterrupt.Saved) S=PmicRestore(C);
  for (B=0;B<MG_BANKS;B++) if (C->Owned[B]) {
    T=BankWrite(C,MASK_SET,B,C->Owned[B]);
    if (T==MgOk) T=BankWrite(C,ACK,B,C->Owned[B]);
    if (T==MgOk) C->Owned[B]=0; else if (S==MgOk) S=T;
  }
  for (P=0;P<MG_PINS;P++) if (C->Pin[P].Saved && !(C->Owned[P/32U]&(1U<<(P%32U)))) {
    T=Restore(C,P); if (S==MgOk) S=T;
  }
  return S;
}

static uint32_t OwnedLines(const MG_CORE *C,unsigned Bank) {
  return C->Owned[Bank]|(Bank==MG_PMIC_EINT_BANK && C->PmicInterrupt.Saved?MG_PMIC_EINT_BIT:0);
}
/* mtk_eint_do_suspend/resume mask write, for owned lines only. */
static MG_STATUS SetLines(MG_CORE *C,unsigned Bank,uint32_t Lines,uint32_t Unmasked) {
  MG_STATUS S=Lines&~Unmasked?BankWrite(C,MASK_SET,Bank,Lines&~Unmasked):MgOk;
  return S==MgOk && Unmasked?BankWrite(C,MASK_CLR,Bank,Unmasked):S;
}
MG_STATUS MgSuspend(MG_CORE *C,const uint32_t Wake[MG_BANKS]) {
  unsigned I; uint32_t V; MG_STATUS S;
  if (!Valid(C)) return MgInvalid;
  if (C->Suspended || C->Pin[HS_LR].Kind==MG_HEADSET_KIND) return MgBusy;
  if (!C->Active) return MgNotReady;
  for (I=0;I<MG_PINS;I++) if (C->Pin[I].Saved) {
    S=SaveContext(C,I); if (S!=MgOk) return S;
  }
  for (I=0;C->ConnPinsOwned && I<MG_CONN_PIN_FIELDS;I++) {
    S=Read(C,ConnPinFields[I].Space,ConnPinFields[I].Offset,&V); if (S!=MgOk) return S;
    C->ConnPinContext[I]=V&ConnPinFields[I].Mask;
  }
  /* No ACK: a cover edge that is pending while masked is delivered on resume. */
  for (I=0;I<MG_EINT_BANKS;I++) {
    S=Read(C,EINT,MASK+I*4U,&V); if (S!=MgOk) return S;
    C->RuntimeUnmasked[I]=OwnedLines(C,I)&~V;
    S=SetLines(C,I,OwnedLines(C,I),C->RuntimeUnmasked[I]&(Wake?Wake[I]:0)); if (S!=MgOk) return S;
  }
  C->Active=0; C->Suspended=1;
  return MgOk;
}
MG_STATUS MgResume(MG_CORE *C) {
  unsigned I; MG_STATUS S;
  if (!Valid(C)) return MgInvalid;
  if (!C->Suspended) return MgNotReady;
  S=PrepareEint(C);
  for (I=0;S==MgOk && I<MG_PINS;I++) if (C->Pin[I].Saved) S=RestoreContext(C,I);
  /* The table lists mux before direction before latch: restore it backwards. */
  for (I=MG_CONN_PIN_FIELDS;S==MgOk && C->ConnPinsOwned && I--;) S=ConnPinSet(C,I,C->ConnPinContext[I]);
  if (S==MgOk && C->PmicInterrupt.Saved) S=RestoreTrigger(C,MG_PMIC_EINT_BANK,MG_PMIC_EINT_BIT,1,1);
  for (I=0;S==MgOk && I<MG_EINT_BANKS;I++) S=SetLines(C,I,OwnedLines(C,I),C->RuntimeUnmasked[I]&OwnedLines(C,I));
  if (S==MgOk) { C->Active=1; C->Suspended=0; }
  return S;
}
MG_STATUS MgMaskStopped(MG_CORE *C,unsigned Bank,uint32_t Bits) {
  unsigned Port=Bank; uint32_t Lines;
  if (!Valid(C) || Bank>=MG_BANKS) return MgInvalid;
  if (Bank==MG_PMIC_IRQ_BANK) {
    Port=MG_PMIC_EINT_BANK;
    Lines=(Bits&(1U<<MG_PMIC_IRQ_NUMBER)) && C->PmicInterrupt.Saved?MG_PMIC_EINT_BIT:0;
    if (Lines) C->PmicInterrupt.FrameworkMasked=1;
  } else Lines=Bits&C->Owned[Bank];
  if (!Lines) return MgOk;
  C->RuntimeUnmasked[Port]&=~Lines;
  return BankWrite(C,MASK_SET,Port,Lines);
}
