// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "AfeDl1Interrupt.h"
static void Fault(T70_AFE_DL1_INTERRUPT *C,NTSTATUS S){
 C->LastError=S==STATUS_SUCCESS?STATUS_DEVICE_NOT_READY:S;
 if(InterlockedCompareExchange(&C->Faulted,1,0)==0&&C->OnFault)
  C->OnFault(C->FaultContext,C->LastError);
}
// A faulted level source must not be left asserted for an unclaimed ISR to
// re-enter forever. Without notifying anyone, disable only the owned fixed
// IRQ0 enable (stock DL1 stop) and clear every selected MCU status bit, as
// stock does for absent substreams. Removal forbids all register access.
static BOOLEAN Quiet(T70_AFE_DL1_INTERRUPT *C){
 if(InterlockedCompareExchange(&C->Removed,0,0))return FALSE;
 BOOLEAN Claimed=FALSE;ULONG On=0,Enabled=0,Status=0;
 if(C->Read32(C->IoContext,0x3a0,&On)==STATUS_SUCCESS&&(On&1u)&&
    C->Write32(C->IoContext,0x3a0,On&~1u)==STATUS_SUCCESS)Claimed=TRUE;
 if(C->Read32(C->IoContext,0x3b4,&Enabled)==STATUS_SUCCESS&&
    C->Read32(C->IoContext,0x3a4,&Status)==STATUS_SUCCESS){
  ULONG Pending=Enabled&Status&0x87ffffffu;
  if(Pending&&C->Write32(C->IoContext,0x3a8,Pending)==STATUS_SUCCESS)Claimed=TRUE;
 }
 return Claimed;
}
BOOLEAN T70AfeDl1Interrupt(PKINTERRUPT Interrupt,void *Context){
 (void)Interrupt;
 auto C=static_cast<T70_AFE_DL1_INTERRUPT *>(Context);
 if(!C||!C->DomainExclusive||!C->Read32||!C->Write32||!C->Service)return FALSE;
 if(InterlockedCompareExchange(&C->Faulted,0,0))return Quiet(C);
 ULONG Enabled=0,Status=0;
 NTSTATUS S=C->Read32(C->IoContext,0x3b4,&Enabled);
 if(S!=STATUS_SUCCESS){Fault(C,S);return Quiet(C);}
 S=C->Read32(C->IoContext,0x3a4,&Status);
 if(S!=STATUS_SUCCESS){Fault(C,S);return Quiet(C);}
 ULONG Selected=Enabled&Status&0x87ffffffu;C->LastMask=Selected;
 if(!Selected)return FALSE;
 // Stock probe fixes DL1 to IRQ0. Other selected bits are clear-only in this
 // single-stream, exclusive-domain port, as stock does for absent substreams.
 // Notify precedes clear as in stock; the clear covers every selected bit even
 // when notification is refused, so the line deasserts before the fault path.
 bool Notified=!(Selected&1u)||T70WaveCyclicServiceNotifyConfirmed(C->Service);
 S=C->Write32(C->IoContext,0x3a8,Selected);
 if(!Notified){Fault(C,STATUS_DEVICE_NOT_READY);(void)Quiet(C);return TRUE;}
 if(S!=STATUS_SUCCESS){Fault(C,S);(void)Quiet(C);return TRUE;}
 C->LastError=STATUS_SUCCESS;return TRUE;
}
