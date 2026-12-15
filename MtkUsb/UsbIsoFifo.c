// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "UsbIsoFifo.h"

#define FIFO_INDEX       0x0eU
#define FIFO_CONFIGDATA  0x1fU  // when INDEX == 0
#define FIFO_TXCSR       0x12U
#define FIFO_RXCSR       0x16U
#define FIFO_TX_BUSY     0x9003U  // AUTOSET, DMAENAB, FIFONOTEMPTY, TXPKTRDY
#define FIFO_RX_BUSY     0xe023U  // AUTOCLEAR, AUTOREQ, DMAENAB, REQPKT, FIFOFULL, RXPKTRDY
#define FIFO_TX_SIZE     0x62U
#define FIFO_TX_ADDRESS  0x64U
#define FIFO_FIRST       MUSB_HOST_PIPE_FIRST_ENDPOINT
#define FIFO_LAST        MUSB_HOST_PIPE_LAST_ENDPOINT
#define FIFO_ADDR_UNIT   8U
#define FIFO_BANKS       (2U*(FIFO_LAST-FIFO_FIRST+1U))

typedef struct {
  uint8_t Endpoint;
  uint8_t Direction;
  uint8_t OriginalSize,LeasedSize;
  uint16_t OriginalAddress,LeasedAddress;
} USB_ISO_FIFO_BANK;

// The platform's retained layout fixes EP0, then alternates TX and RX.
static ULONG UsbIsoProfileAddress(ULONG Endpoint) {
  return MUSB_HOST_EP0_FIFO_BYTES+(Endpoint-1U)*2U*MUSB_HOST_DATA_FIFO_BYTES;
}

BOOLEAN UsbIsoFifoPlan(ULONG FreeEndpointMask,USHORT IntervalBytes,BOOLEAN Input,
                      USB_ISO_FIFO_LEASE *Lease) {
  ULONG Bytes=FIFO_ADDR_UNIT;
  if(!Lease || IntervalBytes<=MUSB_HOST_DATA_FIFO_BYTES || IntervalBytes>3072U) return FALSE;
  while(Bytes<IntervalBytes) Bytes*=2U;

  // Keep the low endpoints available for bulk. Only reserve complete idle
  // endpoints, including the unused direction of the enlarged endpoint.
  for(ULONG Last=FIFO_LAST;Last>=FIFO_FIRST;--Last) {
    ULONG Mask=0,Span=0,Count=0;
    for(ULONG N=Last;N>=FIFO_FIRST && (FreeEndpointMask&(1UL<<N));--N) {
      Mask|=1UL<<N;
      Span+=MUSB_HOST_DATA_FIFO_BYTES+
          (N==FIFO_LAST?MUSB_HOST_PIPE_SMALL_FIFO_BYTES:MUSB_HOST_DATA_FIFO_BYTES);
      Count+=2U;
      if(Span>=Bytes+(Count-1U)*FIFO_ADDR_UNIT) {
        *Lease=(USB_ISO_FIFO_LEASE){.Mask=Mask,.FifoBytes=(USHORT)Bytes,
                                   .Slot=(UCHAR)Last,.Input=Input};
        return TRUE;
      }
    }
  }
  return FALSE;
}

static int UsbIsoSelect(const MUSB_HOST_IO *Io,uint8_t Index) {
  uint8_t Value;
  return Io->Write8(Io->Context,FIFO_INDEX,Index) &&
         Io->Read8(Io->Context,FIFO_INDEX,&Value) && Value==Index;
}

static int UsbIsoBankMatches(const MUSB_HOST_IO *Io,const USB_ISO_FIFO_BANK *Bank,
                             BOOLEAN Original) {
  uint8_t Size;
  uint16_t Address;
  return Io->Read8(Io->Context,FIFO_TX_SIZE+Bank->Direction,&Size) &&
         Io->Read16(Io->Context,FIFO_TX_ADDRESS+2U*Bank->Direction,&Address) &&
         Size==(Original?Bank->OriginalSize:Bank->LeasedSize) &&
         Address==(Original?Bank->OriginalAddress:Bank->LeasedAddress);
}

// Move every selected bank at minimum size before expanding any of them.
static int UsbIsoSetLayout(const MUSB_HOST_IO *Io,const USB_ISO_FIFO_BANK *Banks,
                            ULONG Count,BOOLEAN Original) {
  for(ULONG Step=0;Step<3U;++Step) {
    for(ULONG I=0;I<Count;++I) {
      const USB_ISO_FIFO_BANK *Bank=&Banks[I];
      uint32_t SizeOffset=FIFO_TX_SIZE+Bank->Direction;
      uint32_t AddrOffset=FIFO_TX_ADDRESS+2U*Bank->Direction;
      if(!UsbIsoSelect(Io,Bank->Endpoint)) return 0;
      if(Step==1U) {
        uint16_t Actual,Address=Original?Bank->OriginalAddress:Bank->LeasedAddress;
        if(!Io->Write16(Io->Context,AddrOffset,Address) ||
           !Io->Read16(Io->Context,AddrOffset,&Actual) || Actual!=Address) return 0;
      } else {
        uint8_t Actual,Size=Step==0U?0U:(Original?Bank->OriginalSize:Bank->LeasedSize);
        if(!Io->Write8(Io->Context,SizeOffset,Size) ||
           !Io->Read8(Io->Context,SizeOffset,&Actual) || Actual!=Size) return 0;
      }
    }
  }
  for(ULONG I=0;I<Count;++I)
    if(!UsbIsoSelect(Io,Banks[I].Endpoint) || !UsbIsoBankMatches(Io,&Banks[I],Original)) return 0;
  return 1;
}

static MUSB_STATUS UsbIsoChangeFifo(const MUSB_HOST_IO *Io,USB_ISO_FIFO_LEASE *Lease,
                                   BOOLEAN Restore) {
  USB_ISO_FIFO_LEASE Plan;
  USB_ISO_FIFO_BANK Banks[FIFO_BANKS];
  ULONG Count=0,Cursor,Park;
  uint8_t Index,Config,LeaseSize=0;
  MUSB_STATUS Status=MusbIoError;
  BOOLEAN Original=FALSE;
  if(!Lease || !Io || !Io->Read8 || !Io->Read16 || !Io->Write8 ||
      !Io->Write16 || !Io->TryLock || !Io->Unlock ||
      !UsbIsoFifoPlan(Lease->Mask,Lease->FifoBytes>3072U?3072U:Lease->FifoBytes,
                     Lease->Input,&Plan) || Plan.Mask!=Lease->Mask || Plan.Slot!=Lease->Slot ||
      Plan.FifoBytes!=Lease->FifoBytes) return MusbInvalid;
  if(Lease->Dirty!=Restore) return Restore?MusbOk:MusbBusy;

  for(ULONG Bytes=FIFO_ADDR_UNIT;Bytes<Lease->FifoBytes;Bytes*=2U) ++LeaseSize;
  ULONG First=FIFO_FIRST;
  while(!(Lease->Mask&(1UL<<First))) ++First;
  Cursor=UsbIsoProfileAddress(First)/FIFO_ADDR_UNIT;
  Park=Cursor+Lease->FifoBytes/FIFO_ADDR_UNIT;
  for(ULONG N=First;N<=Lease->Slot;++N) {
    for(ULONG Dir=0;Dir<2U;++Dir) {
      BOOLEAN Target=N==Lease->Slot && Dir==(Lease->Input?1U:0U);
      uint8_t Size=N==FIFO_LAST && Dir?3U:6U;
      Banks[Count++]=(USB_ISO_FIFO_BANK){(uint8_t)N,(uint8_t)Dir,Size,Target?LeaseSize:0U,
          (uint16_t)Cursor,(uint16_t)(Target?UsbIsoProfileAddress(First)/FIFO_ADDR_UNIT:Park++)};
      Cursor+=1U<<Size;
    }
  }
  if(Park>Cursor) return MusbInvalid;
  if(!Io->TryLock(Io->Context)) return MusbBusy;
  if(!Io->Read8(Io->Context,FIFO_INDEX,&Index)) goto Unlock;
  if(!UsbIsoSelect(Io,0) || !Io->Read8(Io->Context,FIFO_CONFIGDATA,&Config)) goto Reindex;
  if(!(Config&MUSB_HOST_ISO_CAP_DYNAMIC_FIFO)) {Status=MusbUnsupported;goto Reindex;}
  for(ULONG I=0;I<Count;I+=2U) {
    uint16_t Tx,Rx;
    if(!UsbIsoSelect(Io,Banks[I].Endpoint) ||
       !Io->Read16(Io->Context,FIFO_TXCSR,&Tx) ||
       !Io->Read16(Io->Context,FIFO_RXCSR,&Rx)) goto Reindex;
    if((Tx&FIFO_TX_BUSY) || (Rx&FIFO_RX_BUSY)) {Status=MusbBusy;goto Reindex;}
    if(!Restore && (!UsbIsoBankMatches(Io,&Banks[I],TRUE) ||
                    !UsbIsoBankMatches(Io,&Banks[I+1U],TRUE))) goto Reindex;
  }

  Lease->Dirty=TRUE;
  if(UsbIsoSetLayout(Io,Banks,Count,Restore)) {
    Original=Restore;
    Status=MusbOk;
  } else if(!Restore) {
    Original=UsbIsoSetLayout(Io,Banks,Count,TRUE);
  }
Reindex:
  if(!UsbIsoSelect(Io,Index)) {
    // Keep the reservation if restoring the selector failed after writes.
    Status=MusbIoError;
  } else if(Original) {
    Lease->Dirty=FALSE;
  }
Unlock:
  Io->Unlock(Io->Context);
  return Status;
}

MUSB_STATUS UsbIsoFifoApply(const MUSB_HOST_IO *Io,USB_ISO_FIFO_LEASE *Lease) {
  return UsbIsoChangeFifo(Io,Lease,FALSE);
}

MUSB_STATUS UsbIsoFifoRestore(const MUSB_HOST_IO *Io,USB_ISO_FIFO_LEASE *Lease) {
  return UsbIsoChangeFifo(Io,Lease,TRUE);
}
