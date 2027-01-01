/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host tests for GptView.c, and two image tools for the virtual PC test:
 *   GptViewTests                      unit tests
 *   GptViewTests --show IMG BLOCK     write the view Windows would read into IMG
 *   GptViewTests --restore IMG BLOCK  take the masks off IMG as MtkUfs writes do */
#include "GptView.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned Failures, Checks;
#define CHECK(X) do { Checks++; if(!(X)) { Failures++; fprintf(stderr,"%s:%d: %s\n",__FILE__,__LINE__,#X); } } while(0)

static const uint8_t BasicData[16]={0xa2,0xa0,0xd0,0xeb,0xe5,0xb9,0x33,0x44,0x87,0xc0,0x68,0xb6,0xb7,0x26,0x99,0xc7};
static const uint8_t Esp[16]={0x28,0x73,0x2a,0xc1,0x1f,0xf8,0xd2,0x11,0xba,0x4b,0x00,0xa0,0xc9,0x3e,0xc9,0x3b};

static uint32_t G32(const uint8_t *P) { return (uint32_t)P[0]|((uint32_t)P[1]<<8)|((uint32_t)P[2]<<16)|((uint32_t)P[3]<<24); }
static uint64_t G64(const uint8_t *P) { return (uint64_t)G32(P)|((uint64_t)G32(P+4)<<32); }
static void P32(uint8_t *P, uint32_t V) { unsigned I; for(I=0;I<4;I++) P[I]=(uint8_t)(V>>(8*I)); }
static void P64(uint8_t *P, uint64_t V) { unsigned I; for(I=0;I<8;I++) P[I]=(uint8_t)(V>>(8*I)); }

typedef struct {
  uint32_t Block, Count, ArrayBlocks;
  uint64_t Blocks;
  uint8_t *Disk;
} DISK;
static uint8_t *At(DISK *D, uint64_t Lba) { return D->Disk+Lba*D->Block; }
static void Name(uint8_t *E, const char *N) { unsigned I; for(I=0;N[I] && I<36;I++) E[56+2*I]=(uint8_t)N[I]; }
static void Entry(uint8_t *E, const uint8_t *Type, unsigned Id, uint64_t First, uint64_t Last, uint64_t Attr, const char *N) {
  memset(E,0,MTK_GPT_ENTRY_BYTES); memcpy(E,Type,16);
  P32(E+16,0x10000000U+Id); E[20]=(uint8_t)Id; E[31]=0x5a;
  P64(E+32,First); P64(E+40,Last); P64(E+48,Attr); Name(E,N);
}
static void Header(DISK *D, uint64_t My, uint64_t Alternate, uint64_t Entries) {
  uint8_t *H=At(D,My); uint64_t Last=D->Blocks-1;
  memset(H,0,D->Block); memcpy(H,"EFI PART",8); P32(H+8,0x00010000U); P32(H+12,92);
  P64(H+24,My); P64(H+32,Alternate); P64(H+40,2+D->ArrayBlocks); P64(H+48,Last-1-D->ArrayBlocks);
  memset(H+56,0x11,16); P64(H+72,Entries); P32(H+80,D->Count); P32(H+84,MTK_GPT_ENTRY_BYTES);
  P32(H+88,MtkGptCrc32(At(D,Entries),(size_t)D->Count*MTK_GPT_ENTRY_BYTES));
  P32(H+16,MtkGptCrc32(H,92));
}
static void Seal(DISK *D) {
  uint64_t Last=D->Blocks-1;
  memcpy(At(D,Last-D->ArrayBlocks),At(D,2),(size_t)D->ArrayBlocks*D->Block);
  Header(D,1,Last,2); Header(D,Last,1,Last-D->ArrayBlocks);
}
static void Put(DISK *D, unsigned *N, uint64_t *Lba, const uint8_t *Type, uint64_t Attr, const char *Name) {
  unsigned Slot=(*N)++;
  Entry(At(D,2)+(size_t)Slot*MTK_GPT_ENTRY_BYTES,Type,Slot+1,*Lba,*Lba+1,Attr,Name); *Lba+=2;
}
/* A board-like table: Android names, one Windows partition, an ESP, a
 * partition with reserved bits used, one with no name, one already hidden. */
static void Build(DISK *D, uint32_t Block, uint32_t Count, uint64_t Blocks) {
  static const char *Android[]={"boot_para","para","expdb","frp","nvcfg","nvdata","md_udc","metadata","protect1",
    "protect2","seccfg","persist","sec1","proinfo","efuse","boot_a","boot_b","vendor_boot_a","nvram","super","userdata"};
  unsigned I,N=0; uint64_t Lba;
  D->Block=Block; D->Count=Count; D->Blocks=Blocks;
  D->ArrayBlocks=(Count*MTK_GPT_ENTRY_BYTES+Block-1)/Block;
  D->Disk=calloc((size_t)Blocks,Block);
  Lba=2+D->ArrayBlocks;
  for(I=0;I<sizeof(Android)/sizeof(Android[0]);I++)
    Put(D,&N,&Lba,BasicData,0,Android[I]);
  Put(D,&N,&Lba,BasicData,0,"Basic data partition");
  Put(D,&N,&Lba,Esp,0,"EFI system partition");
  Put(D,&N,&Lba,BasicData,0x0000000100000000ULL,"reserved");
  Put(D,&N,&Lba,BasicData,0,"");
  Put(D,&N,&Lba,BasicData,0x8000000000000001ULL,"otp");
  Put(D,&N,&Lba,BasicData,0x4000000000000000ULL,"flashinfo");
  Seal(D);
}
static int HeaderOk(DISK *D, uint64_t Lba) {
  uint8_t H[92]; uint8_t *P=At(D,Lba);
  memcpy(H,P,92); memset(H+16,0,4);
  return MtkGptCrc32(H,92)==G32(P+16) &&
         MtkGptCrc32(At(D,G64(P+72)),(size_t)G32(P+80)*MTK_GPT_ENTRY_BYTES)==G32(P+88);
}
/* What partmgr reads: header, then the array; backup header, then its array. */
static uint32_t ReadAll(MTK_GPT_VIEW *V, DISK *D, uint32_t Chunk) {
  uint64_t Last=D->Blocks-1, L; uint32_t N=0,B;
  N+=MtkGptViewRead(V,1,1,At(D,1));
  for(L=2;L<2+D->ArrayBlocks;L+=B) { B=Chunk; if(L+B>2+D->ArrayBlocks) B=(uint32_t)(2+D->ArrayBlocks-L); N+=MtkGptViewRead(V,L,B,At(D,L)); }
  N+=MtkGptViewRead(V,Last,1,At(D,Last));
  for(L=Last-D->ArrayBlocks;L<Last;L+=B) { B=Chunk; if(L+B>Last) B=(uint32_t)(Last-L); N+=MtkGptViewRead(V,L,B,At(D,L)); }
  return N;
}
static const uint8_t *FindId(DISK *D, uint64_t ArrayLba, const uint8_t *Id) {
  uint32_t I;
  for(I=0;I<D->Count;I++) { const uint8_t *E=At(D,ArrayLba)+(size_t)I*MTK_GPT_ENTRY_BYTES; if(!memcmp(E+16,Id,16)) return E; }
  return NULL;
}

static void TestMasks(void) {
  unsigned M,Trial;
  for(M=0;M<7;M++) {
    uint64_t K=MtkGptViewMask[M];
    CHECK(((K>>62)|((K&1)<<2))==M+1 && !(K&0x3fff00000000fffeULL));
    for(Trial=0;Trial<64;Trial++) {
      uint32_t Count=1+(uint32_t)(rand()%256),Slot=(uint32_t)rand()%Count,I;
      uint8_t *A=malloc((size_t)Count*MTK_GPT_ENTRY_BYTES); uint32_t Before;
      for(I=0;I<Count*MTK_GPT_ENTRY_BYTES;I++) A[I]=(uint8_t)rand();
      Before=MtkGptCrc32(A,(size_t)Count*MTK_GPT_ENTRY_BYTES);
      for(I=0;I<8;I++) A[(size_t)Slot*MTK_GPT_ENTRY_BYTES+48+I]^=(uint8_t)(K>>(8*I));
      CHECK(MtkGptCrc32(A,(size_t)Count*MTK_GPT_ENTRY_BYTES)==Before);
      free(A);
    }
  }
}
static void TestView(uint32_t Block, uint32_t Chunk) {
  DISK D,Truth; MTK_GPT_VIEW V; uint32_t I,N; uint64_t Last;
  Build(&D,Block,128,4096); Build(&Truth,Block,128,4096); Last=D.Blocks-1;
  CHECK(HeaderOk(&D,1) && HeaderOk(&D,Last));
  /* Entries read before any header are not changed. */
  MtkGptViewInit(&V,Block);
  CHECK(!MtkGptViewRead(&V,2,D.ArrayBlocks,At(&D,2)) && !memcmp(D.Disk,Truth.Disk,(size_t)D.Blocks*Block));
  N=ReadAll(&V,&D,Chunk);
  CHECK(N==2*21 && V.Array[0].Known && V.Array[1].Known && V.Shown==N);
  CHECK(HeaderOk(&D,1) && HeaderOk(&D,Last) && !memcmp(At(&D,1),At(&Truth,1),Block) && !memcmp(At(&D,Last),At(&Truth,Last),Block));
  for(I=0;I<27;I++) {
    const uint8_t *E=At(&D,2)+(size_t)I*MTK_GPT_ENTRY_BYTES,*T=At(&Truth,2)+(size_t)I*MTK_GPT_ENTRY_BYTES;
    uint64_t Want=G64(T+48);
    if(I<19) Want^=MtkGptViewMask[6];
    if(I==25) Want^=MtkGptViewMask[0];
    if(I==26) Want^=MtkGptViewMask[5];
    CHECK(G64(E+48)==Want && !memcmp(E,T,48) && !memcmp(E+56,T+56,72));
    CHECK(!memcmp(At(&D,Last-D.ArrayBlocks)+(size_t)I*MTK_GPT_ENTRY_BYTES,E,MTK_GPT_ENTRY_BYTES));
  }
  /* "otp" had bits 63 and 0 and gets 62; "flashinfo" had 62 and gets 63 and 0. A second
   * read of the shown view changes nothing. */
  N=ReadAll(&V,&D,Chunk); CHECK(!N);
  /* Writing the view back unchanged stores the original bytes. */
  {
    DISK W=D; uint8_t *Copy=malloc((size_t)D.Blocks*Block); W.Disk=Copy;
    memcpy(Copy,D.Disk,(size_t)D.Blocks*Block);
    N=MtkGptViewWrite(&V,1,1+D.ArrayBlocks,At(&W,1))+MtkGptViewWrite(&V,Last-D.ArrayBlocks,D.ArrayBlocks+1,At(&W,Last-D.ArrayBlocks));
    CHECK(N==2*21 && !memcmp(Copy,Truth.Disk,(size_t)D.Blocks*Block));
    /* Data blocks are never touched, whatever they hold. */
    memcpy(At(&W,100),At(&D,2),Block);
    CHECK(!MtkGptViewWriteTouches(&V,100,1) && !MtkGptViewWrite(&V,100,1,At(&W,100)) && !memcmp(At(&W,100),At(&D,2),Block));
    CHECK(MtkGptViewWriteTouches(&V,0,2) && MtkGptViewWriteTouches(&V,Last,1) && !MtkGptViewWriteTouches(&V,0,1));
    free(Copy);
  }
  free(D.Disk); free(Truth.Disk);
}
/* MtkGptViewReadTouches: a read it calls untouched is left exactly as
 * MtkGptViewRead would leave it (data and view state), before any header,
 * after the primary and after both; the GPT blocks themselves touch. */
static void TestReadTouches(uint32_t Block) {
  DISK D; MTK_GPT_VIEW V,Before; uint64_t Last; unsigned Round,Stage,Skipped=0;
  Build(&D,Block,128,4096); Last=D.Blocks-1;
  MtkGptViewInit(&V,Block);
  CHECK(MtkGptViewReadTouches(&V,1,1) && MtkGptViewReadTouches(&V,0,2) && !MtkGptViewReadTouches(&V,0,1));
  CHECK(!MtkGptViewReadTouches(&V,Last,1) && !MtkGptViewReadTouches(&V,2,1) && !MtkGptViewReadTouches(&V,1,0) &&
        !MtkGptViewReadTouches(NULL,1,1));
  for(Stage=0;Stage<3;Stage++) {
    if(Stage==1) MtkGptViewRead(&V,1,1,At(&D,1));
    if(Stage==2) MtkGptViewRead(&V,Last,1,At(&D,Last));
    for(Round=0;Round<3000;Round++) {
      uint64_t L=(uint64_t)rand()%D.Blocks; uint32_t B=1+(uint32_t)(rand()%64); uint8_t *Copy;
      if(L+B>D.Blocks) B=(uint32_t)(D.Blocks-L);
      if(MtkGptViewReadTouches(&V,L,B)) { Skipped++; continue; }
      Copy=malloc((size_t)B*Block); memcpy(Copy,At(&D,L),(size_t)B*Block); Before=V;
      CHECK(!MtkGptViewRead(&V,L,B,Copy) && !memcmp(Copy,At(&D,L),(size_t)B*Block) && !memcmp(&Before,&V,sizeof(V)));
      free(Copy);
    }
  }
  CHECK(V.PrimaryKnown && V.Array[0].Known && V.Array[1].Known && Skipped);
  CHECK(MtkGptViewReadTouches(&V,2,1) && MtkGptViewReadTouches(&V,Last,1) &&
        MtkGptViewReadTouches(&V,Last-D.ArrayBlocks,1) && !MtkGptViewReadTouches(&V,100,8) &&
        !MtkGptViewReadTouches(&V,2+D.ArrayBlocks,1));
  free(D.Disk);
}
/* Windows rewrites the layout it read: entries reordered, one deleted, one
 * added, CRCs computed over the view. Written entries first or header first,
 * the stored table must be valid and keep the Android attributes. (Split
 * writes like these are refused by MtkGptViewWriteAllowed when the entries
 * belong to a known table; this checks the unmasking alone.) */
static void TestRewrite(uint32_t Block, int HeaderFirst) {
  DISK D,Truth,W; MTK_GPT_VIEW V; uint32_t I,Slot=0; uint64_t Last; uint8_t *Array,*E;
  Build(&D,Block,128,4096); Build(&Truth,Block,128,4096); Last=D.Blocks-1;
  MtkGptViewInit(&V,Block); ReadAll(&V,&D,1);
  Array=calloc(D.ArrayBlocks,Block);
  for(I=27;I-->0;) if(I!=5)
    memcpy(Array+(size_t)(Slot++)*MTK_GPT_ENTRY_BYTES,At(&D,2)+(size_t)I*MTK_GPT_ENTRY_BYTES,MTK_GPT_ENTRY_BYTES);
  CHECK(Slot==26);
  E=Array+26*MTK_GPT_ENTRY_BYTES;
  Entry(E,BasicData,99,3000,3999,0,"Basic data partition");
  W=D; W.Disk=malloc((size_t)D.Blocks*Block); memcpy(W.Disk,D.Disk,(size_t)D.Blocks*Block);
  memcpy(At(&W,2),Array,(size_t)D.ArrayBlocks*Block); Seal(&W);
  CHECK(HeaderOk(&W,1) && HeaderOk(&W,Last));
  /* The writes, as MtkUfs passes them: each on a private copy. */
  {
    uint8_t *Out=malloc((size_t)D.Blocks*Block); memcpy(Out,D.Disk,(size_t)D.Blocks*Block);
    uint64_t Order[4][2]={{2,D.ArrayBlocks},{1,1},{Last-D.ArrayBlocks,D.ArrayBlocks},{Last,1}};
    for(I=0;I<4;I++) {
      uint32_t K=HeaderFirst?(I^1):I;
      uint64_t L=Order[K][0]; uint32_t B=(uint32_t)Order[K][1];
      memcpy(Out+L*Block,At(&W,L),(size_t)B*Block);
      CHECK(MtkGptViewWriteTouches(&V,L,B));
      MtkGptViewWrite(&V,L,B,Out+L*Block);
    }
    memcpy(W.Disk,Out,(size_t)D.Blocks*Block); free(Out);
  }
  CHECK(HeaderOk(&W,1) && HeaderOk(&W,Last) && V.Restored==2*20);
  for(I=0;I<27;I++) {
    const uint8_t *T=At(&Truth,2)+(size_t)I*MTK_GPT_ENTRY_BYTES,*P=FindId(&W,2,T+16),*B=FindId(&W,Last-D.ArrayBlocks,T+16);
    if(I==5) { CHECK(!P && !B); continue; }
    CHECK(P && B && !memcmp(P,T,MTK_GPT_ENTRY_BYTES) && !memcmp(B,T,MTK_GPT_ENTRY_BYTES));
  }
  CHECK(!memcmp(At(&W,2)+26*MTK_GPT_ENTRY_BYTES,E,MTK_GPT_ENTRY_BYTES));
  free(Array); free(W.Disk); free(D.Disk); free(Truth.Disk);
}
/* A header is taken only at LBA 1 or at the primary's alternate LBA, and
 * only with a valid CRC. */
static void TestHeaders(void) {
  DISK D; MTK_GPT_VIEW V; uint64_t Last;
  Build(&D,4096,128,4096); Last=D.Blocks-1;
  MtkGptViewInit(&V,4096);
  CHECK(!MtkGptViewRead(&V,Last,1,At(&D,Last)) && !V.Array[1].Known && !V.PrimaryKnown);
  At(&D,1)[100]^=1; CHECK(!MtkGptViewRead(&V,1,1,At(&D,1)) && V.PrimaryKnown);
  MtkGptViewInit(&V,4096); At(&D,1)[100]^=1; At(&D,1)[20]^=1;
  MtkGptViewRead(&V,1,1,At(&D,1)); CHECK(!V.PrimaryKnown);
  At(&D,1)[20]^=1;
  /* Entries whose end is past 2^64 are not in front of FirstUsable. */
  Header(&D,1,Last,2); P64(At(&D,1)+72,0-(uint64_t)D.ArrayBlocks);
  P32(At(&D,1)+16,0); P32(At(&D,1)+16,MtkGptCrc32(At(&D,1),92));
  MtkGptViewRead(&V,1,1,At(&D,1)); CHECK(!V.PrimaryKnown);
  Header(&D,1,Last,2);
  CHECK(!MtkGptViewWriteTouches(&V,1,1));
  MtkGptViewRead(&V,0,3,At(&D,0)); CHECK(V.PrimaryKnown && V.Array[0].Known);
  CHECK(MtkGptViewRead(&V,500,1,At(&D,500))==0 && !V.Array[1].Known);
  free(D.Disk);
}

static void SetFirst(DISK *D, uint64_t First) {
  uint64_t L[2]; unsigned I; L[0]=1; L[1]=D->Blocks-1;
  for(I=0;I<2;I++) { uint8_t *H=At(D,L[I]); P64(H+40,First); P32(H+16,0); P32(H+16,MtkGptCrc32(H,92)); }
}
/* Windows writes header and entries in one transfer from LBA 1, entries at
 * LBA 2, but stores FirstUsable minus the entry blocks as the entry LBA
 * (QEMU write trace 11-30): the stored header must point at LBA 2. */
static void TestWindowsHeader(uint32_t Block) {
  DISK D,Truth; MTK_GPT_VIEW V; uint64_t First; uint8_t *Out,*H; size_t Bytes;
  Build(&D,Block,128,4096); Build(&Truth,Block,128,4096);
  First=2+D.ArrayBlocks+8; SetFirst(&D,First); SetFirst(&Truth,First);
  MtkGptViewInit(&V,Block); ReadAll(&V,&D,1);
  CHECK(V.PrimaryKnown && V.FirstUsable==First && V.Array[0].Lba==2);
  Bytes=(size_t)(1+D.ArrayBlocks)*Block; Out=malloc(Bytes); H=Out;
  memcpy(Out,At(&D,1),Bytes);
  P64(H+72,First-D.ArrayBlocks); P32(H+16,0); P32(H+16,MtkGptCrc32(H,92));
  CHECK(MtkGptViewWrite(&V,1,1+D.ArrayBlocks,Out)==21 && V.HeadersFixed==1);
  CHECK(G64(H+72)==2 && !memcmp(Out,At(&Truth,1),Bytes) && V.Array[0].Lba==2);
  /* A consistent header is left alone. */
  memcpy(Out,At(&D,1),Bytes);
  CHECK(MtkGptViewWrite(&V,1,1+D.ArrayBlocks,Out)==21 && V.HeadersFixed==1 && !memcmp(Out,At(&Truth,1),Bytes));
  /* So is one whose entries in the transfer do not match its entry CRC, and
   * a header written alone. */
  memcpy(Out,At(&D,1),Bytes);
  P64(H+72,First-D.ArrayBlocks); Out[Block+60]^=1; P32(H+16,0); P32(H+16,MtkGptCrc32(H,92));
  MtkGptViewWrite(&V,1,1+D.ArrayBlocks,Out); CHECK(V.HeadersFixed==1 && G64(H+72)==First-D.ArrayBlocks);
  memcpy(Out,At(&D,1),Bytes);
  P64(H+72,First-D.ArrayBlocks); P32(H+16,0); P32(H+16,MtkGptCrc32(H,92));
  MtkGptViewWrite(&V,1,1,Out); CHECK(V.HeadersFixed==1 && G64(H+72)==First-D.ArrayBlocks);
  /* From LBA 0 with the protective MBR in front, as a whole-area write. */
  free(Out); Bytes+=Block; Out=malloc(Bytes); H=Out+Block;
  memcpy(Out,At(&D,0),Bytes);
  P64(H+72,First-D.ArrayBlocks); P32(H+16,0); P32(H+16,MtkGptCrc32(H,92));
  MtkGptViewWrite(&V,0,2+D.ArrayBlocks,Out); CHECK(V.HeadersFixed==2 && G64(H+72)==2 && !memcmp(Out,At(&Truth,0),Bytes));
  free(Out); free(D.Disk); free(Truth.Disk);
}
static void Drop(uint8_t *A, uint32_t Count, uint32_t Index) {
  memmove(A+(size_t)Index*MTK_GPT_ENTRY_BYTES,A+(size_t)(Index+1)*MTK_GPT_ENTRY_BYTES,(size_t)(Count-Index-1)*MTK_GPT_ENTRY_BYTES);
  memset(A+(size_t)(Count-1)*MTK_GPT_ENTRY_BYTES,0,MTK_GPT_ENTRY_BYTES);
}
static void Reseal(uint8_t *H, const uint8_t *A, uint32_t Count) {
  P32(H+88,MtkGptCrc32(A,(size_t)Count*MTK_GPT_ENTRY_BYTES)); P32(H+16,0); P32(H+16,MtkGptCrc32(H,92));
}
/* super/userdata are conversion ranges; every other firmware entry must
 * keep its GUID and extent and cannot be overlapped by a new Windows entry. */
static void TestGuard(uint32_t Block) {
  DISK D; MTK_GPT_VIEW V; uint64_t Last,Nvram,Super; uint8_t *P,*B,*Zero,*H; size_t Bytes; uint32_t AB,Refused=0;
  Build(&D,Block,128,4096); Last=D.Blocks-1; AB=D.ArrayBlocks;
  Nvram=2+AB+2*18; Super=2+AB+2*19;
  MtkGptViewInit(&V,Block);
  CHECK(!MtkGptViewWriteAllowed(&V,1,1+AB,At(&D,1)) &&
        V.WriteReject==MtkGptWriteUnverified && V.WriteRejectDetail==1);
  CHECK(!MtkGptViewUnmapAllowed(&V,0,1+AB));
  MtkGptViewRead(&V,1,1,At(&D,1));
  CHECK(MtkGptViewCheckLayout(&V,At(&D,2),AB*Block));
  CHECK(MtkGptViewWriteAllowed(&V,Super,1,At(&D,1)));
  CHECK(MtkGptViewUnmapAllowed(&V,Super+2,1));
  CHECK(MtkGptViewWriteAllowed(&V,Last-AB,AB+1,At(&D,Last-AB)));
  CHECK(MtkGptViewWriteAllowed(&V,1000,1,At(&D,1)));
  /* Either Android data partition may remain while the other is converted. */
  for(unsigned Slot=19;Slot<=20;Slot++) {
    uint8_t *E=At(&D,2)+Slot*MTK_GPT_ENTRY_BYTES;
    memset(E+56,0,72); Name(E,"Basic data partition");
    Seal(&D);
    MtkGptViewInit(&V,Block);
    MtkGptViewRead(&V,1,1,At(&D,1));
    CHECK(!MtkGptViewCheckLayout(&V,At(&D,2),AB*Block-1));
    At(&D,2)[2]^=1;
    CHECK(!MtkGptViewCheckLayout(&V,At(&D,2),AB*Block));
    At(&D,2)[2]^=1;
    CHECK(MtkGptViewCheckLayout(&V,At(&D,2),AB*Block));
  }
  CHECK(V.Writable && V.KeptCount==21);
  CHECK(!MtkGptViewUnmapAllowed(&V,UINT64_MAX,3));
  CHECK(!MtkGptViewWriteAllowed(&V,UINT64_MAX,2,At(&D,1)));
  V.Refused=0;
  ReadAll(&V,&D,1);
  CHECK(V.KeptCount==21 && !V.Refused);
  Bytes=(size_t)(1+AB)*Block; P=malloc(Bytes); B=malloc(Bytes); Zero=calloc(1,Bytes);
  /* A new Windows entry that overlaps retained NVRAM is refused. */
  memcpy(P,At(&D,1),Bytes);
  P64(P+Block+21*MTK_GPT_ENTRY_BYTES+32,Nvram);
  P64(P+Block+21*MTK_GPT_ENTRY_BYTES+40,Nvram+1);
  Reseal(P,P+Block,D.Count);
  CHECK(!MtkGptViewWriteAllowed(&V,1,1+AB,P) &&
        V.WriteReject==MtkGptWriteOverlappingPartition && V.WriteRejectDetail==21); Refused++;
  /* The converted layout as read, and with a Windows partition deleted: primary (header first) and
   * backup (entries first) pass; so does Windows' wrong entry LBA. */
  memcpy(P,At(&D,1),Bytes); memcpy(B,At(&D,Last-AB),Bytes);
  CHECK(MtkGptViewWriteAllowed(&V,1,1+AB,P) && MtkGptViewWriteAllowed(&V,Last-AB,1+AB,B));
  Drop(P+Block,D.Count,19); Reseal(P,P+Block,D.Count);
  Drop(B,D.Count,19); Reseal(B+(size_t)AB*Block,B,D.Count);
  CHECK(MtkGptViewWriteAllowed(&V,1,1+AB,P) && MtkGptViewWriteAllowed(&V,Last-AB,1+AB,B));
  P64(P+72,7); Reseal(P,P+Block,D.Count); CHECK(MtkGptViewWriteAllowed(&V,1,1+AB,P));
  /* nvram deleted, as with "delete partition override". */
  memcpy(P,At(&D,1),Bytes); memcpy(B,At(&D,Last-AB),Bytes);
  Drop(P+Block,D.Count,18); Reseal(P,P+Block,D.Count);
  Drop(B,D.Count,18); Reseal(B+(size_t)AB*Block,B,D.Count);
  CHECK(!MtkGptViewWriteAllowed(&V,1,1+AB,P) && !MtkGptViewWriteAllowed(&V,Last-AB,1+AB,B)); Refused+=2;
  /* nvram moved. */
  memcpy(P,At(&D,1),Bytes); P64(P+Block+18*MTK_GPT_ENTRY_BYTES+32,Nvram+100); Reseal(P,P+Block,D.Count);
  CHECK(!MtkGptViewWriteAllowed(&V,1,1+AB,P)); Refused++;
  /* A header alone, entries alone, zeros over the table (clean). */
  memcpy(P,At(&D,1),Bytes);
  CHECK(!MtkGptViewWriteAllowed(&V,1,1,P) && !MtkGptViewWriteAllowed(&V,2,AB,P+Block) &&
        !MtkGptViewWriteAllowed(&V,1,1+AB,Zero) && !MtkGptViewWriteAllowed(&V,Last-AB,AB,Zero)); Refused+=4;
  /* Data: into nvram or across its end refused; Windows data and free space pass. */
  CHECK(!MtkGptViewWriteAllowed(&V,Nvram,1,Zero) && !MtkGptViewWriteAllowed(&V,Nvram+1,2,Zero)); Refused+=2;
  CHECK(MtkGptViewWriteAllowed(&V,Super,2,Zero) && MtkGptViewWriteAllowed(&V,1000,4,Zero));
  /* UNMAP: no part of nvram or of either GPT area may be dropped. */
  CHECK(!MtkGptViewUnmapAllowed(&V,Nvram,1) && !MtkGptViewUnmapAllowed(&V,Nvram+1,2) &&
        !MtkGptViewUnmapAllowed(&V,1+AB,2) && !MtkGptViewUnmapAllowed(&V,0,1) &&
        !MtkGptViewUnmapAllowed(&V,Last-AB,1) && !MtkGptViewUnmapAllowed(&V,Last,1)); Refused+=6;
  CHECK(MtkGptViewUnmapAllowed(&V,Super,2) && MtkGptViewUnmapAllowed(&V,1000,4) && MtkGptViewUnmapAllowed(&V,Nvram,0));
  /* Block 0: a protective MBR passes, zeros do not. */
  memset(B,0,Block); B[450]=0xee; B[510]=0x55; B[511]=0xaa;
  CHECK(MtkGptViewWriteAllowed(&V,0,1,B) && !MtkGptViewWriteAllowed(&V,0,1,Zero)); Refused++;
  /* A primary header whose entries end past 2^64: the good array in front of
   * the buffer is not part of the write. With the entries at LBA 2 as well the
   * write passes and the header is pointed there. */
  free(P); P=calloc(2,Bytes); H=P+Bytes;
  memcpy(P,At(&D,2),Bytes-Block); memcpy(H,At(&D,1),Block);
  P64(H+72,0-(uint64_t)AB); Reseal(H,P,D.Count);
  CHECK(!MtkGptViewWriteAllowed(&V,1,1+AB,H)); Refused++;
  memcpy(H+Block,P,Bytes-Block);
  CHECK(MtkGptViewWriteAllowed(&V,1,1+AB,H));
  MtkGptViewWrite(&V,1,1+AB,H); CHECK(V.HeadersFixed==1 && G64(H+72)==2 && V.Array[0].Lba==2);
  CHECK(V.Refused==Refused);
  free(P); free(B); free(Zero); free(D.Disk);
}
/* Stock MTK LU2 table has 61 entries (2 blocks of 4 KiB = 64 slots) with
 * FirstUsable=8, with spare sectors at the end of the usable span:
 *  - CheckLayout computes the 64-entry padded CRC;
 *  - Read presents 64 entries on both headers with trailing slots zeroed so
 *    Windows has enough slots for ESP+MSR+OS+WinRE and writes exact CRCs;
 *  - A raw 61-entry write carrying Windows' 64-entry sector-padded CRC is
 *    also accepted and repaired to Count=64 (and Primary EntryLBA=2) on both
 *    primary and backup headers, restoring the stored LastUsable;
 *  - Deleting super+userdata and adding 4 Windows partitions (63 total)
 *    passes while deleting or overlapping any of the 59 firmware entries fails. */
static void TestStock61To64(void) {
  DISK D; MTK_GPT_VIEW V; uint64_t Last,FirstUsable=8,LastUsable,WindowsLast,Lba;
  uint32_t I,AB,Refused=0,PerBlock=4096/MTK_GPT_ENTRY_BYTES;
  uint8_t *P,*B,*H; size_t Bytes;
  D.Block=4096; D.Count=61; D.Blocks=4096; Last=D.Blocks-1;
  D.ArrayBlocks=(D.Count*MTK_GPT_ENTRY_BYTES+D.Block-1)/D.Block; AB=D.ArrayBlocks;
  CHECK(AB==2 && PerBlock==32);
  LastUsable=Last-8; WindowsLast=Last-1-AB;
  D.Disk=calloc((size_t)D.Blocks,D.Block);
  Lba=FirstUsable;
  for(I=0;I<61;I++) {
    char N[16];
    if(I==58) strcpy(N,"super");
    else if(I==59) strcpy(N,"userdata");
    else if(I==60) strcpy(N,"flashinfo");
    else snprintf(N,sizeof(N),"fw_%u",I+1);
    Entry(At(&D,2)+(size_t)I*MTK_GPT_ENTRY_BYTES,BasicData,I+1,Lba,Lba+15,0,N);
    Lba+=16;
  }
  /* Old bytes after slot 60 lie outside the validated table. Only the
   * Windows view clears them before announcing the three spare slots. */
  At(&D,3)[29*MTK_GPT_ENTRY_BYTES]=0xaa;
  memcpy(At(&D,Last-AB),At(&D,2),(size_t)AB*D.Block);
  Header(&D,1,Last,2); Header(&D,Last,1,Last-AB);
  P64(At(&D,1)+48,LastUsable); P64(At(&D,Last)+48,LastUsable);
  SetFirst(&D,FirstUsable);
  MtkGptViewInit(&V,D.Block);
  MtkGptViewRead(&V,1,1,At(&D,1));
  CHECK(G32(At(&D,1)+80)==61 && !V.Writable && !V.PaddedCount);
  CHECK(MtkGptViewCheckLayout(&V,At(&D,2),(size_t)AB*D.Block));
  CHECK(V.Writable && V.KeptCount==59 && V.OrigCount==61 && V.PaddedCount==64 &&
        V.FirstUsable==FirstUsable && V.LastUsable==LastUsable);
  /* Now Windows reads both primary and backup GPTs: sees Count=64 with valid CRCs. */
  Bytes=(size_t)(1+AB)*D.Block; P=malloc(Bytes); B=malloc(Bytes);
  memcpy(P,At(&D,1),Bytes); memcpy(B,At(&D,Last-AB),Bytes);
  CHECK(MtkGptViewRead(&V,1,1,P)==0 && G32(P+80)==64 && G32(P+88)==V.PaddedCrc);
  CHECK(MtkGptViewRead(&V,2,AB,P+D.Block)==59);
  CHECK(MtkGptCrc32(P+D.Block,64*MTK_GPT_ENTRY_BYTES)==G32(P+88));
  CHECK(MtkGptViewRead(&V,Last,1,B+(size_t)AB*D.Block)==0 && G32(B+(size_t)AB*D.Block+80)==64);
  CHECK(MtkGptViewRead(&V,Last-AB,AB,B)==59);
  CHECK(MtkGptCrc32(B,64*MTK_GPT_ENTRY_BYTES)==G32(B+(size_t)AB*D.Block+88));
  CHECK(At(&D,3)[29*MTK_GPT_ENTRY_BYTES]==0xaa && At(&D,Last-1)[29*MTK_GPT_ENTRY_BYTES]==0xaa);
  CHECK(!G64(P+D.Block+58*MTK_GPT_ENTRY_BYTES+48) && !G64(P+D.Block+59*MTK_GPT_ENTRY_BYTES+48));
  /* Raw 61-entry write carrying Windows' 64-entry CRC and elba=6 passes and is repaired. */
  {
    uint8_t *RawP=malloc(Bytes), *RawB=malloc(Bytes);
    memcpy(RawP,P,Bytes); memcpy(RawB,B,Bytes);
    Drop(RawP+D.Block,64,58); /* delete super */
    Drop(RawB,64,58);
    P32(RawP+80,61); P64(RawP+72,FirstUsable-AB); P64(RawP+48,WindowsLast);
    P32(RawP+88,MtkGptCrc32(RawP+D.Block,64*MTK_GPT_ENTRY_BYTES));
    P32(RawP+16,0); P32(RawP+16,MtkGptCrc32(RawP,92));
    H=RawB+(size_t)AB*D.Block;
    P32(H+80,61); P64(H+48,WindowsLast);
    P32(H+88,MtkGptCrc32(RawB,64*MTK_GPT_ENTRY_BYTES));
    P32(H+16,0); P32(H+16,MtkGptCrc32(H,92));
    CHECK(MtkGptViewWriteAllowed(&V,1,1+AB,RawP));
    CHECK(MtkGptViewWriteAllowed(&V,Last-AB,1+AB,RawB));
    /* Non-zero byte past slot 60 with Count=61 must be refused. */
    RawP[D.Block+61*MTK_GPT_ENTRY_BYTES]=1;
    P32(RawP+88,MtkGptCrc32(RawP+D.Block,64*MTK_GPT_ENTRY_BYTES));
    P32(RawP+16,0); P32(RawP+16,MtkGptCrc32(RawP,92));
    CHECK(!MtkGptViewWriteAllowed(&V,1,1+AB,RawP) &&
          V.WriteReject==MtkGptWriteBadArray && V.WriteRejectDetail==61); Refused++;
    RawP[D.Block+61*MTK_GPT_ENTRY_BYTES]=0;
    P32(RawP+88,MtkGptCrc32(RawP+D.Block,64*MTK_GPT_ENTRY_BYTES));
    P32(RawP+16,0); P32(RawP+16,MtkGptCrc32(RawP,92));
    CHECK(MtkGptViewWrite(&V,1,1+AB,RawP)==59 && V.HeadersFixed==1);
    CHECK(G32(RawP+80)==64 && G64(RawP+72)==2 && G64(RawP+48)==LastUsable &&
          V.LastUsable==LastUsable &&
          MtkGptCrc32(RawP+D.Block,64*MTK_GPT_ENTRY_BYTES)==G32(RawP+88));
    CHECK(MtkGptViewWrite(&V,Last-AB,1+AB,RawB)==59 && V.HeadersFixed==2);
    CHECK(G32(H+80)==64 && G64(H+72)==Last-AB && G64(H+48)==LastUsable &&
          V.Array[1].Known && MtkGptCrc32(RawB,64*MTK_GPT_ENTRY_BYTES)==G32(H+88));
    free(RawP); free(RawB);
  }
  /* Delete both super and userdata, then create 4 Windows partitions (ESP+MSR+OS+WinRE = 63). */
  Drop(P+D.Block,64,58); Drop(P+D.Block,64,58); /* removes super and userdata; flashinfo is now 58 */
  {
    uint64_t Base=FirstUsable+58*16;
    Entry(P+D.Block+59*MTK_GPT_ENTRY_BYTES,Esp,201,Base,Base+3,0,"EFI system partition");
    Entry(P+D.Block+60*MTK_GPT_ENTRY_BYTES,BasicData,202,Base+4,Base+7,0,"Microsoft reserved partition");
    Entry(P+D.Block+61*MTK_GPT_ENTRY_BYTES,BasicData,203,Base+8,Base+23,0,"Basic data partition");
    Entry(P+D.Block+62*MTK_GPT_ENTRY_BYTES,BasicData,204,Base+24,Base+31,0,"Basic data partition");
    P64(P+72,FirstUsable-AB); P64(P+48,WindowsLast-1);
    Reseal(P,P+D.Block,64);
    CHECK(!MtkGptViewWriteAllowed(&V,1,1+AB,P) &&
          V.WriteReject==MtkGptWriteLastUsable); Refused++;
    P64(P+48,WindowsLast);
    Reseal(P,P+D.Block,64);
    CHECK(MtkGptViewWriteAllowed(&V,1,1+AB,P));
    /* A Windows partition cannot claim the reserved tail or flashinfo. */
    P64(P+D.Block+62*MTK_GPT_ENTRY_BYTES+40,LastUsable+1);
    Reseal(P,P+D.Block,64);
    CHECK(!MtkGptViewWriteAllowed(&V,1,1+AB,P) &&
          V.WriteReject==MtkGptWriteBadExtent); Refused++;
    /* Overlapping flashinfo (Base+32) must still be refused. */
    P64(P+D.Block+62*MTK_GPT_ENTRY_BYTES+40,Base+32);
    Reseal(P,P+D.Block,64);
    CHECK(!MtkGptViewWriteAllowed(&V,1,1+AB,P)); Refused++;
    P64(P+D.Block+62*MTK_GPT_ENTRY_BYTES+40,Base+31);
    Reseal(P,P+D.Block,64);
    CHECK(MtkGptViewWrite(&V,1,1+AB,P)==59 && G32(P+80)==64 &&
          G64(P+72)==2 && G64(P+48)==LastUsable);
  }
  CHECK(V.Refused==Refused);
  free(P); free(B); free(D.Disk);
}
static int Image(const char *Path, uint32_t Block, int Show) {
  FILE *F=fopen(Path,"r+b"); uint8_t *Head,*Area; MTK_GPT_VIEW V; long long Size; uint64_t Blocks,First,Last,Alt; uint32_t N;
  if(!F || fseek(F,0,SEEK_END) || (Size=ftell(F))<=0) { fprintf(stderr,"cannot open %s\n",Path); return 2; }
  Blocks=(uint64_t)Size/Block; Head=malloc((size_t)Block*2);
  fseek(F,0,SEEK_SET); if(fread(Head,Block,2,F)!=2) return 2;
  MtkGptViewInit(&V,Block); MtkGptViewRead(&V,1,1,Head+Block);
  if(!V.PrimaryKnown || V.Alternate>=Blocks) { fprintf(stderr,"no GPT\n"); return 2; }
  First=V.FirstUsable; Last=V.LastUsable; Alt=V.Alternate;
  /* Primary area, then backup area (header last in it, as read by partmgr). */
  Area=malloc((size_t)(First>Alt-Last?First:Alt-Last)*Block);
  fseek(F,(long)(1*Block),SEEK_SET); if(fread(Area,Block,(size_t)(First-1),F)!=First-1) return 2;
  N=Show?MtkGptViewRead(&V,1,(uint32_t)(First-1),Area):MtkGptViewWrite(&V,1,(uint32_t)(First-1),Area);
  fseek(F,(long)(1*Block),SEEK_SET); fwrite(Area,Block,(size_t)(First-1),F);
  fseek(F,(long)((Last+1)*Block),SEEK_SET); if(fread(Area,Block,(size_t)(Alt-Last),F)!=Alt-Last) return 2;
  if(Show) { MtkGptViewRead(&V,Alt,1,Area+(size_t)(Alt-Last-1)*Block); N+=MtkGptViewRead(&V,Last+1,(uint32_t)(Alt-Last-1),Area); }
  else N+=MtkGptViewWrite(&V,Last+1,(uint32_t)(Alt-Last),Area);
  fseek(F,(long)((Last+1)*Block),SEEK_SET); fwrite(Area,Block,(size_t)(Alt-Last),F);
  printf("%s: %u entries %s",Path,N,Show?"shown hidden":"restored");
  if(V.HeadersFixed) printf(", %u primary header pointed back at its entries",V.HeadersFixed);
  printf("\n");
  fclose(F); free(Area); free(Head);
  return 0;
}
int main(int argc, char **argv) {
  if(argc==4 && (!strcmp(argv[1],"--show") || !strcmp(argv[1],"--restore")))
    return Image(argv[2],(uint32_t)strtoul(argv[3],NULL,0),!strcmp(argv[1],"--show"));
  srand(1129);
  TestMasks();
  TestView(4096,1); TestView(4096,4); TestView(512,3); TestView(512,32);
  TestRewrite(4096,0); TestRewrite(4096,1); TestRewrite(512,0); TestRewrite(512,1);
  TestHeaders();
  TestWindowsHeader(4096); TestWindowsHeader(512);
  TestGuard(4096); TestGuard(512);
  TestStock61To64();
  TestReadTouches(4096); TestReadTouches(512);
  if(Failures) { fprintf(stderr,"GptView: %u of %u checks failed\n",Failures,Checks); return 1; }
  printf("GptView host tests passed: %u checks\n",Checks);
  return 0;
}
