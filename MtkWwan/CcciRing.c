/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (C) 2016 MediaTek Inc. CCCI ring format. */
#include "CcciRing.h"
#include <string.h>
#if defined(MTK_CCCI_HOST_TEST)
#include <stdatomic.h>
#define MTK_CCCI_MEMORY_BARRIER() atomic_thread_fence(memory_order_seq_cst)
#else
#include <ntddk.h>
#define MTK_CCCI_MEMORY_BARRIER() KeMemoryBarrier()
#endif

#define CCCI_BUFFER_MAGIC 0xEE0000EEU
#define CCCI_BUFFER_END_MAGIC 0xFF0000FFU
#define CCIF_FRAME_MAGIC 0xAABBAABBU
#define CCIF_FRAME_END_MAGIC 0xCCDDEEFFU
#define CCIF_HEADER_SIZE 8U
#define CCIF_FOOTER_SIZE 8U
#define CCCI_HEADER_SIZE 16U

_Static_assert(sizeof(MTK_CCCI_SHARED_RING)==24U,"CCCI shared control layout changed");

static uint32_t ReadLe32(const uint8_t *Bytes) {
  return (uint32_t)Bytes[0] | ((uint32_t)Bytes[1]<<8) |
         ((uint32_t)Bytes[2]<<16) | ((uint32_t)Bytes[3]<<24);
}

static void WriteLe32(uint8_t *Bytes,uint32_t Value) {
  Bytes[0]=(uint8_t)Value;Bytes[1]=(uint8_t)(Value>>8);
  Bytes[2]=(uint8_t)(Value>>16);Bytes[3]=(uint8_t)(Value>>24);
}

static uint16_t ReadLe16(const uint8_t *Bytes) {
  return (uint16_t)((uint16_t)Bytes[0]|((uint16_t)Bytes[1]<<8));
}

MTK_CCCI_STATUS MtkCcciParseMessageHeader(const void *Message,size_t MessageBytes,
                                           MTK_CCCI_MESSAGE_HEADER *Header) {
  const uint8_t *Bytes=(const uint8_t *)Message;
  MTK_CCCI_MESSAGE_HEADER Parsed;
  if(!Message || !Header)return MtkCcciInvalidParameter;
  if(MessageBytes<CCCI_HEADER_SIZE)return MtkCcciBufferTooSmall;
  Parsed.Data0=ReadLe32(Bytes);Parsed.Data1=ReadLe32(Bytes+4);
  Parsed.Channel=ReadLe16(Bytes+8);Parsed.SequenceAndAssert=ReadLe16(Bytes+10);
  Parsed.Reserved=ReadLe32(Bytes+12);
  *Header=Parsed;
  return MtkCcciSuccess;
}

static int AddSize(size_t Left,size_t Right,size_t *Sum) {
  if(!Sum || Right>SIZE_MAX-Left)return 0;
  *Sum=Left+Right;
  return 1;
}

static int RequiredBufferSize(uint32_t ReceiveBytes,uint32_t TransmitBytes,size_t *Required) {
  size_t Size=MTK_CCCI_RING_PREFIX_BYTES;
  return AddSize(Size,sizeof(MTK_CCCI_SHARED_RING),&Size) &&
         AddSize(Size,ReceiveBytes,&Size) && AddSize(Size,TransmitBytes,&Size) &&
         AddSize(Size,MTK_CCCI_RING_SUFFIX_BYTES,Required);
}

static void CopyIntoRing(volatile uint8_t *Ring,uint32_t Length,uint32_t Offset,
                         const void *Source,size_t Count) {
  const uint8_t *Bytes=(const uint8_t *)Source;
  size_t First=Count,I;
  if(First>(size_t)(Length-Offset))First=Length-Offset;
  for(I=0;I<First;I++)Ring[Offset+(uint32_t)I]=Bytes[I];
  for(I=First;I<Count;I++)Ring[I-First]=Bytes[I];
}

static void CopyFromRing(const volatile uint8_t *Ring,uint32_t Length,uint32_t Offset,
                         void *Destination,size_t Count) {
  uint8_t *Bytes=(uint8_t *)Destination;
  size_t First=Count,I;
  if(First>(size_t)(Length-Offset))First=Length-Offset;
  for(I=0;I<First;I++)Bytes[I]=Ring[Offset+(uint32_t)I];
  for(I=First;I<Count;I++)Bytes[I]=Ring[I-First];
}

static void ZeroRing(volatile uint8_t *Ring,uint32_t Length,uint32_t Offset,size_t Count) {
  size_t First=Count,I;
  if(First>(size_t)(Length-Offset))First=Length-Offset;
  for(I=0;I<First;I++)Ring[Offset+(uint32_t)I]=0U;
  for(I=First;I<Count;I++)Ring[I-First]=0U;
}

static MTK_CCCI_STATUS PacketFrameBytes(uint32_t MessageBytes,size_t *FrameBytes) {
  uint64_t Aligned;
  if(!FrameBytes || MessageBytes<CCCI_HEADER_SIZE)return MtkCcciInvalidParameter;
  Aligned=((uint64_t)MessageBytes+7U)&~UINT64_C(7);
  if(Aligned>SIZE_MAX-CCIF_HEADER_SIZE-CCIF_FOOTER_SIZE)
    return MtkCcciPacketTooLarge;
  *FrameBytes=(size_t)Aligned+CCIF_HEADER_SIZE+CCIF_FOOTER_SIZE;
  return MtkCcciSuccess;
}

typedef struct {
  uint32_t ReceiveRead,ReceiveWrite,ReceiveLength;
  uint32_t TransmitRead,TransmitWrite,TransmitLength;
  size_t Required;
  volatile uint8_t *ReceiveBuffer,*TransmitBuffer;
} MTK_CCCI_RING_SNAPSHOT;

static uint32_t ReadSharedLe32(const volatile uint8_t *Bytes) {
  return (uint32_t)Bytes[0] | ((uint32_t)Bytes[1]<<8) |
         ((uint32_t)Bytes[2]<<16) | ((uint32_t)Bytes[3]<<24);
}

static MTK_CCCI_STATUS SnapshotView(const MTK_CCCI_RING_VIEW *View,
                                    MTK_CCCI_RING_SNAPSHOT *Snapshot) {
  const volatile MTK_CCCI_SHARED_RING *Ring;
  const volatile uint8_t *Base,*Tail;
  if(!View || !Snapshot || !View->Base || !View->Shared ||
     ((uintptr_t)View->Base&3U) ||
     View->Capacity<MTK_CCCI_RING_PREFIX_BYTES+sizeof(MTK_CCCI_SHARED_RING)+MTK_CCCI_RING_SUFFIX_BYTES)
    return MtkCcciInvalidParameter;
  if(View->Shared!=(MTK_CCCI_SHARED_RING *)(View->Base+MTK_CCCI_RING_PREFIX_BYTES))
    return MtkCcciCorruptState;
  Ring=(const volatile MTK_CCCI_SHARED_RING *)View->Shared;
  MTK_CCCI_MEMORY_BARRIER();
  Snapshot->ReceiveRead=Ring->Receive.Read;
  Snapshot->ReceiveWrite=Ring->Receive.Write;
  Snapshot->ReceiveLength=Ring->Receive.Length;
  Snapshot->TransmitRead=Ring->Transmit.Read;
  Snapshot->TransmitWrite=Ring->Transmit.Write;
  Snapshot->TransmitLength=Ring->Transmit.Length;
  MTK_CCCI_MEMORY_BARRIER();
  if(Snapshot->ReceiveLength<MTK_CCCI_PACKET_MIN_BYTES ||
     Snapshot->TransmitLength<MTK_CCCI_PACKET_MIN_BYTES ||
     !RequiredBufferSize(Snapshot->ReceiveLength,Snapshot->TransmitLength,&Snapshot->Required) ||
     Snapshot->Required>View->Capacity ||
     Snapshot->ReceiveRead>=Snapshot->ReceiveLength ||
     Snapshot->ReceiveWrite>=Snapshot->ReceiveLength ||
     Snapshot->TransmitRead>=Snapshot->TransmitLength ||
     Snapshot->TransmitWrite>=Snapshot->TransmitLength)
    return MtkCcciCorruptState;
  Base=(const volatile uint8_t *)View->Base;
  Tail=Base+Snapshot->Required-MTK_CCCI_RING_SUFFIX_BYTES;
  if(ReadSharedLe32(Base)!=CCCI_BUFFER_MAGIC ||
     ReadSharedLe32(Base+4)!=CCCI_BUFFER_MAGIC ||
     ReadSharedLe32(Tail)!=CCCI_BUFFER_END_MAGIC ||
     ReadSharedLe32(Tail+4)!=CCCI_BUFFER_END_MAGIC)
    return MtkCcciCorruptState;
  Snapshot->ReceiveBuffer=(volatile uint8_t *)Ring->Buffer;
  Snapshot->TransmitBuffer=(volatile uint8_t *)(Ring->Buffer+Snapshot->ReceiveLength);
  return MtkCcciSuccess;
}

static MTK_CCCI_STATUS RingUsed(uint32_t Read,uint32_t Write,uint32_t Length,
                                uint32_t *Used) {
  if(!Used || !Length || Read>=Length || Write>=Length)return MtkCcciCorruptState;
  *Used=Write>=Read?Write-Read:Length-Read+Write;
  if(*Used>=Length)return MtkCcciCorruptState;
  return MtkCcciSuccess;
}

MTK_CCCI_STATUS MtkCcciAdvanceRxSequence(uint16_t Previous,uint16_t Current,
                                          uint8_t AssertBit,uint16_t *NextSequence) {
  if(!NextSequence || Previous>0x7FFFU || Current>0x7FFFU || AssertBit>1U)
    return MtkCcciInvalidParameter;
  if(AssertBit && Previous!=0U && ((uint16_t)(Current-Previous)&0x7FFFU)!=1U)
    return MtkCcciSequenceGap;
  *NextSequence=Current;
  return MtkCcciSuccess;
}

MTK_CCCI_STATUS MtkCcciInitialize(void *Memory,size_t Capacity,
                                   uint32_t ReceiveBytes,uint32_t TransmitBytes,
                                   MTK_CCCI_RING_VIEW *View) {
  size_t Required;
  uint8_t *Base=(uint8_t *)Memory;
  MTK_CCCI_SHARED_RING *Ring;
  MTK_CCCI_RING_VIEW Candidate;
  if(!Memory || !View || ((uintptr_t)Memory&3U) ||
     ReceiveBytes<MTK_CCCI_PACKET_MIN_BYTES || TransmitBytes<MTK_CCCI_PACKET_MIN_BYTES)
    return MtkCcciInvalidParameter;
  if(!RequiredBufferSize(ReceiveBytes,TransmitBytes,&Required))
    return MtkCcciInvalidParameter;
  if(Capacity<Required)return MtkCcciBufferTooSmall;
  memset(Base,0,Required);
  WriteLe32(Base,CCCI_BUFFER_MAGIC);WriteLe32(Base+4,CCCI_BUFFER_MAGIC);
  Ring=(MTK_CCCI_SHARED_RING *)(Base+MTK_CCCI_RING_PREFIX_BYTES);
  Ring->Receive.Length=ReceiveBytes;
  Ring->Transmit.Length=TransmitBytes;
  WriteLe32(Base+Required-MTK_CCCI_RING_SUFFIX_BYTES,CCCI_BUFFER_END_MAGIC);
  WriteLe32(Base+Required-4U,CCCI_BUFFER_END_MAGIC);
  Candidate.Base=Base;Candidate.Capacity=Capacity;Candidate.Shared=Ring;
  MTK_CCCI_MEMORY_BARRIER();
  *View=Candidate;
  return MtkCcciSuccess;
}

MTK_CCCI_STATUS MtkCcciTransmitFreeBytes(const MTK_CCCI_RING_VIEW *View,
                                          uint32_t *FreeBytes) {
  MTK_CCCI_RING_SNAPSHOT Snapshot;
  uint32_t Used;
  MTK_CCCI_STATUS Status=SnapshotView(View,&Snapshot);
  if(Status!=MtkCcciSuccess)return Status;
  if(!FreeBytes)return MtkCcciInvalidParameter;
  Status=RingUsed(Snapshot.TransmitRead,Snapshot.TransmitWrite,
      Snapshot.TransmitLength,&Used);
  if(Status==MtkCcciSuccess)*FreeBytes=Snapshot.TransmitLength-1U-Used;
  return Status;
}

MTK_CCCI_STATUS MtkCcciWrite(const MTK_CCCI_RING_VIEW *View,
                              const void *Message,uint32_t MessageBytes) {
  MTK_CCCI_RING_SNAPSHOT Snapshot;
  uint32_t Used,Next;
  size_t FrameBytes,AlignedBytes,Padding;
  uint8_t Header[CCIF_HEADER_SIZE],Footer[CCIF_FOOTER_SIZE];
  MTK_CCCI_STATUS Status=SnapshotView(View,&Snapshot);
  if(Status!=MtkCcciSuccess)return Status;
  if(!Message)return MtkCcciInvalidParameter;
  Status=PacketFrameBytes(MessageBytes,&FrameBytes);
  if(Status!=MtkCcciSuccess)return Status;
  if(FrameBytes>Snapshot.TransmitLength-1U)return MtkCcciPacketTooLarge;
  Status=RingUsed(Snapshot.TransmitRead,Snapshot.TransmitWrite,
      Snapshot.TransmitLength,&Used);
  if(Status!=MtkCcciSuccess)return Status;
  if(FrameBytes>Snapshot.TransmitLength-1U-Used)return MtkCcciNotEnoughSpace;
  WriteLe32(Header,CCIF_FRAME_MAGIC);WriteLe32(Header+4,MessageBytes);
  WriteLe32(Footer,CCIF_FRAME_END_MAGIC);WriteLe32(Footer+4,CCIF_FRAME_END_MAGIC);
  AlignedBytes=FrameBytes-CCIF_HEADER_SIZE-CCIF_FOOTER_SIZE;
  Padding=AlignedBytes-MessageBytes;
  CopyIntoRing(Snapshot.TransmitBuffer,Snapshot.TransmitLength,
      Snapshot.TransmitWrite,Header,sizeof(Header));
  Next=(uint32_t)(((uint64_t)Snapshot.TransmitWrite+sizeof(Header))%Snapshot.TransmitLength);
  CopyIntoRing(Snapshot.TransmitBuffer,Snapshot.TransmitLength,Next,Message,MessageBytes);
  Next=(uint32_t)(((uint64_t)Next+MessageBytes)%Snapshot.TransmitLength);
  ZeroRing(Snapshot.TransmitBuffer,Snapshot.TransmitLength,Next,Padding);
  Next=(uint32_t)(((uint64_t)Next+Padding)%Snapshot.TransmitLength);
  CopyIntoRing(Snapshot.TransmitBuffer,Snapshot.TransmitLength,Next,Footer,sizeof(Footer));
  Next=(uint32_t)(((uint64_t)Snapshot.TransmitWrite+FrameBytes)%Snapshot.TransmitLength);
  MTK_CCCI_MEMORY_BARRIER();
  View->Shared->Transmit.Write=Next;
  return MtkCcciSuccess;
}

static MTK_CCCI_STATUS PeekReceiveSnapshot(const MTK_CCCI_RING_SNAPSHOT *Snapshot,
                                           uint32_t *MessageBytes) {
  uint32_t Used,Header[2],Footer[2],FooterPos,Payload;
  size_t FrameBytes;
  uint8_t Bytes[CCIF_HEADER_SIZE];
  MTK_CCCI_STATUS Status;
  if(!Snapshot || !MessageBytes)return MtkCcciInvalidParameter;
  Status=RingUsed(Snapshot->ReceiveRead,Snapshot->ReceiveWrite,
      Snapshot->ReceiveLength,&Used);
  if(Status!=MtkCcciSuccess)return Status;
  if(Used==0U)return MtkCcciEmpty;
  if(Used<MTK_CCCI_PACKET_MIN_BYTES)return MtkCcciIncomplete;
  CopyFromRing(Snapshot->ReceiveBuffer,Snapshot->ReceiveLength,
      Snapshot->ReceiveRead,Bytes,sizeof(Bytes));
  Header[0]=ReadLe32(Bytes);Header[1]=ReadLe32(Bytes+4);
  if(Header[0]!=CCIF_FRAME_MAGIC)return MtkCcciBadHeader;
  Payload=Header[1];
  if(Payload<CCCI_HEADER_SIZE)return MtkCcciBadHeader;
  Status=PacketFrameBytes(Payload,&FrameBytes);
  if(Status!=MtkCcciSuccess)return MtkCcciBadHeader;
  if(FrameBytes>Snapshot->ReceiveLength-1U)return MtkCcciPacketTooLarge;
  if(FrameBytes>Used)return MtkCcciIncomplete;
  FooterPos=(uint32_t)(((uint64_t)Snapshot->ReceiveRead+FrameBytes-CCIF_FOOTER_SIZE)%Snapshot->ReceiveLength);
  CopyFromRing(Snapshot->ReceiveBuffer,Snapshot->ReceiveLength,FooterPos,Bytes,CCIF_FOOTER_SIZE);
  Footer[0]=ReadLe32(Bytes);Footer[1]=ReadLe32(Bytes+4);
  if(Footer[0]!=CCIF_FRAME_END_MAGIC || Footer[1]!=CCIF_FRAME_END_MAGIC)
    return MtkCcciBadFooter;
  *MessageBytes=Payload;
  return MtkCcciSuccess;
}

MTK_CCCI_STATUS MtkCcciPeekReceive(const MTK_CCCI_RING_VIEW *View,
                                    uint32_t *MessageBytes) {
  MTK_CCCI_RING_SNAPSHOT Snapshot;
  MTK_CCCI_STATUS Status=SnapshotView(View,&Snapshot);
  return Status==MtkCcciSuccess?PeekReceiveSnapshot(&Snapshot,MessageBytes):Status;
}

MTK_CCCI_STATUS MtkCcciReadReceive(const MTK_CCCI_RING_VIEW *View,
                                    void *Message,size_t Capacity,
                                    uint32_t *MessageBytes) {
  MTK_CCCI_RING_SNAPSHOT Snapshot;
  uint32_t Payload,Read;
  MTK_CCCI_STATUS Status;
  if(!Message || !MessageBytes)return MtkCcciInvalidParameter;
  Status=SnapshotView(View,&Snapshot);
  if(Status!=MtkCcciSuccess)return Status;
  Status=PeekReceiveSnapshot(&Snapshot,&Payload);
  if(Status!=MtkCcciSuccess)return Status;
  if(Payload>Capacity)return MtkCcciBufferTooSmall;
  Read=(uint32_t)(((uint64_t)Snapshot.ReceiveRead+CCIF_HEADER_SIZE)%Snapshot.ReceiveLength);
  CopyFromRing(Snapshot.ReceiveBuffer,Snapshot.ReceiveLength,Read,Message,Payload);
  *MessageBytes=Payload;
  return MtkCcciSuccess;
}

MTK_CCCI_STATUS MtkCcciConsumeReceive(const MTK_CCCI_RING_VIEW *View,
                                       uint32_t MessageBytes) {
  MTK_CCCI_RING_SNAPSHOT Snapshot;
  uint32_t Payload,Next;
  size_t FrameBytes;
  MTK_CCCI_STATUS Status;
  if(!View || !View->Shared)return MtkCcciInvalidParameter;
  Status=SnapshotView(View,&Snapshot);
  if(Status!=MtkCcciSuccess)return Status;
  Status=PeekReceiveSnapshot(&Snapshot,&Payload);
  if(Status!=MtkCcciSuccess)return Status;
  if(Payload!=MessageBytes)return MtkCcciInvalidParameter;
  Status=PacketFrameBytes(Payload,&FrameBytes);
  if(Status!=MtkCcciSuccess)return Status;
  Next=(uint32_t)(((uint64_t)Snapshot.ReceiveRead+FrameBytes)%Snapshot.ReceiveLength);
  MTK_CCCI_MEMORY_BARRIER();
  if(View->Shared->Receive.Read!=Snapshot.ReceiveRead)return MtkCcciCorruptState;
  View->Shared->Receive.Read=Next;
  return MtkCcciSuccess;
}

MTK_CCCI_STATUS MtkCcciReset(const MTK_CCCI_RING_VIEW *View,
                               MTK_CCCI_DIRECTION Direction) {
  MTK_CCCI_RING_SNAPSHOT Snapshot;
  MTK_CCCI_STATUS Status=SnapshotView(View,&Snapshot);
  if(Status!=MtkCcciSuccess)return Status;
  MTK_CCCI_MEMORY_BARRIER();
  if(Direction==MtkCcciReceive) {
    View->Shared->Receive.Read=0;View->Shared->Receive.Write=0;
  } else if(Direction==MtkCcciTransmit) {
    View->Shared->Transmit.Read=0;View->Shared->Transmit.Write=0;
  } else {
    return MtkCcciInvalidParameter;
  }
  MTK_CCCI_MEMORY_BARRIER();
  return MtkCcciSuccess;
}
