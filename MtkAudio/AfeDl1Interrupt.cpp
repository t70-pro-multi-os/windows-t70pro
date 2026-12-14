// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "AfeDl1Interrupt.h"
static void Fault(MTK_AFE_DL1_INTERRUPT *C,NTSTATUS S){
 const NTSTATUS E=S==STATUS_SUCCESS?STATUS_DEVICE_NOT_READY:S;
 InterlockedExchange(&C->LastError,E);
 if(InterlockedCompareExchange(&C->Faulted,1,0)==0&&C->OnFault)
  C->OnFault(C->FaultContext,E);
}
static constexpr ULONG Owned=0x6001u; // IRQ0 (DL1), IRQ13 (VUL12) and IRQ14 (VUL2)
// A faulted level source must not be left asserted for an unclaimed ISR to
// re-enter forever. Without notifying anyone, disable only the owned fixed
// IRQ0/IRQ13/IRQ14 enables (stock DL1/VUL12/VUL2 stop) and clear every
// selected MCU status bit, as stock does for absent substreams. Removal forbids all
// register access.
static BOOLEAN Quiet(MTK_AFE_DL1_INTERRUPT *C){
 if(InterlockedCompareExchange(&C->Removed,0,0))return FALSE;
 BOOLEAN Claimed=FALSE;ULONG On=0,Enabled=0,Status=0;
 if(C->Read32(C->IoContext,0x3a0,&On)==STATUS_SUCCESS&&(On&Owned)&&
    C->Write32(C->IoContext,0x3a0,On&~Owned)==STATUS_SUCCESS)Claimed=TRUE;
 if(C->Read32(C->IoContext,0x3b4,&Enabled)==STATUS_SUCCESS&&
    C->Read32(C->IoContext,0x3a4,&Status)==STATUS_SUCCESS){
  ULONG Pending=Enabled&Status&0x87ffffffu;
  if(Pending&&C->Write32(C->IoContext,0x3a8,Pending)==STATUS_SUCCESS)Claimed=TRUE;
 }
 return Claimed;
}
// A capture source whose service refused a notification: detach it, latch
// its fault and turn only its IRQ off. False if IRQ off could not be written.
static bool Withdraw(MTK_AFE_DL1_INTERRUPT *C,MTK_WAVECYCLIC_SERVICE **Service,volatile LONG *Faulted,ULONG Bit,NTSTATUS *S){
 *Service=nullptr;InterlockedCompareExchange(Faulted,1,0);
 ULONG On=0;*S=C->Read32(C->IoContext,0x3a0,&On);
 if(*S==STATUS_SUCCESS&&(On&Bit))*S=C->Write32(C->IoContext,0x3a0,On&~Bit);
 return *S==STATUS_SUCCESS;
}
BOOLEAN MtkAfeDl1Interrupt(PKINTERRUPT Interrupt,void *Context){
 (void)Interrupt;
 auto C=static_cast<MTK_AFE_DL1_INTERRUPT *>(Context);
 if(!C||!C->DomainExclusive||!C->Read32||!C->Write32||!C->Service)return FALSE;
 InterlockedIncrement(&C->Calls);
 // A late interrupt while the adapter sleeps is not a register failure.
 if(C->AccessClosed&&InterlockedCompareExchange(C->AccessClosed,0,0))return FALSE;
 if(InterlockedCompareExchange(&C->Faulted,0,0))return Quiet(C);
 ULONG Enabled=0,Status=0;
 NTSTATUS S=C->Read32(C->IoContext,0x3b4,&Enabled);
 if(S!=STATUS_SUCCESS){Fault(C,S);return Quiet(C);}
 S=C->Read32(C->IoContext,0x3a4,&Status);
 if(S!=STATUS_SUCCESS){Fault(C,S);return Quiet(C);}
 ULONG Selected=Enabled&Status&0x87ffffffu;C->LastMask=Selected;
 if(!Selected){InterlockedIncrement(&C->Unclaimed);return FALSE;}
 if(Selected&1u)InterlockedIncrement(&C->Dl1);
 if(Selected&0x4000u)InterlockedIncrement(&C->Fm);
 // Stock probe fixes DL1 to IRQ0, VUL12 to IRQ13 and VUL2 to IRQ14. Other
 // selected bits are clear-only in this exclusive-domain port, as stock does
 // for absent substreams. Notify precedes clear as in stock; the clear covers every
 // selected bit even when notification is refused, so the line deasserts
 // before the fault path.
 bool Notified=!(Selected&1u)||MtkWaveCyclicServiceNotifyConfirmed(C->Service);
 if((Selected&0x2000u)&&C->CaptureService&&!MtkWaveCyclicServiceNotifyConfirmed(C->CaptureService)){
  // Only the microphone stops: IRQ13 off, service detached, fault latched.
  if(!Withdraw(C,&C->CaptureService,&C->CaptureFaulted,0x2000u,&S)){
   (void)C->Write32(C->IoContext,0x3a8,Selected);Fault(C,S);(void)Quiet(C);return TRUE;
  }
 }
 if((Selected&0x4000u)&&C->FmService&&!MtkWaveCyclicServiceNotifyConfirmed(C->FmService)){
  // Only the FM capture stops: IRQ14 off, service detached, fault latched.
  if(!Withdraw(C,&C->FmService,&C->FmFaulted,0x4000u,&S)){
   (void)C->Write32(C->IoContext,0x3a8,Selected);Fault(C,S);(void)Quiet(C);return TRUE;
  }
 }
 S=C->Write32(C->IoContext,0x3a8,Selected);
 if(!Notified){Fault(C,STATUS_DEVICE_NOT_READY);(void)Quiet(C);return TRUE;}
 if(S!=STATUS_SUCCESS){Fault(C,S);(void)Quiet(C);return TRUE;}
 InterlockedExchange(&C->LastError,STATUS_SUCCESS);return TRUE;
}
