// SPDX-License-Identifier: BSD-2-Clause-Patent
// Exercise the MT6789 mixer with the real output sequences and a fake AFE.
#include "SpeechPath.h"
extern "C" {
#include "AfeBringup.h"
}
#include <array>
#include <cassert>
#include <cstdio>
#include <utility>
#include <vector>
using Write=std::pair<uint32_t,uint32_t>;
struct Bank {
 std::array<uint32_t,2048> Reg{};
 std::vector<Write> Log;
 unsigned Calls=0,Fail=0,IgnoreWrite=0;
 int32_t Error=STATUS_IO_TIMEOUT;
 uint32_t &operator[](uint32_t A){assert(A<0x2000&&!(A&3));return Reg[A/4];}
 static int32_t Read32(void *C,uint32_t A,uint32_t *V){
  auto &B=*static_cast<Bank *>(C);
  if(++B.Calls==B.Fail)return B.Error;
  *V=B[A];return 0;
 }
 static int32_t Write32(void *C,uint32_t A,uint32_t V){
  auto &B=*static_cast<Bank *>(C);
  B.Log.emplace_back(A,V);
  // A timeout is ambiguous. Model a write landing before the error.
  if(B.Log.size()!=B.IgnoreWrite)B[A]=V;
  return ++B.Calls==B.Fail?B.Error:0;
 }
 MTK_AFE_FORMAT_IO Io(){return {this,Read32,Write32};}
 void ResetLog(){Log.clear();Calls=Fail=IgnoreWrite=0;}
 void Ready(MtkSpeechPath &Path){
  auto I=Io();
  assert(MtkAfePowerOn(&I).Completed);
  (*this)[0x53c]=0x4e; // idle 16 kHz DAI
  (*this)[0x1b00]=1u<<19; // unrelated FM capture
  assert(!Path.Probe(I));
  (*this)[0x124]=1;(*this)[0x114]=0x60401;(*this)[0xe40]=0x31;
  if(Path.Wired){
   assert(MtkAfeHeadphoneEnable(&I,48000).Completed);
   assert(MtkAfeHeadphoneSetMute(&I,0).Completed);
  }else assert(MtkAfeSpeakerEnable(&I,48000).Completed);
  ResetLog();
 }
};
int main(){
 unsigned Injected=0;
 for(bool Wired:{false,true}){
  MtkSpeechPath Path;Path.Wired=Wired;
  Bank B;B.Ready(Path);auto Io=B.Io();
  const auto Idle=B.Reg;
  const uint32_t L=Wired?0x2c:0x20,R=L+4;
  for(auto A:{0x460u,0x464u,0x944u,0x948u,0x47cu,0x4b0u,0x960u,0x964u,
              0x44u,0xbcu,0x44cu,0xd78u,0xd7cu,0x4bcu,0x4c0u,0x1b00u,L,R}){
   B[A]|=1u<<14;
   assert(Path.Connect(Io)<0&&!Path.Pending&&B.Log.empty());B.Reg=Idle;
  }
  for(auto A:{0x10u,0x114u,0x124u,0xe40u,Wired?0x108u:0x040u,0x53cu}){
   B[A]^=1;
   assert(Path.Connect(Io)<0&&!Path.Pending&&B.Log.empty());B.Reg=Idle;
  }
  B[0x53c]|=1u<<22;
  assert(Path.Connect(Io)<0&&!Path.Pending&&B.Log.empty());B.Reg=Idle;
  B.ResetLog();assert(!Path.Connect(Io));
  const unsigned On=B.Calls;
  const std::vector<Write> Start={{0x53c,0x5e},{L,0x4020},{R,0x4040},{0x460,8},{0x464,16},{0x53c,0x5f}};
  assert(B.Log==Start);
  assert(Path.Connect(Io)==STATUS_DEVICE_BUSY);
  assert(!Path.Verify(Io));
  assert(!Path.Mute(Io,true)&&Path.Muted&&!B[0x460]&&!B[0x464]&&B[L]==0x4020);
  assert(!Path.Mute(Io,false)&&!Path.Muted&&B[0x460]==8&&B[0x464]==16);
  B.ResetLog();assert(!Path.Disconnect(Io));
  const unsigned Off=B.Calls;
  const std::vector<Write> Stop={{0x53c,0x5e},{0x464,0},{0x460,0},{R,64},{L,32},{0x53c,0x4e}};
  assert(B.Log==Stop&&B.Reg==Idle&&!Path.Pending);
  assert(!Path.Disconnect(Io)&&B.Calls==Off&&Path.Verify(Io)<0);
  // Inject every read, write and readback failure including informational
  // statuses. A second stop recovers exactly the fields still owned.
  for(int32_t Error:{STATUS_IO_TIMEOUT,STATUS_PENDING}){
   B.Error=Error;
   for(unsigned I=1;I<=On;++I){
    B.ResetLog();B.Fail=I;
    assert(Path.Connect(Io)<0);
    B.Fail=0;assert(!Path.Disconnect(Io)&&B.Reg==Idle&&!Path.Pending);++Injected;
   }
   for(unsigned I=1;I<=Off;++I){
    B.ResetLog();assert(!Path.Connect(Io));
    B.ResetLog();B.Fail=I;
    assert(Path.Disconnect(Io)<0&&Path.Pending);
    B.Fail=0;assert(!Path.Disconnect(Io)&&B.Reg==Idle&&!Path.Pending);++Injected;
   }
  }
  for(unsigned I=1;I<=6;++I){
   B.ResetLog();B.IgnoreWrite=I;
   assert(Path.Connect(Io)<0);
   assert(!Path.Disconnect(Io)&&B.Reg==Idle&&!Path.Pending);++Injected;
  }
  B.ResetLog();assert(!Path.Connect(Io));
  B.ResetLog();B.IgnoreWrite=2;
  assert(Path.Mute(Io,true)<0);
  B[L]|=0x100; // unrelated field changed after acquisition
  assert(!Path.Disconnect(Io)&&B[L]==0x120&&!Path.Pending);
  B[L]&=~0x100u;assert(B.Reg==Idle);
  if(Wired)assert(MtkAfeHeadphoneDisable(&Io).Completed);
  else assert(MtkAfeSpeakerDisable(&Io).Completed);
  assert(!B[L]&&!B[R]&&B[0x1b00]==(1u<<19));
 }
 std::printf("SpeechPath: both outputs, mute, restoration and %u injected failures passed\n",Injected);
}
