// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "SpeechPath.h"
// MT6789 hostless speech. See SPEECH.md for the stock .ko and source evidence.
namespace {
constexpr uint32_t Pcm=0x53c,Format=0x46u|(3u<<3),Enable=1;
constexpr uint32_t Receive=1u<<14,Receive2=1u<<21;
constexpr uint32_t Left=1u<<3,Right=1u<<4;
enum Step {Mode,DlLeft,DlRight,UlLeft,UlRight,Run,Count};
struct Field {uint32_t Address,Mask;};
Field At(bool Wired,unsigned Index){
 const Field Fields[]={{Pcm,~Enable},{Wired?0x02cu:0x020u,Receive},
                       {Wired?0x030u:0x024u,Receive},{0x460,Left},{0x464,Right},{Pcm,Enable}};
 return Fields[Index];
}
NTSTATUS Exact(int32_t S){return S>0?STATUS_DEVICE_NOT_READY:(NTSTATUS)S;}
NTSTATUS Expect(const MTK_AFE_FORMAT_IO &Io,uint32_t A,uint32_t Mask,uint32_t Value){
 uint32_t V=0;
 NTSTATUS S=Exact(Io.Read32(Io.Context,A,&V));
 if(S)return S;
 return (V&Mask)==Value?STATUS_SUCCESS:STATUS_DEVICE_NOT_READY;
}
NTSTATUS Update(const MTK_AFE_FORMAT_IO &Io,Field F,uint32_t Value){
 uint32_t Old=0;
 NTSTATUS S=Exact(Io.Read32(Io.Context,F.Address,&Old));
 if(S)return S;
 if(F.Address==Pcm&&F.Mask==~Enable&&(Old&Enable))return STATUS_DEVICE_BUSY;
 if((Old&F.Mask)==Value)return STATUS_SUCCESS;
 S=Exact(Io.Write32(Io.Context,F.Address,(Old&~F.Mask)|Value));
 return S?S:Expect(Io,F.Address,F.Mask,Value);
}
}
NTSTATUS MtkSpeechPath::Check(const MTK_AFE_FORMAT_IO &Io,bool Powered,bool Live) const{
 if(!Io.Read32||!Io.Write32)return STATUS_INVALID_PARAMETER;
 // AFE powered. Only FM's unrelated VUL2 may be active. Exclude stale PCM2
 // fan-out to record memifs, the other sink, I2S1 and echo-reference inputs.
 const Field Clear[]={{0,4},{0x1b00,~(1u<<19)},{0x944,~0u},{0x948,~0u},
   {0x47c,~0u},{0x4b0,~0u},{0x960,~0u},{0x964,~0u},
   {0x044,Receive},{0x0bc,Receive},{0x44c,Receive},{0xd78,Receive},{0xd7c,Receive},
   {0x4bc,Receive},{0x4c0,Receive|Receive2},
   {Wired?0x020u:0x02cu,Receive},{Wired?0x024u:0x030u,Receive|Receive2},
   {Wired?0x90cu:0x900u,~0u},{Wired?0x910u:0x904u,~0u}};
 for(auto F:Clear){
  NTSTATUS S=Expect(Io,F.Address,F.Mask,0);if(S)return S;
 }
 NTSTATUS S=Expect(Io,0x010,1,1);if(S)return S;
 // The ordinary backend enables its DL1 taps, but DL1 itself must be off.
 for(unsigned I=DlLeft;I<=UlRight;++I){
  Field F=At(Wired,I);
  uint32_t Want=Powered&&I<=DlRight?(1u<<(I==DlLeft?5:6)):0;
  if(Live&&(I<=DlRight||!Muted))Want|=F.Mask;
  S=Expect(Io,F.Address,~0u,Want);if(S)return S;
 }
 if(Powered){
  S=Expect(Io,0,1u<<24,0);if(S)return S;
  S=Expect(Io,0x124,1,1);if(S)return S;
  S=Expect(Io,0xe40,0xff,0x31);if(S)return S;
  S=Expect(Io,0x114,0xf0001u,0x60001u);if(S)return S;
  if(!Wired){
   S=Expect(Io,0,(1u<<9)|(1u<<18),0);if(S)return S;
   S=Expect(Io,0xdd0,2,2);if(S)return S;
   S=Expect(Io,0x3f4,0xfff7u,0x435u);if(S)return S;
  }
  S=Wired?Expect(Io,0x108,0xf0001801u,0x80001801u):Expect(Io,0x040,0x1f0bu,0x1a0bu);
  if(S)return S;
 }else{
  S=Expect(Io,0x114,1,0);if(S)return S;
  S=Expect(Io,Wired?0x108:0x040,1,0);if(S)return S;
 }
 // Never commandeer a live DAI, loopback mode or nonstandard clock source.
 if(Live)return Expect(Io,Pcm,~0u,Format|Enable);
 uint32_t Idle=0;
 S=Exact(Io.Read32(Io.Context,Pcm,&Idle));if(S)return S;
 return !Idle||(Idle&~0x18u)==0x46u?STATUS_SUCCESS:STATUS_DEVICE_BUSY;
}
NTSTATUS MtkSpeechPath::Probe(const MTK_AFE_FORMAT_IO &Io) const{
 return Pending?STATUS_DEVICE_BUSY:Check(Io,false,false);
}
NTSTATUS MtkSpeechPath::Connect(const MTK_AFE_FORMAT_IO &Io){
 if(Pending)return STATUS_DEVICE_BUSY;
 NTSTATUS S=Check(Io,true,false);if(S)return S;
 S=Exact(Io.Read32(Io.Context,Pcm,&Original));if(S)return S;
 if(Original&&(Original&~0x18u)!=0x46u)return STATUS_DEVICE_BUSY;
 Muted=false;
 for(unsigned I=0;I<Count;++I){
  Field F=At(Wired,I);
  Pending|=1u<<I;
  S=Update(Io,F,I==Mode?Format:F.Mask);if(S)return S;
 }
 return Verify(Io);
}
NTSTATUS MtkSpeechPath::Verify(const MTK_AFE_FORMAT_IO &Io) const{
 return Pending==(1u<<Count)-1u?Check(Io,true,true):STATUS_DEVICE_NOT_READY;
}
NTSTATUS MtkSpeechPath::Mute(const MTK_AFE_FORMAT_IO &Io,bool EnableMute){
 NTSTATUS S=Verify(Io);if(S)return S;
 for(unsigned I=UlLeft;I<=UlRight;++I){
  Field F=At(Wired,I);
  S=Update(Io,F,EnableMute?0:F.Mask);if(S)return S;
 }
 Muted=EnableMute;
 return Verify(Io);
}
NTSTATUS MtkSpeechPath::Disconnect(const MTK_AFE_FORMAT_IO &Io){
 if(!Io.Read32||!Io.Write32)return STATUS_INVALID_PARAMETER;
 NTSTATUS First=STATUS_SUCCESS;
 for(unsigned I=Count;I!=0;){
  --I;
  if(!(Pending&(1u<<I)))continue;
  // Disconnect both microphone taps even if PCM2_EN could not be cleared.
  // Do not reprogram the clock/format while a stop is unconfirmed.
  if(I==Mode&&(Pending&(1u<<Run)))continue;
  NTSTATUS S=Update(Io,At(Wired,I),I==Mode?Original:0);
  if(!S)Pending&=~(1u<<I);
  else if(!First)First=S;
 }
 return First;
}
