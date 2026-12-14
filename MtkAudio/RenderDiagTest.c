// SPDX-License-Identifier: BSD-2-Clause-Patent
/* MtkRenderDiag helpers: register lists (speaker and FM), bounded reads with
 * failures at every position, the timer schedule and the ring scan. --sample
 * prints one record with a distinct value in every field, as hex, for the
 * decoder test. */
#include "AudioRenderDiag.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static unsigned Reads,FailAt;static uint32_t Seen[64];
static int32_t AfeRead(void *C,uint32_t Offset,uint32_t *V){
  assert(C==&Reads&&V&&Reads<64);Seen[Reads++]=Offset;
  if(Reads==FailAt)return (int32_t)0xc000009c;
  *V=0x5a000000u|Offset;return 0;
}
static int32_t AmpRead(void *C,uint16_t Register,uint16_t *V){
  assert(C==&Reads&&V&&Reads<64);Seen[Reads++]=Register;
  if(Reads==FailAt)return (int32_t)0xc00000b5;
  *V=(uint16_t)(0xa500u|Register);return 0;
}
static unsigned Copies;static uint32_t LargestCopy;
static void Copy(void *To,const volatile void *From,uint32_t Bytes){
  assert(Bytes&&Bytes<=64);Copies++;if(Bytes>LargestCopy)LargestCopy=Bytes;
  memcpy(To,(const void *)From,Bytes);
}
static void Put(MTK_RENDER_DIAG_RECORD *R,unsigned Offset,uint32_t V){memcpy((unsigned char *)R+Offset,&V,4);}
static void Sample(void){
  MTK_RENDER_DIAG_RECORD R;memset(&R,0,sizeof R);
  for(unsigned Offset=0;Offset<0x0e0;Offset+=4)Put(&R,Offset,0xa0000000u+Offset/4);
  R.Magic=MTK_RENDER_DIAG_MAGIC;R.Version=MTK_RENDER_DIAG_VERSION;R.Size=sizeof R;
  for(unsigned C=0;C<2;C++){
    MTK_RENDER_DIAG_AMP_INFO *A=&R.Amp[C];
    A->ChipId=0x2113;A->ResetCode=(uint16_t)(6-C);A->ResetValue=0x55aa;A->ProfileCode=(uint16_t)C;
    A->ProfileWritten=(uint16_t)(0x30+C);A->ProfileSkipped=(uint16_t)(0x40+C);A->PowerCode=(uint16_t)(4+C);
    A->PowerRegister=0x01;A->PowerValue=(uint16_t)(0x0311+C);A->PowerUps=(uint16_t)(7+C);A->PowerStatus=0xc00000b5u+C;
  }
  MTK_RENDER_DIAG_AFE *Afe[3]={&R.AfeFound,&R.AfeRun,&R.AfeLatest};
  for(unsigned K=0;K<3;K++){
    Afe[K]->Status=0xc0000000u+K;Afe[K]->Ms=1000u*K;Afe[K]->Valid=0xffffffffu>>K;
    Afe[K]->LaterCur=0x1234000u+K;Afe[K]->LaterUs=K?2000:0;
    for(unsigned I=0;I<MTK_RENDER_DIAG_AFE_REGISTERS;I++)Afe[K]->Value[I]=((K+1)*0x11000000u)|I;
  }
  MTK_RENDER_DIAG_AMP *Amp[3]={R.AmpFound,R.AmpRun,R.AmpLatest};
  for(unsigned K=0;K<3;K++)for(unsigned C=0;C<2;C++){
    MTK_RENDER_DIAG_AMP *A=&Amp[K][C];
    A->Status=0x100u*K+C;A->Ms=500u*K+C;A->Valid=0xffffu>>(K+C);A->Reset=K?0:0x0230u+C;
    for(unsigned I=0;I<MTK_RENDER_DIAG_AMP_REGISTERS;I++)A->Value[I]=(uint16_t)(((K*2+C+1)<<12)|I);
  }
  R.Buffer.Peak=32768;R.Buffer.NonZero=1234;R.Buffer.Bytes=7680;R.Buffer.Ms=2000;
  R.StartMsSinceBoot=5000;R.StartsSinceLoad=2;R.StreamReleases=3;R.ReleaseState=3u|(1u<<8);
  for(unsigned Offset=0x418;Offset<0x458;Offset+=4)Put(&R,Offset,0xb0000000u+(Offset-0x418)/4);
  MTK_RENDER_DIAG_AFE *Fm[2]={&R.FmRun,&R.FmLatest};
  for(unsigned K=0;K<2;K++){
    Fm[K]->Status=0xc0000010u+K;Fm[K]->Ms=3000u*K+7;Fm[K]->Valid=0xfffffff0u>>K;
    Fm[K]->LaterCur=0x40000000u+K;Fm[K]->LaterUs=K?2000:0;Fm[K]->Reserved=0;
    for(unsigned I=0;I<MTK_RENDER_DIAG_AFE_REGISTERS;I++)Fm[K]->Value[I]=((K+5)*0x11000000u)|I;
  }
  const unsigned char *B=(const unsigned char *)&R;
  for(unsigned I=0;I<sizeof R;I++)printf("%02x",B[I]);
  printf("\n");
}
int main(int argc,char **argv){
  if(argc==2&&!strcmp(argv[1],"--sample")){Sample();return 0;}
  /* Register lists: ascending, aligned, inside the 8 KiB AFE window; DL1_CUR. */
  for(unsigned I=0;I<MTK_RENDER_DIAG_AFE_REGISTERS;I++){
    assert(!(MtkRenderDiagAfeOffsets[I]&3)&&MtkRenderDiagAfeOffsets[I]<0x2000);
    if(I)assert(MtkRenderDiagAfeOffsets[I]>MtkRenderDiagAfeOffsets[I-1]);
  }
  assert(MtkRenderDiagAfeOffsets[MTK_RENDER_DIAG_AFE_CUR]==0x05c&&MtkRenderDiagAfeOffsets[7]==0x040);
  assert(MtkRenderDiagAfeOffsets[31]==0x1b00&&MtkRenderDiagAfeOffsets[1]==0x004);
  for(unsigned I=0;I<MTK_RENDER_DIAG_AFE_REGISTERS;I++){
    assert(!(MtkRenderDiagFmOffsets[I]&3)&&MtkRenderDiagFmOffsets[I]<0x2000);
    if(I)assert(MtkRenderDiagFmOffsets[I]>MtkRenderDiagFmOffsets[I-1]);
  }
  assert(MtkRenderDiagFmOffsets[MTK_RENDER_DIAG_FM_CUR]==0x21c&&MtkRenderDiagFmOffsets[1]==0x004);
  assert(MtkRenderDiagFmOffsets[3]==0x20c&&MtkRenderDiagFmOffsets[15]==0x60c&&MtkRenderDiagFmOffsets[18]==0xc78);
  assert(MtkRenderDiagFmOffsets[20]==0xc80&&MtkRenderDiagFmOffsets[30]==0xca8&&MtkRenderDiagFmOffsets[31]==0x1b00);
  for(unsigned I=1;I<MTK_RENDER_DIAG_AMP_REGISTERS;I++)assert(MtkRenderDiagAmpRegisters[I]>MtkRenderDiagAmpRegisters[I-1]);
  assert(MtkRenderDiagAmpRegisters[1]==0x01&&MtkRenderDiagAmpRegisters[4]==0x04&&MtkRenderDiagAmpRegisters[5]==0x05);
  assert(MtkRenderDiagAmpRegisters[9]==0x13&&MtkRenderDiagAmpRegisters[15]==0x28);
  /* Reads: all registers in list order; a failure at any position stops there. */
  for(unsigned List=0;List<2;List++){
    const uint16_t *Offsets=List?MtkRenderDiagFmOffsets:MtkRenderDiagAfeOffsets;
    for(FailAt=0;FailAt<=MTK_RENDER_DIAG_AFE_REGISTERS;FailAt++){
      MTK_RENDER_DIAG_AFE A;memset(&A,0xee,sizeof A);Reads=0;
      if(List)MtkRenderDiagReadFm(&Reads,AfeRead,&A);else MtkRenderDiagReadAfe(&Reads,AfeRead,&A);
      unsigned Done=FailAt?FailAt-1:MTK_RENDER_DIAG_AFE_REGISTERS;
      assert(Reads==(FailAt?FailAt:MTK_RENDER_DIAG_AFE_REGISTERS));
      assert(A.Status==(FailAt?0xc000009cu:0)&&A.Valid==(Done==32?0xffffffffu:(1u<<Done)-1));
      assert(!A.LaterCur&&!A.LaterUs&&!A.Reserved);
      for(unsigned I=0;I<MTK_RENDER_DIAG_AFE_REGISTERS;I++){
        if(I<Reads)assert(Seen[I]==Offsets[I]);
        assert(A.Value[I]==(I<Done?0x5a000000u|Offsets[I]:0));
      }
    }
  }
  for(FailAt=0;FailAt<=MTK_RENDER_DIAG_AMP_REGISTERS;FailAt++){
    MTK_RENDER_DIAG_AMP A;memset(&A,0xee,sizeof A);Reads=0;
    MtkRenderDiagReadAmp(&Reads,AmpRead,&A);
    unsigned Done=FailAt?FailAt-1:MTK_RENDER_DIAG_AMP_REGISTERS;
    assert(Reads==(FailAt?FailAt:MTK_RENDER_DIAG_AMP_REGISTERS));
    assert(A.Status==(FailAt?0xc00000b5u:0)&&A.Valid==(1u<<Done)-1&&!A.Reset);
    for(unsigned I=0;I<MTK_RENDER_DIAG_AMP_REGISTERS;I++){
      if(I<Reads)assert(Seen[I]==MtkRenderDiagAmpRegisters[I]);
      assert(A.Value[I]==(I<Done?(0xa500u|MtkRenderDiagAmpRegisters[I]):0));
    }
  }
  /* No reader: cleared, marked not read, nothing called. */
  {MTK_RENDER_DIAG_AFE A;memset(&A,0xee,sizeof A);Reads=0;MtkRenderDiagReadAfe(&Reads,NULL,&A);
   assert(A.Status==0xc000000du&&!A.Valid&&!A.Value[0]&&!A.Value[31]&&!A.LaterUs&&!Reads);
   MTK_RENDER_DIAG_AMP M;memset(&M,0xee,sizeof M);MtkRenderDiagReadAmp(&Reads,NULL,&M);
   assert(M.Status==0xc000000du&&!M.Valid&&!M.Reset&&!M.Value[15]&&!Reads);
   MtkRenderDiagReadAfe(&Reads,AfeRead,NULL);MtkRenderDiagReadAmp(&Reads,AmpRead,NULL);assert(!Reads);
   memset(&A,0xee,sizeof A);MtkRenderDiagReadFm(&Reads,NULL,&A);
   assert(A.Status==0xc000000du&&!A.Valid&&!A.Value[0]&&!A.Value[31]&&!A.LaterUs&&!Reads);
   MtkRenderDiagReadFm(&Reads,AfeRead,NULL);assert(!Reads);}
  /* Timer: every 2 s up to 20 s, then every 30 s; saturates. */
  static const uint32_t Due[][2]={{0,2000},{1,2000},{1999,2000},{2000,4000},{2001,4000},{17999,18000},
    {18000,20000},{19999,20000},{20000,50000},{25000,50000},{49999,50000},{50000,80000},{80001,110000},
    {0xfffffff0u,0xfffffffeu},{0xffffffffu,0xfffffffeu}};
  for(unsigned I=0;I<sizeof Due/sizeof Due[0];I++)assert(MtkRenderDiagNextDue(Due[I][0])==Due[I][1]);
  for(uint32_t Ms=0;Ms<4000000u;Ms+=997){
    uint32_t N=MtkRenderDiagNextDue(Ms);assert(N>Ms&&N-Ms<=(Ms<20000u?2000u:30000u));
  }
  /* Ring scan: S16 magnitude peak (including -32768), nonzero samples, the
   * odd trailing byte ignored, copies of at most 64 bytes covering the ring. */
  {
    static unsigned char Ring[1001];memset(Ring,0,sizeof Ring);
    Ring[10]=0x00;Ring[11]=0x80; /* -32768 */
    Ring[200]=0x34;Ring[201]=0x12;Ring[998]=0xff;Ring[999]=0xff;Ring[1000]=0x7f; /* last byte odd */
    MTK_RENDER_DIAG_BUFFER B;memset(&B,0xee,sizeof B);Copies=LargestCopy=0;
    MtkRenderDiagScan(Copy,Ring,sizeof Ring,&B);
    assert(B.Peak==32768&&B.NonZero==3&&B.Bytes==1000&&Copies==16&&LargestCopy==64&&B.Ms==0xeeeeeeeeu);
    memset(Ring,0,sizeof Ring);Copies=0;MtkRenderDiagScan(Copy,Ring,64,&B);
    assert(!B.Peak&&!B.NonZero&&B.Bytes==64&&Copies==1);
    Ring[0]=1;MtkRenderDiagScan(Copy,Ring,1,&B);assert(!B.Bytes&&!B.NonZero&&Copies==1);
    MtkRenderDiagScan(NULL,Ring,64,&B);assert(!B.Bytes&&!B.Peak);
    MtkRenderDiagScan(Copy,NULL,64,&B);assert(!B.Bytes&&Copies==1);
    MtkRenderDiagScan(Copy,Ring,64,NULL);assert(Copies==1);
  }
  puts("MtkRenderDiag: speaker and FM register lists, bounded reads with every failure position, timer schedule and ring scan passed");
  return 0;
}
