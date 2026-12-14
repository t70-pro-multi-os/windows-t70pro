/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "CcciRing.h"
#include "CcciNet.h"
#include <stdio.h>
#include <string.h>

static unsigned Checks,Failures;
#define CHECK(X) do {++Checks;if(!(X)&&!Failures)Failures=__LINE__;} while(0)

typedef union { uint64_t Align; uint8_t Bytes[512]; } ALIGNED_MEMORY;

static void PutRing(uint8_t *Ring,uint32_t Length,uint32_t Offset,
                    const void *Source,size_t Bytes) {
  size_t First=Bytes;
  if(First>(size_t)(Length-Offset))First=Length-Offset;
  if(First)memcpy(Ring+Offset,Source,First);
  if(Bytes>First)memcpy(Ring,(const uint8_t *)Source+First,Bytes-First);
}
static void PutLe32(uint8_t *p,uint32_t v) {
  p[0]=(uint8_t)v;p[1]=(uint8_t)(v>>8);p[2]=(uint8_t)(v>>16);p[3]=(uint8_t)(v>>24);
}
static void PublishRx(MTK_CCCI_RING_VIEW *View,uint32_t Offset,
                      const uint8_t *Message,uint32_t MessageBytes) {
  uint8_t Header[8],Footer[8],Pad[8]={0};
  uint32_t Length=View->Shared->Receive.Length;
  size_t Aligned=((size_t)MessageBytes+7U)&~(size_t)7U;
  size_t Padding=Aligned-MessageBytes;
  PutLe32(Header,MTK_CCIF_PACKET_HEADER);PutLe32(Header+4,MessageBytes);
  PutLe32(Footer,MTK_CCIF_PACKET_FOOTER);PutLe32(Footer+4,MTK_CCIF_PACKET_FOOTER);
  PutRing(View->Shared->Buffer,Length,Offset,Header,sizeof(Header));
  Offset=(uint32_t)(((uint64_t)Offset+sizeof(Header))%Length);
  PutRing(View->Shared->Buffer,Length,Offset,Message,MessageBytes);
  Offset=(uint32_t)(((uint64_t)Offset+MessageBytes)%Length);
  PutRing(View->Shared->Buffer,Length,Offset,Pad,Padding);
  Offset=(uint32_t)(((uint64_t)Offset+Padding)%Length);
  PutRing(View->Shared->Buffer,Length,Offset,Footer,sizeof(Footer));
  size_t Frame=16U+Aligned;
  View->Shared->Receive.Write=(uint32_t)(((uint64_t)View->Shared->Receive.Read+Frame)%Length);
}
static uint32_t GetLe32(const uint8_t *p) {
  return (uint32_t)p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24);
}
static void TestInitialize(void) {
  ALIGNED_MEMORY Storage;MTK_CCCI_RING_VIEW View={0};
  CHECK(MtkCcciInitialize(Storage.Bytes,167,64,64,&View)==MtkCcciBufferTooSmall);
  CHECK(MtkCcciInitialize(Storage.Bytes,sizeof(Storage.Bytes),0,64,&View)==MtkCcciInvalidParameter);
  CHECK(MtkCcciInitialize(Storage.Bytes,sizeof(Storage.Bytes),64,64,&View)==MtkCcciSuccess);
  CHECK(View.Shared && View.Shared->Receive.Length==64 && View.Shared->Transmit.Length==64);
  CHECK(GetLe32(Storage.Bytes)==MTK_CCCI_RBF_HEADER && GetLe32(Storage.Bytes+4)==MTK_CCCI_RBF_HEADER);
  CHECK(GetLe32(Storage.Bytes+160)==MTK_CCCI_RBF_FOOTER && GetLe32(Storage.Bytes+164)==MTK_CCCI_RBF_FOOTER);
  uint32_t FreeBytes=0;
  CHECK(MtkCcciTransmitFreeBytes(&View,&FreeBytes)==MtkCcciSuccess && FreeBytes==63U);
  CHECK(MtkCcciReset(&View,(MTK_CCCI_DIRECTION)99)==MtkCcciInvalidParameter);
  MTK_CCCI_RING_VIEW ShortView=View;ShortView.Capacity=4;
  uint32_t Length=0;
  CHECK(MtkCcciPeekReceive(&ShortView,&Length)==MtkCcciInvalidParameter);
}
static void TestTransmitWrapAndBackpressure(void) {
  ALIGNED_MEMORY Storage;MTK_CCCI_RING_VIEW View={0};uint8_t Message[40];uint32_t Free;
  for(unsigned i=0;i<sizeof(Message);++i)Message[i]=(uint8_t)(i+1U);
  CHECK(MtkCcciInitialize(Storage.Bytes,sizeof(Storage.Bytes),64,64,&View)==MtkCcciSuccess);
  View.Shared->Transmit.Read=56;View.Shared->Transmit.Write=56;
  CHECK(MtkCcciWrite(&View,Message,17)==MtkCcciSuccess);
  CHECK(View.Shared->Transmit.Write==32);
  uint8_t Wrapped[40];
  for(unsigned i=0;i<sizeof(Wrapped);++i)Wrapped[i]=Storage.Bytes[32+64+((56U+i)%64U)];
  CHECK(GetLe32(Wrapped)==MTK_CCIF_PACKET_HEADER && GetLe32(Wrapped+4)==17U);
  CHECK(memcmp(Wrapped+8,Message,17)==0);
  for(unsigned i=25;i<32;++i)CHECK(Wrapped[i]==0U);
  CHECK(GetLe32(Wrapped+32)==MTK_CCIF_PACKET_FOOTER &&
        GetLe32(Wrapped+36)==MTK_CCIF_PACKET_FOOTER);
  CHECK(MtkCcciWrite(&View,Message,40)==MtkCcciNotEnoughSpace);
  View.Shared->Transmit.Read=View.Shared->Transmit.Write;
  CHECK(MtkCcciTransmitFreeBytes(&View,&Free)==MtkCcciSuccess && Free==63U);
  CHECK(MtkCcciWrite(&View,Message,40)==MtkCcciSuccess);
  CHECK(MtkCcciWrite(&View,Message,16)==MtkCcciNotEnoughSpace);
  CHECK(MtkCcciReset(&View,MtkCcciTransmit)==MtkCcciSuccess &&
        View.Shared->Transmit.Read==0 && View.Shared->Transmit.Write==0);
  CHECK(MtkCcciWrite(&View,Message,15)==MtkCcciInvalidParameter);
}
static void TestReceiveWrapAndConsume(void) {
  ALIGNED_MEMORY Storage;MTK_CCCI_RING_VIEW View={0};uint8_t Source[20],Out[20],Small[19];
  uint32_t MessageBytes=0xA5A5U;
  for(unsigned i=0;i<sizeof(Source);++i)Source[i]=(uint8_t)(0x80U+i);
  memset(Out,0xCC,sizeof(Out));memset(Small,0xCC,sizeof(Small));
  CHECK(MtkCcciInitialize(Storage.Bytes,sizeof(Storage.Bytes),64,64,&View)==MtkCcciSuccess);
  View.Shared->Receive.Read=56;View.Shared->Receive.Write=56;
  PublishRx(&View,56,Source,sizeof(Source));
  CHECK(View.Shared->Receive.Write==32U);
  CHECK(MtkCcciPeekReceive(&View,&MessageBytes)==MtkCcciSuccess && MessageBytes==20U);
  CHECK(MtkCcciReadReceive(&View,Small,sizeof(Small),&MessageBytes)==MtkCcciBufferTooSmall &&
        MessageBytes==20U && Small[0]==0xCCU && View.Shared->Receive.Read==56U);
  MessageBytes=0;
  CHECK(MtkCcciReadReceive(&View,Out,sizeof(Out),&MessageBytes)==MtkCcciSuccess &&
        MessageBytes==sizeof(Source) && memcmp(Out,Source,sizeof(Source))==0 &&
        View.Shared->Receive.Read==56U);
  CHECK(MtkCcciConsumeReceive(&View,19U)==MtkCcciInvalidParameter && View.Shared->Receive.Read==56U);
  CHECK(MtkCcciConsumeReceive(&View,20U)==MtkCcciSuccess && View.Shared->Receive.Read==32U);
  CHECK(MtkCcciPeekReceive(&View,&MessageBytes)==MtkCcciEmpty);
}
static void TestMessageHeader(void) {
  uint8_t Bytes[16];MTK_CCCI_MESSAGE_HEADER Header={0};
  PutLe32(Bytes,0x11223344U);PutLe32(Bytes+4,0xAABBCCDDU);
  Bytes[8]=20U;Bytes[9]=0U;
  Bytes[10]=0x34U;Bytes[11]=0x92U; /* sequence 0x1234 with assert bit */
  PutLe32(Bytes+12,0xDEADBEEFU);
  CHECK(MtkCcciParseMessageHeader(Bytes,15,&Header)==MtkCcciBufferTooSmall && Header.Data0==0U);
  CHECK(MtkCcciParseMessageHeader(Bytes,sizeof(Bytes),&Header)==MtkCcciSuccess &&
        Header.Data0==0x11223344U && Header.Data1==0xAABBCCDDU &&
        Header.Channel==20U && (Header.SequenceAndAssert&MTK_CCCI_SEQUENCE_MASK)==0x1234U &&
        (Header.SequenceAndAssert&MTK_CCCI_ASSERT_MASK)!=0U && Header.Reserved==0xDEADBEEFU);
  CHECK(MtkCcciParseMessageHeader(NULL,sizeof(Bytes),&Header)==MtkCcciInvalidParameter);
}
static void TestSequenceChecks(void) {
  uint16_t Next=0xA55AU;
  CHECK(MtkCcciAdvanceRxSequence(0U,7U,1U,&Next)==MtkCcciSuccess && Next==7U);
  CHECK(MtkCcciAdvanceRxSequence(7U,8U,1U,&Next)==MtkCcciSuccess && Next==8U);
  Next=0xA55AU;
  CHECK(MtkCcciAdvanceRxSequence(8U,10U,1U,&Next)==MtkCcciSequenceGap && Next==0xA55AU);
  CHECK(MtkCcciAdvanceRxSequence(8U,10U,0U,&Next)==MtkCcciSuccess && Next==10U);
  CHECK(MtkCcciAdvanceRxSequence(0x7FFFU,0U,1U,&Next)==MtkCcciSuccess && Next==0U);
  Next=0xA55AU;
  CHECK(MtkCcciAdvanceRxSequence(0x8000U,0U,1U,&Next)==MtkCcciInvalidParameter && Next==0xA55AU);
  CHECK(MtkCcciAdvanceRxSequence(0U,0U,2U,&Next)==MtkCcciInvalidParameter && Next==0xA55AU);
}
static void TestMalformedFramesAndState(void) {
  ALIGNED_MEMORY Storage;MTK_CCCI_RING_VIEW View={0};uint32_t Length=0xA5A5U;
  CHECK(MtkCcciInitialize(Storage.Bytes,sizeof(Storage.Bytes),64,64,&View)==MtkCcciSuccess);
  View.Shared->Receive.Write=8;
  CHECK(MtkCcciPeekReceive(&View,&Length)==MtkCcciIncomplete && Length==0xA5A5U);
  View.Shared->Receive.Read=0;View.Shared->Receive.Write=32;
  memset(View.Shared->Buffer,0,32);PutLe32(View.Shared->Buffer,1U);
  CHECK(MtkCcciPeekReceive(&View,&Length)==MtkCcciBadHeader);
  View.Shared->Receive.Read=0;View.Shared->Receive.Write=32;
  PutLe32(View.Shared->Buffer,MTK_CCIF_PACKET_HEADER);PutLe32(View.Shared->Buffer+4,8U);
  CHECK(MtkCcciPeekReceive(&View,&Length)==MtkCcciBadHeader);
  PutLe32(View.Shared->Buffer+4,16U);
  PutLe32(View.Shared->Buffer+24,0U);PutLe32(View.Shared->Buffer+28,0U);
  CHECK(MtkCcciPeekReceive(&View,&Length)==MtkCcciBadFooter);
  PutLe32(View.Shared->Buffer+24,MTK_CCIF_PACKET_FOOTER);PutLe32(View.Shared->Buffer+28,MTK_CCIF_PACKET_FOOTER);
  PutLe32(View.Shared->Buffer+4,0xFFFFFFF8U);
  CHECK(MtkCcciPeekReceive(&View,&Length)==MtkCcciPacketTooLarge);
  View.Shared->Receive.Read=64;
  CHECK(MtkCcciPeekReceive(&View,&Length)==MtkCcciCorruptState);
  View.Shared->Receive.Read=0;Storage.Bytes[0]^=1U;
  CHECK(MtkCcciPeekReceive(&View,&Length)==MtkCcciCorruptState);
}
static void TestNetworkChannels(void) {
  static const uint32_t Expected[22][3] = {
    {20U,22U,64U},{24U,26U,65U},{28U,30U,30U},{69U,71U,71U},
    {74U,76U,76U},{79U,81U,81U},{84U,86U,86U},{89U,91U,93U},
    {MTK_CCCI_NET_INVALID_CHANNEL,MTK_CCCI_NET_INVALID_CHANNEL,MTK_CCCI_NET_INVALID_CHANNEL},
    {103U,105U,105U},{108U,110U,110U},{113U,115U,115U},{118U,120U,120U},
    {123U,125U,125U},{128U,130U,130U},{133U,135U,135U},{138U,140U,140U},
    {143U,145U,145U},{148U,150U,150U},{153U,155U,155U},{158U,160U,160U},
    {96U,98U,100U}
  };
  MTK_CCCI_NET_CHANNELS Channels;
  for (uint32_t i=0;i<MTK_CCCI_NET_CHANNEL_COUNT;++i) {
    CHECK(MtkCcciGetCcmniChannels(i,1U,&Channels)==MtkCcciNetSuccess);
    CHECK(Channels.Rx==Expected[i][0] && Channels.Tx==Expected[i][1] &&
          Channels.DlAck==Expected[i][2]);
    CHECK(Channels.RxAck==MTK_CCCI_NET_NO_ACK_CHANNEL &&
          Channels.TxAck==MTK_CCCI_NET_NO_ACK_CHANNEL);
    CHECK(Channels.MultiQueue==(uint8_t)(i!=8U && i!=21U));
    CHECK(MtkCcciGetCcmniChannels(i,0U,&Channels)==MtkCcciNetSuccess);
    CHECK(Channels.MultiQueue==0U);
    if (i!=8U) {
      uint32_t Found=UINT32_C(0xA5A5A5A5);
      CHECK(MtkCcciFindCcmniIndexByRxChannel((uint16_t)Expected[i][0],&Found)==MtkCcciNetSuccess &&
            Found==i);
      Found=UINT32_C(0xA5A5A5A5);
      CHECK(MtkCcciFindCcmniIndexByTxChannel((uint16_t)Expected[i][1],&Found)==MtkCcciNetSuccess &&
            Found==i);
    }
  }
  uint32_t Found=UINT32_C(0xA5A5A5A5);
  CHECK(MtkCcciFindCcmniIndexByRxChannel(UINT16_MAX,&Found)==MtkCcciNetNoChannel &&
        Found==UINT32_C(0xA5A5A5A5));
  CHECK(MtkCcciFindCcmniIndexByTxChannel(UINT16_MAX,&Found)==MtkCcciNetNoChannel &&
        Found==UINT32_C(0xA5A5A5A5));
  CHECK(MtkCcciFindCcmniIndexByRxChannel(20U,NULL)==MtkCcciNetInvalidParameter);
  CHECK(MtkCcciFindCcmniIndexByTxChannel(22U,NULL)==MtkCcciNetInvalidParameter);
  memset(&Channels,0xA5,sizeof(Channels));
  CHECK(MtkCcciGetCcmniChannels(22U,1U,&Channels)==MtkCcciNetNoChannel);
  CHECK(Channels.Rx==UINT32_C(0xA5A5A5A5));
  CHECK(MtkCcciGetCcmniChannels(0U,2U,&Channels)==MtkCcciNetInvalidParameter);
  CHECK(MtkCcciGetCcmniChannels(0U,1U,NULL)==MtkCcciNetInvalidParameter);
}

int main(void) {
  TestInitialize();TestTransmitWrapAndBackpressure();TestReceiveWrapAndConsume();
  TestMessageHeader();TestSequenceChecks();TestMalformedFramesAndState();
  TestNetworkChannels();
  if(Failures){printf("CcciRingAndNetTest failed at line %u, checks=%u\n",Failures,Checks);return 1;}
  printf("CcciRingAndNetTest passed, checks=%u\n",Checks);return 0;
}
