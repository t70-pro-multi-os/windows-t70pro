/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "GptView.h"

#define REQUIRED  0x0000000000000001ULL
#define HIDDEN    0x4000000000000000ULL
#define NO_LETTER 0x8000000000000000ULL
#define RESERVED  0x0000ffffffff0000ULL
/* Bits 62/63/0 plus reserved bits 16..47; each a multiple of the CRC-32
 * polynomial (checked by MtkGptViewTests and DriverTest). Index + 1:
 * 1 hidden, 2 no letter, 4 required. */
const uint64_t MtkGptViewMask[7]={
  0x40006b8929ac0000ULL, 0x8000d71253580000ULL, 0xc000bc9b7af40000ULL,
  0x0000191b31410001ULL, 0x4000729218ed0001ULL, 0x8000ce0962190001ULL,
  0xc000a5804bb50001ULL
};
/* EBD0A0A2-B9E5-4433-87C0-68B6B72699C7 as stored. */
static const uint8_t BasicData[16]={
  0xa2,0xa0,0xd0,0xeb,0xe5,0xb9,0x33,0x44,0x87,0xc0,0x68,0xb6,0xb7,0x26,0x99,0xc7
};
static uint32_t Le32(const uint8_t *P) {
  return (uint32_t)P[0]|((uint32_t)P[1]<<8)|((uint32_t)P[2]<<16)|((uint32_t)P[3]<<24);
}
static uint64_t Le64(const uint8_t *P) { return (uint64_t)Le32(P)|((uint64_t)Le32(P+4)<<32); }
static void Put64(uint8_t *P, uint64_t V) {
  unsigned I; for(I=0;I<8;I++) P[I]=(uint8_t)(V>>(I*8));
}
static void Put32(uint8_t *P, uint32_t V) {
  unsigned I; for(I=0;I<4;I++) P[I]=(uint8_t)(V>>(I*8));
}
static uint32_t Crc32Step(uint32_t C, const uint8_t *Data, size_t Bytes) {
  size_t I; unsigned K;
  for(I=0;I<Bytes;I++) {
    C^=Data?Data[I]:0U;
    for(K=0;K<8;K++) C=(C>>1)^(0xedb88320U&(0U-(C&1U)));
  }
  return C;
}
uint32_t MtkGptCrc32(const uint8_t *Data, size_t Bytes) {
  return ~Crc32Step(0xffffffffU,Data,Bytes);
}
static int AllZero(const uint8_t *P, size_t N) {
  size_t I; for(I=0;I<N;I++) if(P[I]) return 0;
  return 1;
}
static uint32_t PaddedEntryCount(const MTK_GPT_VIEW *View, uint32_t Count) {
  uint32_t PerBlock, Blocks, Padded;
  if(!Count || View->BlockBytes<512 || View->BlockBytes%MTK_GPT_ENTRY_BYTES) return Count;
  PerBlock=View->BlockBytes/MTK_GPT_ENTRY_BYTES;
  Blocks=(Count+PerBlock-1)/PerBlock;
  Padded=Blocks*PerBlock;
  return Padded<=MTK_GPT_MAX_ENTRIES?Padded:Count;
}
void MtkGptViewInit(MTK_GPT_VIEW *View, uint32_t BlockBytes) {
  uint8_t *P=(uint8_t *)View; size_t I;
  for(I=0;I<sizeof(*View);I++) P[I]=0;
  View->BlockBytes=BlockBytes;
}
static int Same(const uint8_t *A, const uint8_t *B, size_t N) {
  size_t I; for(I=0;I<N;I++) if(A[I]!=B[I]) return 0;
  return 1;
}
/* Signature, size and header CRC; returns the header size or 0. */
static uint32_t HeaderOk(const MTK_GPT_VIEW *View, const uint8_t *H) {
  uint8_t Copy[512]; uint32_t Size,I;
  if(!Same(H,(const uint8_t *)"EFI PART",8)) return 0;
  Size=Le32(H+12);
  if(Size<92 || Size>sizeof(Copy) || Size>View->BlockBytes) return 0;
  for(I=0;I<Size;I++) Copy[I]=H[I];
  for(I=16;I<20;I++) Copy[I]=0;
  return MtkGptCrc32(Copy,Size)==Le32(H+16)?Size:0;
}
/* N blocks from First lie in Start..End-1. First comes from a header and can
 * be any 64-bit value. */
static int Within(uint64_t First, uint32_t N, uint64_t Start, uint64_t End) {
  return First>=Start && First<=End && N<=End-First;
}
/* A header is used only at LBA 1 or at the primary's alternate LBA. */
static void NoteHeader(MTK_GPT_VIEW *View, uint64_t Lba, const uint8_t *H) {
  uint32_t Count,EntryBytes,Blocks;
  uint64_t My,Alternate,First,Last,Entries;
  int Primary=Lba==1;
  MTK_GPT_ARRAY *A;
  if(!Primary && (!View->PrimaryKnown || Lba!=View->Alternate)) return;
  if(!HeaderOk(View,H)) return;
  My=Le64(H+24); Alternate=Le64(H+32); First=Le64(H+40); Last=Le64(H+48);
  Entries=Le64(H+72); Count=Le32(H+80); EntryBytes=Le32(H+84);
  if(My!=Lba || EntryBytes!=MTK_GPT_ENTRY_BYTES || !Count || Count>MTK_GPT_MAX_ENTRIES) return;
  Blocks=(Count*MTK_GPT_ENTRY_BYTES+View->BlockBytes-1)/View->BlockBytes;
  if(Primary) {
    if(Alternate<=Last || First>Last || !Within(Entries,Blocks,2,First)) return;
    View->FirstUsable=First; View->LastUsable=Last; View->Alternate=Alternate;
    View->PrimaryKnown=1;
    A=&View->Array[0];
  } else {
    if(Alternate!=1 || First!=View->FirstUsable || Last!=View->LastUsable ||
       !Within(Entries,Blocks,Last+1,My)) return;
    A=&View->Array[1];
  }
  A->Lba=Entries; A->Count=Count; A->Blocks=Blocks; A->Crc=Le32(H+88); A->Known=1;
}
static void NoteHeaders(MTK_GPT_VIEW *View, uint64_t Lba, uint32_t Blocks, const uint8_t *Data) {
  uint32_t B;
  for(B=0;B<Blocks;B++) {
    uint64_t L=Lba+B;
    if(L==1 || (View->PrimaryKnown && L==View->Alternate))
      NoteHeader(View,L,Data+(size_t)B*View->BlockBytes);
  }
}
/* The UTF-16 name is exactly Name. */
static int Named(const uint8_t *E, const char *Name) {
  unsigned I;
  for(I=0;;I++) {
    if(E[56+2*I]!=(uint8_t)Name[I] || E[57+2*I]) return 0;
    if(!Name[I]) return 1;
  }
}
static int AndroidEntry(const uint8_t *E) {
  return Same(E,BasicData,16) && !(Le64(E+48)&RESERVED) &&
         (E[56] || E[57]) && !Named(E,"Basic data partition");
}
static int Reclaimable(const uint8_t *E) {
  return Named(E,"super") || Named(E,"userdata");
}
static void Keep(MTK_GPT_VIEW *View, const uint8_t *E) {
  uint32_t I; MTK_GPT_KEPT *K;
  for(I=0;I<View->KeptCount;I++) if(Same(View->Kept[I].Id,E+16,16)) return;
  if(View->KeptCount>=MTK_GPT_MAX_KEPT) return;
  K=&View->Kept[View->KeptCount++];
  for(I=0;I<16;I++) K->Id[I]=E[16+I];
  K->First=Le64(E+32); K->Last=Le64(E+40);
}
/* A data or discard request must never be the first way we learn the
 * partition map. Remember every protected firmware range here even if
 * partmgr never reads it. Only super/userdata are conversion ranges. */
int MtkGptViewCheckLayout(MTK_GPT_VIEW *View, const uint8_t *Data, size_t Bytes) {
  static const uint8_t Empty[16]={0};
  const MTK_GPT_ARRAY *Primary;
  uint32_t I,K,ReclaimCount=0,SeenSuper=0,SeenUserdata=0;
  uint64_t ReclaimFirst[2],ReclaimLast[2];
  if(!View) return 0;
  View->Writable=0;
  View->KeptCount=0;
  View->OrigCount=0; View->OrigCrc=0;
  View->PaddedCount=0; View->PaddedCrc=0;
  Primary=&View->Array[0];
  if(!Data || !View->PrimaryKnown || !Primary->Known || !Primary->Count ||
     Primary->Count>MTK_GPT_MAX_ENTRIES ||
     Bytes<(size_t)Primary->Count*MTK_GPT_ENTRY_BYTES ||
     MtkGptCrc32(Data,(size_t)Primary->Count*MTK_GPT_ENTRY_BYTES)!=Primary->Crc)
    return 0;
  for(I=0;I<Primary->Count;I++) {
    const uint8_t *Entry=Data+(size_t)I*MTK_GPT_ENTRY_BYTES;
    uint64_t First,Last;
    if(Same(Entry,Empty,sizeof(Empty))) continue;
    First=Le64(Entry+32);
    Last=Le64(Entry+40);
    if(First<View->FirstUsable || Last>View->LastUsable || Last<First ||
       Same(Entry+16,Empty,sizeof(Empty))) return 0;
    if(Reclaimable(Entry)) {
      if(!AndroidEntry(Entry) || ReclaimCount>=2) return 0;
      if(Named(Entry,"super")) {
        if(SeenSuper) return 0;
        SeenSuper=1;
      } else {
        if(SeenUserdata) return 0;
        SeenUserdata=1;
      }
      ReclaimFirst[ReclaimCount]=First;
      ReclaimLast[ReclaimCount++]=Last;
    } else if(AndroidEntry(Entry)) {
      uint32_t Before=View->KeptCount;
      Keep(View,Entry);
      if(View->KeptCount==Before) return 0;
    }
  }
  for(I=0;I<ReclaimCount;I++) {
    for(K=0;K<View->KeptCount;K++)
      if(ReclaimFirst[I]<=View->Kept[K].Last && View->Kept[K].First<=ReclaimLast[I])
        return 0;
    for(K=0;K<I;K++)
      if(ReclaimFirst[I]<=ReclaimLast[K] && ReclaimFirst[K]<=ReclaimLast[I])
        return 0;
  }
  View->Writable=1;
  {
    uint32_t Padded=PaddedEntryCount(View,Primary->Count);
    if(Padded>Primary->Count) {
      /* Only the validated entries are part of the disk's array. The view
       * appends zeros within the same blocks, even if their padding on disk
       * contains old bytes outside the verified array. */
      uint32_t Crc=Crc32Step(0xffffffffU,Data,(size_t)Primary->Count*MTK_GPT_ENTRY_BYTES);
      View->OrigCount=Primary->Count;
      View->OrigCrc=Primary->Crc;
      View->PaddedCount=Padded;
      View->PaddedCrc=~Crc32Step(Crc,NULL,(size_t)(Padded-Primary->Count)*MTK_GPT_ENTRY_BYTES);
    }
  }
  return 1;
}
static int Mask(MTK_GPT_VIEW *View, uint8_t *E) {
  uint64_t Attributes=Le64(E+48),Want=HIDDEN|NO_LETTER|REQUIRED,Add;
  if(!AndroidEntry(E) || Reclaimable(E)) return 0;
  Keep(View,E);
  Add=Want&~Attributes;
  if(!Add) return 0;
  Put64(E+48,Attributes^MtkGptViewMask[((Add>>62)|((Add&REQUIRED)<<2))-1]);
  return 1;
}
static int Unmask(uint8_t *E) {
  uint64_t Attributes=Le64(E+48); unsigned I;
  if(!Same(E,BasicData,16)) return 0;
  for(I=0;I<7;I++) {
    uint64_t M=MtkGptViewMask[I];
    if((Attributes&(RESERVED|M))==M) { Put64(E+48,Attributes^M); return 1; }
  }
  return 0;
}
static uint32_t Walk(MTK_GPT_VIEW *View, const MTK_GPT_ARRAY *A, uint64_t Lba, uint32_t Blocks,
                     uint8_t *Data, int (*Change)(MTK_GPT_VIEW *, uint8_t *)) {
  uint32_t B,Changed=0,PerBlock=View->BlockBytes/MTK_GPT_ENTRY_BYTES;
  if(!A->Known) return 0;
  for(B=0;B<Blocks;B++) {
    uint64_t L=Lba+B; uint32_t First,I;
    if(L<A->Lba || L>=A->Lba+A->Blocks) continue;
    First=(uint32_t)(L-A->Lba)*PerBlock;
    for(I=0;I<PerBlock && First+I<A->Count;I++)
      Changed+=(uint32_t)Change(View,Data+(size_t)B*View->BlockBytes+(size_t)I*MTK_GPT_ENTRY_BYTES);
  }
  return Changed;
}
static void ClearReadPadding(const MTK_GPT_VIEW *View,const MTK_GPT_ARRAY *A,
                             uint64_t Lba,uint32_t Blocks,uint8_t *Data) {
  uint64_t Tail;
  uint32_t Padding,Offset,I;
  if(!A->Known || A->Count!=View->OrigCount || A->Crc!=View->OrigCrc) return;
  Tail=A->Lba+A->Blocks-1;
  if(Tail<Lba || Tail-Lba>=Blocks) return;
  Padding=(View->PaddedCount-View->OrigCount)*MTK_GPT_ENTRY_BYTES;
  Offset=View->BlockBytes-Padding;
  Data+=(size_t)(Tail-Lba)*View->BlockBytes;
  for(I=Offset;I<View->BlockBytes;I++) Data[I]=0;
}
uint32_t MtkGptViewRead(MTK_GPT_VIEW *View, uint64_t Lba, uint32_t Blocks, uint8_t *Data) {
  uint32_t N;
  if(!View || !Data || !Blocks || View->BlockBytes<512 || View->BlockBytes%MTK_GPT_ENTRY_BYTES) return 0;
  NoteHeaders(View,Lba,Blocks,Data);
  N=Walk(View,&View->Array[0],Lba,Blocks,Data,Mask)+Walk(View,&View->Array[1],Lba,Blocks,Data,Mask);
  /* Windows computes PartitionEntryArrayCRC32 over sector-rounded entry arrays
   * on write, and Windows Setup also needs >2 free slots (ESP+MSR+OS+WinRE)
   * on the stock 61-entry MTK table. Return zero entries within the
   * existing array blocks (61 -> 64) with their matching CRC. */
  if(View->Writable && View->PaddedCount>View->OrigCount) {
    uint32_t B;
    ClearReadPadding(View,&View->Array[0],Lba,Blocks,Data);
    ClearReadPadding(View,&View->Array[1],Lba,Blocks,Data);
    for(B=0;B<Blocks;B++) {
      uint64_t L=Lba+B; uint8_t *P=Data+(size_t)B*View->BlockBytes;
      if(L==1 || (View->PrimaryKnown && L==View->Alternate)) {
        uint32_t Size=HeaderOk(View,P);
        if(Size && Le32(P+80)==View->OrigCount && Le32(P+88)==View->OrigCrc) {
          Put32(P+80,View->PaddedCount);
          Put32(P+88,View->PaddedCrc);
          Put32(P+16,0);
          Put32(P+16,MtkGptCrc32(P,Size));
        }
      }
    }
  }
  View->Shown+=N;
  return N;
}
/* GPT areas: blocks 1..FirstUsable-1 and LastUsable+1..Alternate. */
static int InArea(const MTK_GPT_VIEW *View, uint64_t L) {
  return View->PrimaryKnown && ((L>=1 && L<View->FirstUsable) || (L>View->LastUsable && L<=View->Alternate));
}
int MtkGptViewWriteTouches(const MTK_GPT_VIEW *View, uint64_t Lba, uint32_t Blocks) {
  uint32_t B;
  if(!View || !View->PrimaryKnown) return 0;
  for(B=0;B<Blocks;B++) if(InArea(View,Lba+B)) return 1;
  return 0;
}
/* The entries of header H when they are inside this write with the
 * header's CRC: at its entry LBA or, for the primary, at LBA 2 (FixHeader).
 * Also accepts Windows' sector-rounded entry CRC when trailing slots are empty. */
static const uint8_t *EntriesIn(const MTK_GPT_VIEW *View, uint64_t Lba, uint32_t Blocks, const uint8_t *Data,
                                const uint8_t *H, uint32_t *Count) {
  uint64_t At[2]; uint32_t ArrayBlocks,Padded,I;
  *Count=Le32(H+80);
  if(Le32(H+84)!=MTK_GPT_ENTRY_BYTES || !*Count || *Count>MTK_GPT_MAX_ENTRIES) return 0;
  ArrayBlocks=(*Count*MTK_GPT_ENTRY_BYTES+View->BlockBytes-1)/View->BlockBytes;
  Padded=PaddedEntryCount(View,*Count);
  At[0]=Le64(H+72); At[1]=Le64(H+24)==1?2:At[0];
  for(I=0;I<2;I++) {
    const uint8_t *A;
    if(!Within(At[I],ArrayBlocks,Lba,Lba+Blocks)) continue;
    A=Data+(size_t)(At[I]-Lba)*View->BlockBytes;
    if(MtkGptCrc32(A,(size_t)*Count*MTK_GPT_ENTRY_BYTES)==Le32(H+88)) return A;
    if(Padded>*Count &&
       AllZero(A+(size_t)*Count*MTK_GPT_ENTRY_BYTES,(size_t)(Padded-*Count)*MTK_GPT_ENTRY_BYTES) &&
       MtkGptCrc32(A,(size_t)Padded*MTK_GPT_ENTRY_BYTES)==Le32(H+88)) return A;
  }
  return 0;
}
static int Overlaps(uint64_t Lba, uint32_t Blocks, uint64_t First, uint64_t Last) {
  return Lba<=Last && First<Lba+Blocks;
}
/* Exactly the blocks MtkGptViewRead looks at: the primary header (LBA 1),
 * the backup header once the primary is known, and the known entry arrays.
 * A read touching none of them leaves MtkGptViewRead without effect. */
int MtkGptViewReadTouches(const MTK_GPT_VIEW *View, uint64_t Lba, uint32_t Blocks) {
  unsigned I;
  if(!View || !Blocks) return 0;
  if(Overlaps(Lba,Blocks,1,1)) return 1;
  if(View->PrimaryKnown && Overlaps(Lba,Blocks,View->Alternate,View->Alternate)) return 1;
  for(I=0;I<2;I++) {
    const MTK_GPT_ARRAY *A=&View->Array[I];
    if(A->Known && A->Blocks && Overlaps(Lba,Blocks,A->Lba,A->Lba+A->Blocks-1)) return 1;
  }
  return 0;
}
static int RejectWrite(MTK_GPT_VIEW *View,MTK_GPT_WRITE_REJECT Reason,uint32_t Detail) {
  View->Refused++;
  View->WriteReject=Reason;
  View->WriteRejectDetail=Detail;
  return 0;
}
/* Refused once the firmware entries are known (an earlier read):
 *  - data into a firmware partition (format, raw writes);
 *  - block 0 without the protective MBR (clean, convert);
 *  - a header at LBA 1 or at the backup LBA unless its entries are in the
 *    same write and keep every firmware entry (same unique GUID, type and
 *    LBAs): partition deletes, "override" included;
 *  - the known entry arrays without such a header in the same write (clean).
 * Windows writes each GPT copy, header and entries, in one transfer (QEMU
 * write trace 11-30), so its layout changes pass when they keep firmware. */
int MtkGptViewWriteAllowed(MTK_GPT_VIEW *View, uint64_t Lba, uint32_t Blocks, const uint8_t *Data) {
  static const uint8_t Empty[16]={0};
  uint32_t B,K,I,Count,Headers=0;
  if(!View || !Data) return 0;
  View->WriteReject=MtkGptWriteAccepted;
  View->WriteRejectDetail=0;
  if(!Blocks) return 1;
  if(!View->Writable || !View->PrimaryKnown)
    return RejectWrite(View,MtkGptWriteUnverified,(uint32_t)Lba);
  if(Lba>View->Alternate || Blocks-1>View->Alternate-Lba)
    return RejectWrite(View,MtkGptWriteOutsideDisk,(uint32_t)Lba);
  if(!View->KeptCount) return 1;
  for(K=0;K<View->KeptCount;K++)
    if(Overlaps(Lba,Blocks,View->Kept[K].First,View->Kept[K].Last))
      return RejectWrite(View,MtkGptWriteProtectedRange,K);
  if(Lba==0 && (Data[510]!=0x55 || Data[511]!=0xaa || Data[450]!=0xee))
    return RejectWrite(View,MtkGptWriteBadMbr,0);
  for(B=0;B<Blocks;B++) {
    uint64_t L=Lba+B; const uint8_t *H=Data+(size_t)B*View->BlockBytes,*A;
    if(L!=1 && L!=View->Alternate) continue;
    if(!HeaderOk(View,H)) return RejectWrite(View,MtkGptWriteBadHeader,(uint32_t)L);
    if(Le64(H+24)!=L) return RejectWrite(View,MtkGptWriteHeaderLocation,(uint32_t)Le64(H+24));
    if(Le64(H+40)!=View->FirstUsable)
      return RejectWrite(View,MtkGptWriteFirstUsable,(uint32_t)Le64(H+40));
    if(Le64(H+48)!=View->LastUsable)
      return RejectWrite(View,MtkGptWriteLastUsable,(uint32_t)Le64(H+48));
    A=EntriesIn(View,Lba,Blocks,Data,H,&Count);
    if(!A) return RejectWrite(View,MtkGptWriteBadArray,Count);
    for(K=0;K<View->KeptCount;K++) {
      const MTK_GPT_KEPT *P=&View->Kept[K];
      for(I=0;I<Count;I++) {
        const uint8_t *E=A+(size_t)I*MTK_GPT_ENTRY_BYTES;
        if(Same(E+16,P->Id,16) && Same(E,BasicData,16) && Le64(E+32)==P->First && Le64(E+40)==P->Last) break;
      }
      if(I==Count) return RejectWrite(View,MtkGptWriteMissingPartition,K);
    }
    /* A new Windows partition may use the super/userdata extents, but it
     * must never overlap any retained Android, firmware, or calibration range. */
    for(I=0;I<Count;I++) {
      const uint8_t *E=A+(size_t)I*MTK_GPT_ENTRY_BYTES;
      uint64_t First,Last;
      if(Same(E,Empty,sizeof(Empty))) continue;
      First=Le64(E+32); Last=Le64(E+40);
      if(First<View->FirstUsable || Last>View->LastUsable || Last<First)
        return RejectWrite(View,MtkGptWriteBadExtent,I);
      for(K=0;K<View->KeptCount;K++) {
        const MTK_GPT_KEPT *P=&View->Kept[K];
        if(Same(E+16,P->Id,16)) {
          if(!Same(E,BasicData,16) || First!=P->First || Last!=P->Last)
            return RejectWrite(View,MtkGptWriteMovedPartition,I);
          break;
        }
        if(First<=P->Last && P->First<=Last)
          return RejectWrite(View,MtkGptWriteOverlappingPartition,I);
      }
    }
    Headers++;
  }
  if(!Headers)
    for(I=0;I<2;I++) {
      const MTK_GPT_ARRAY *A=&View->Array[I];
      if(A->Known && Overlaps(Lba,Blocks,A->Lba,A->Lba+A->Blocks-1))
        return RejectWrite(View,MtkGptWritePartialArray,(uint32_t)Lba);
    }
  return 1;
}
int MtkGptViewUnmapAllowed(MTK_GPT_VIEW *View, uint64_t Lba, uint32_t Blocks) {
  uint32_t K; int Refuse;
  if(!View) return 0;
  if(!Blocks) return 1;
  if(!View->Writable || !View->PrimaryKnown || Lba>View->Alternate ||
     Blocks-1>View->Alternate-Lba) {
    View->Refused++;
    return 0;
  }
  Refuse=Overlaps(Lba,Blocks,0,View->FirstUsable-1) || Overlaps(Lba,Blocks,View->LastUsable+1,View->Alternate);
  for(K=0;K<View->KeptCount && !Refuse;K++) Refuse=Overlaps(Lba,Blocks,View->Kept[K].First,View->Kept[K].Last);
  View->Refused+=(uint32_t)Refuse;
  return !Refuse;
}
/* Windows writes the primary header and its entries in one transfer from
 * LBA 1, so the entries land at LBA 2, but stores FirstUsable minus the entry
 * blocks as PartitionEntryLBA (2016 on a disk whose first usable LBA is 2048;
 * WinPE 26100, QEMU write trace 11-30, also without MtkUfs). On a table whose
 * count is not a multiple of the entries per block (stock MTK 61 entries on
 * 4 KiB blocks), Windows also computes PartitionEntryArrayCRC32 over the full
 * sector-rounded array (64 entries). Both make the GPT invalid for preloader,
 * LK and UEFI; repair PartitionEntryLBA -> 2 and Count -> block-aligned count
 * when the entries in the transfer match. */
static void FixHeader(MTK_GPT_VIEW *View, uint64_t Lba, uint32_t Blocks, uint8_t *Data, uint64_t HeaderLba) {
  uint8_t *H, *A=0; uint32_t Size,Count,ArrayBlocks,Padded,Changed=0; uint64_t Entries;
  if(Lba>HeaderLba || Lba+Blocks<=HeaderLba) return;
  H=Data+(size_t)(HeaderLba-Lba)*View->BlockBytes;
  if(!(Size=HeaderOk(View,H)) || Le64(H+24)!=HeaderLba || Le32(H+84)!=MTK_GPT_ENTRY_BYTES) return;
  Entries=Le64(H+72); Count=Le32(H+80);
  if(!Count || Count>MTK_GPT_MAX_ENTRIES) return;
  ArrayBlocks=(Count*MTK_GPT_ENTRY_BYTES+View->BlockBytes-1)/View->BlockBytes;
  Padded=PaddedEntryCount(View,Count);
  if(Within(Entries,ArrayBlocks,Lba,Lba+Blocks)) {
    uint8_t *Cand=Data+(size_t)(Entries-Lba)*View->BlockBytes;
    if(MtkGptCrc32(Cand,(size_t)Count*MTK_GPT_ENTRY_BYTES)==Le32(H+88)) return;
    if(Padded>Count &&
       AllZero(Cand+(size_t)Count*MTK_GPT_ENTRY_BYTES,(size_t)(Padded-Count)*MTK_GPT_ENTRY_BYTES) &&
       MtkGptCrc32(Cand,(size_t)Padded*MTK_GPT_ENTRY_BYTES)==Le32(H+88))
      A=Cand;
  }
  if(!A && HeaderLba==1 && Entries!=2 && 2+ArrayBlocks<=Le64(H+40) &&
     Within(2,ArrayBlocks,Lba,Lba+Blocks)) {
    uint8_t *Cand=Data+(size_t)(2-Lba)*View->BlockBytes;
    if(MtkGptCrc32(Cand,(size_t)Count*MTK_GPT_ENTRY_BYTES)==Le32(H+88)) {
      Put64(H+72,2); Changed=1;
    } else if(Padded>Count &&
              AllZero(Cand+(size_t)Count*MTK_GPT_ENTRY_BYTES,(size_t)(Padded-Count)*MTK_GPT_ENTRY_BYTES) &&
              MtkGptCrc32(Cand,(size_t)Padded*MTK_GPT_ENTRY_BYTES)==Le32(H+88)) {
      Put64(H+72,2); A=Cand; Changed=1;
    }
  }
  if(A) {
    Put32(H+80,Padded); Changed=1;
  }
  if(Changed) {
    Put32(H+16,0); Put32(H+16,MtkGptCrc32(H,Size));
    View->HeadersFixed++;
  }
}
/* Every whole entry in a GPT area block is unmasked, not only the arrays the
 * last headers named: Windows writes the entries before the header. */
uint32_t MtkGptViewWrite(MTK_GPT_VIEW *View, uint64_t Lba, uint32_t Blocks, uint8_t *Data) {
  uint32_t B,I,N=0,PerBlock;
  if(!View || !Data || !View->PrimaryKnown || View->BlockBytes%MTK_GPT_ENTRY_BYTES) return 0;
  PerBlock=View->BlockBytes/MTK_GPT_ENTRY_BYTES;
  for(B=0;B<Blocks;B++) {
    uint8_t *P=Data+(size_t)B*View->BlockBytes;
    if(!InArea(View,Lba+B) || Same(P,(const uint8_t *)"EFI PART",8)) continue;
    for(I=0;I<PerBlock;I++) N+=(uint32_t)Unmask(P+(size_t)I*MTK_GPT_ENTRY_BYTES);
  }
  FixHeader(View,Lba,Blocks,Data,1);
  if(View->PrimaryKnown) FixHeader(View,Lba,Blocks,Data,View->Alternate);
  NoteHeaders(View,Lba,Blocks,Data);
  View->Restored+=N;
  return N;
}
