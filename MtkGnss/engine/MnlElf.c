// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "MnlElf.h"
#include "MnlPlatform.h"
#include "../MnlHost.h"

/* ---------------------------------------------------------------- SHA-256 */

static const uint32_t ShaK[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void ShaBlock(uint32_t H[8], const uint8_t *P)
{
    uint32_t W[64];
    for (int I = 0; I < 16; I++) {
        W[I] = (uint32_t)P[4 * I] << 24 | (uint32_t)P[4 * I + 1] << 16 | (uint32_t)P[4 * I + 2] << 8 | P[4 * I + 3];
    }
    for (int I = 16; I < 64; I++) {
        uint32_t S0 = ROR(W[I - 15], 7) ^ ROR(W[I - 15], 18) ^ (W[I - 15] >> 3);
        uint32_t S1 = ROR(W[I - 2], 17) ^ ROR(W[I - 2], 19) ^ (W[I - 2] >> 10);
        W[I] = W[I - 16] + S0 + W[I - 7] + S1;
    }
    uint32_t A = H[0], B = H[1], C = H[2], D = H[3], E = H[4], F = H[5], G = H[6], Hh = H[7];
    for (int I = 0; I < 64; I++) {
        uint32_t S1 = ROR(E, 6) ^ ROR(E, 11) ^ ROR(E, 25);
        uint32_t Ch = (E & F) ^ (~E & G);
        uint32_t T1 = Hh + S1 + Ch + ShaK[I] + W[I];
        uint32_t S0 = ROR(A, 2) ^ ROR(A, 13) ^ ROR(A, 22);
        uint32_t Maj = (A & B) ^ (A & C) ^ (B & C);
        uint32_t T2 = S0 + Maj;
        Hh = G;
        G = F;
        F = E;
        E = D + T1;
        D = C;
        C = B;
        B = A;
        A = T1 + T2;
    }
    H[0] += A, H[1] += B, H[2] += C, H[3] += D, H[4] += E, H[5] += F, H[6] += G, H[7] += Hh;
}

void MnlSha256(const void *Data, size_t Size, uint8_t Digest[32])
{
    uint32_t H[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    const uint8_t *P = Data;
    size_t Left = Size;
    while (Left >= 64) {
        ShaBlock(H, P);
        P += 64;
        Left -= 64;
    }
    uint8_t Tail[128];
    for (size_t I = 0; I < sizeof(Tail); I++) Tail[I] = 0;
    for (size_t I = 0; I < Left; I++) Tail[I] = P[I];
    Tail[Left] = 0x80;
    size_t Blocks = Left + 9 > 64 ? 2 : 1;
    uint64_t Bits = (uint64_t)Size * 8;
    for (int I = 0; I < 8; I++) Tail[Blocks * 64 - 1 - I] = (uint8_t)(Bits >> (8 * I));
    ShaBlock(H, Tail);
    if (Blocks == 2) ShaBlock(H, Tail + 64);
    for (int I = 0; I < 8; I++) {
        Digest[4 * I] = (uint8_t)(H[I] >> 24);
        Digest[4 * I + 1] = (uint8_t)(H[I] >> 16);
        Digest[4 * I + 2] = (uint8_t)(H[I] >> 8);
        Digest[4 * I + 3] = (uint8_t)H[I];
    }
}

/* ------------------------------------------------------------------- ELF */

#define PT_LOAD 1
#define PT_DYNAMIC 2
#define PT_INTERP 3
#define PT_TLS 7
#define PT_GNU_RELRO 0x6474e552
#define PF_X 1
#define PF_W 2
#define PF_R 4

#define DT_NULL 0
#define DT_PLTRELSZ 2
#define DT_HASH 4
#define DT_STRTAB 5
#define DT_SYMTAB 6
#define DT_RELA 7
#define DT_RELASZ 8
#define DT_RELAENT 9
#define DT_STRSZ 10
#define DT_SYMENT 11
#define DT_INIT 12
#define DT_FINI 13
#define DT_REL 17
#define DT_PLTREL 20
#define DT_TEXTREL 22
#define DT_JMPREL 23
#define DT_INIT_ARRAY 25
#define DT_FINI_ARRAY 26
#define DT_INIT_ARRAYSZ 27
#define DT_FINI_ARRAYSZ 28
#define DT_RELRSZ 35
#define DT_RELR 36
#define DT_RELRENT 37
#define DT_ANDROID_RELA 0x60000011
#define DT_ANDROID_RELASZ 0x60000012
#define DT_ANDROID_REL 0x6000000f
#define DT_ANDROID_RELR 0x6fffe000
#define DT_ANDROID_RELRSZ 0x6fffe001
#define DT_ANDROID_RELRENT 0x6fffe003
#define DT_GNU_HASH 0x6ffffef5

#define R_AARCH64_NONE 0
#define R_AARCH64_ABS64 257
#define R_AARCH64_GLOB_DAT 1025
#define R_AARCH64_JUMP_SLOT 1026
#define R_AARCH64_RELATIVE 1027

typedef struct {
    uint32_t Type, Flags;
    uint64_t Offset, Vaddr, Paddr, FileSize, MemSize, Align;
} PHDR;

typedef struct {
    const uint8_t *File;
    size_t FileSize;
    MNL_IMAGE *Image;
    PHDR Load[16];
    int LoadCount;
    uint64_t RelroStart, RelroEnd;
    MNL_ELF_RESOLVE Resolve;
    void *Context;
} LOADER;

static uint16_t Rd16(const uint8_t *P) { return (uint16_t)(P[0] | P[1] << 8); }
static uint32_t Rd32(const uint8_t *P) { return (uint32_t)P[0] | (uint32_t)P[1] << 8 | (uint32_t)P[2] << 16 | (uint32_t)P[3] << 24; }
static uint64_t Rd64(const uint8_t *P) { return Rd32(P) | (uint64_t)Rd32(P + 4) << 32; }
static void Wr64(uint8_t *P, uint64_t V)
{
    for (int I = 0; I < 8; I++) P[I] = (uint8_t)(V >> (8 * I));
}

static void Copy(void *Dst, const void *Src, size_t N)
{
    uint8_t *D = Dst;
    const uint8_t *S = Src;
    while (N--) *D++ = *S++;
}

static void Zero(void *Dst, size_t N)
{
    volatile uint8_t *D = Dst;
    while (N--) *D++ = 0;
}

static int StrEq(const char *A, const char *B)
{
    while (*A && *A == *B) A++, B++;
    return *A == *B;
}

/* Is [Vaddr, Vaddr+Size) inside the mapped image? */
static int InImage(const LOADER *L, uint64_t Vaddr, uint64_t Size)
{
    return Vaddr >= L->Image->MinVaddr && Size <= L->Image->Span &&
           Vaddr - L->Image->MinVaddr <= L->Image->Span - Size;
}

/* Inside a PT_LOAD and backed by file bytes (tables must be). */
static int InLoaded(const LOADER *L, uint64_t Vaddr, uint64_t Size, int Writable)
{
    for (int I = 0; I < L->LoadCount; I++) {
        const PHDR *P = &L->Load[I];
        uint64_t Limit = Writable ? P->MemSize : P->FileSize;
        if (Vaddr >= P->Vaddr && Size <= Limit && Vaddr - P->Vaddr <= Limit - Size) {
            if (!Writable || (P->Flags & PF_W)) {
                return 1;
            }
        }
    }
    return 0;
}

static uint8_t *At(const LOADER *L, uint64_t Vaddr)
{
    return L->Image->Base + (Vaddr - L->Image->MinVaddr);
}

static void AddMissing(MNL_IMAGE *Img, const char *Name)
{
    size_t Len = 0;
    while (Img->Missing[Len]) Len++;
    if (Len && Len + 1 < sizeof(Img->Missing)) Img->Missing[Len++] = ',';
    while (*Name && Len + 1 < sizeof(Img->Missing)) Img->Missing[Len++] = *Name++;
    Img->Missing[Len] = 0;
    Img->MissingImports++;
}

static int SymbolValue(LOADER *L, uint32_t Index, uint64_t *Value, int *Import)
{
    MNL_IMAGE *Img = L->Image;
    if (Index == 0 || Index >= Img->SymCount) {
        return MNL_E_IMAGE;
    }
    const uint8_t *S = Img->SymTab + 24ull * Index;
    uint32_t NameOff = Rd32(S);
    uint16_t Shndx = Rd16(S + 6);
    uint64_t StValue = Rd64(S + 8);
    if (NameOff >= Img->StrSize) {
        return MNL_E_IMAGE;
    }
    const char *Name = Img->StrTab + NameOff;
    /* the string must end inside the table */
    uint64_t N = NameOff;
    while (N < Img->StrSize && Img->StrTab[N]) N++;
    if (N >= Img->StrSize) {
        return MNL_E_IMAGE;
    }
    *Import = 0;
    if (Shndx != 0) {
        if (!InImage(L, StValue, 1)) {
            return MNL_E_IMAGE;
        }
        *Value = (uint64_t)(uintptr_t)At(L, StValue);
        return MNL_OK;
    }
    *Import = 1;
    const void *Target = L->Resolve ? L->Resolve(L->Context, Name) : 0;
    if (!Target) {
        AddMissing(Img, Name);
        *Value = 0;
        return MNL_E_SYMBOL;
    }
    *Value = (uint64_t)(uintptr_t)Target;
    return MNL_OK;
}

static int ApplyRela(LOADER *L, uint64_t Offset, uint64_t Info, int64_t Addend, int Jump)
{
    uint32_t Type = (uint32_t)Info;
    uint32_t Sym = (uint32_t)(Info >> 32);
    MNL_IMAGE *Img = L->Image;
    if (Type == R_AARCH64_NONE) {
        return MNL_OK;
    }
    if (!InLoaded(L, Offset, 8, 1)) {
        return MNL_E_IMAGE;
    }
    uint8_t *Where = At(L, Offset);
    switch (Type) {
    case R_AARCH64_RELATIVE:
        if (Sym) return MNL_E_IMAGE;
        Wr64(Where, (uint64_t)(uintptr_t)Img->Base - Img->MinVaddr + (uint64_t)Addend);
        return MNL_OK;
    case R_AARCH64_ABS64:
    case R_AARCH64_GLOB_DAT:
    case R_AARCH64_JUMP_SLOT: {
        if (Jump != (Type == R_AARCH64_JUMP_SLOT)) {
            return MNL_E_IMAGE;
        }
        uint64_t Value;
        int Import;
        int Status = SymbolValue(L, Sym, &Value, &Import);
        if (Status == MNL_E_SYMBOL) {
            Wr64(Where, 0);
            return MNL_OK; /* collected; reported after all relocations */
        }
        if (Status) return Status;
        if (Import) Img->ImportCount++;
        if (Type == R_AARCH64_ABS64) Img->Abs64Count++;
        if (Type == R_AARCH64_JUMP_SLOT) Img->JumpSlotCount++;
        Wr64(Where, Value + (uint64_t)Addend);
        return MNL_OK;
    }
    default:
        return MNL_E_IMAGE;
    }
}

typedef struct {
    const uint8_t *P, *End;
    int Bad;
} SLEB;

static int64_t SlebNext(SLEB *D)
{
    uint64_t V = 0;
    unsigned Shift = 0;
    uint8_t Byte;
    do {
        if (D->P >= D->End || Shift > 63) {
            D->Bad = 1;
            return 0;
        }
        Byte = *D->P++;
        V |= (uint64_t)(Byte & 0x7f) << Shift;
        Shift += 7;
    } while (Byte & 0x80);
    if (Shift < 64 && (Byte & 0x40)) {
        V |= ~0ull << Shift;
    }
    return (int64_t)V;
}

/* Android packed relocations ("APS2" followed by SLEB128 groups). */
static int ApplyPacked(LOADER *L, uint64_t Vaddr, uint64_t Size)
{
    if (Size < 4 || !InLoaded(L, Vaddr, Size, 0)) return MNL_E_IMAGE;
    const uint8_t *P = At(L, Vaddr);
    if (P[0] != 'A' || P[1] != 'P' || P[2] != 'S' || P[3] != '2') return MNL_E_IMAGE;
    SLEB D = {P + 4, P + Size, 0};
    int64_t Count = SlebNext(&D);
    uint64_t Offset = (uint64_t)SlebNext(&D);
    uint64_t Info = 0;
    int64_t Addend = 0;
    if (D.Bad || Count < 0 || Count > 1000000) return MNL_E_IMAGE;
    int64_t Done = 0;
    while (Done < Count) {
        int64_t GroupSize = SlebNext(&D);
        int64_t Flags = SlebNext(&D);
        int64_t GroupDelta = 0;
        if (D.Bad || GroupSize <= 0 || GroupSize > Count - Done) return MNL_E_IMAGE;
        if (Flags & 2) GroupDelta = SlebNext(&D);           /* grouped by offset delta */
        if (Flags & 1) Info = (uint64_t)SlebNext(&D);       /* grouped by info */
        if ((Flags & 8) && (Flags & 4)) Addend += SlebNext(&D); /* grouped by addend */
        else if (!(Flags & 8)) Addend = 0;
        for (int64_t I = 0; I < GroupSize; I++) {
            Offset += (uint64_t)((Flags & 2) ? GroupDelta : SlebNext(&D));
            if (!(Flags & 1)) Info = (uint64_t)SlebNext(&D);
            if ((Flags & 8) && !(Flags & 4)) Addend += SlebNext(&D);
            if (D.Bad) return MNL_E_IMAGE;
            int Status = ApplyRela(L, Offset, Info, Addend, 0);
            if (Status) return Status;
            L->Image->PackedCount++;
        }
        Done += GroupSize;
    }
    return MNL_OK;
}

static int ApplyRelr(LOADER *L, uint64_t Vaddr, uint64_t Size)
{
    if (Size % 8 || !InLoaded(L, Vaddr, Size, 0)) return MNL_E_IMAGE;
    const uint8_t *P = At(L, Vaddr);
    uint64_t Where = 0;
    uint64_t Delta = (uint64_t)(uintptr_t)L->Image->Base - L->Image->MinVaddr;
    for (uint64_t I = 0; I < Size / 8; I++) {
        uint64_t Entry = Rd64(P + 8 * I);
        if (!(Entry & 1)) {
            if (!InLoaded(L, Entry, 8, 1)) return MNL_E_IMAGE;
            uint8_t *W = At(L, Entry);
            Wr64(W, Rd64(W) + Delta);
            L->Image->RelrCount++;
            Where = Entry + 8;
        } else {
            uint64_t Bits = Entry >> 1;
            for (int B = 0; Bits; B++, Bits >>= 1) {
                if (Bits & 1) {
                    uint64_t A = Where + 8ull * (uint64_t)B;
                    if (!InLoaded(L, A, 8, 1)) return MNL_E_IMAGE;
                    uint8_t *W = At(L, A);
                    Wr64(W, Rd64(W) + Delta);
                    L->Image->RelrCount++;
                }
            }
            Where += 63 * 8;
        }
    }
    return MNL_OK;
}

static int ApplyRelaTable(LOADER *L, uint64_t Vaddr, uint64_t Size, int Jump)
{
    if (Size % 24 || !InLoaded(L, Vaddr, Size, 0)) return MNL_E_IMAGE;
    const uint8_t *P = At(L, Vaddr);
    for (uint64_t I = 0; I < Size / 24; I++) {
        const uint8_t *R = P + 24 * I;
        int Status = ApplyRela(L, Rd64(R), Rd64(R + 8), (int64_t)Rd64(R + 16), Jump);
        if (Status) return Status;
        if (!Jump) L->Image->RelaCount++;
    }
    return MNL_OK;
}

/* Number of dynamic symbols from DT_GNU_HASH. */
static int GnuHashCount(LOADER *L, uint64_t Vaddr, uint32_t *Count)
{
    if (!InLoaded(L, Vaddr, 16, 0)) return MNL_E_IMAGE;
    const uint8_t *H = At(L, Vaddr);
    uint32_t Buckets = Rd32(H), SymOffset = Rd32(H + 4), BloomSize = Rd32(H + 8);
    if (Buckets > 1000000 || BloomSize > 1000000) return MNL_E_IMAGE;
    uint64_t BucketsAt = Vaddr + 16 + 8ull * BloomSize;
    if (!InLoaded(L, BucketsAt, 4ull * Buckets, 0)) return MNL_E_IMAGE;
    uint32_t Max = 0;
    for (uint32_t I = 0; I < Buckets; I++) {
        uint32_t B = Rd32(At(L, BucketsAt + 4ull * I));
        if (B > Max) Max = B;
    }
    if (Max < SymOffset) {
        *Count = SymOffset;
        return MNL_OK;
    }
    uint64_t ChainAt = BucketsAt + 4ull * Buckets;
    for (uint32_t I = Max;; I++) {
        if (I - SymOffset > 1000000 || !InLoaded(L, ChainAt + 4ull * (I - SymOffset), 4, 0)) return MNL_E_IMAGE;
        if (Rd32(At(L, ChainAt + 4ull * (I - SymOffset))) & 1) {
            *Count = I + 1;
            return MNL_OK;
        }
    }
}

static int ProtectAll(LOADER *L)
{
    MNL_IMAGE *Img = L->Image;
    size_t Page = MnlOsPageSize();
    size_t Pages = Img->Span / Page;
    /* protection per page: union of the segments touching it */
    int Status = MnlOsProtect(Img->Base, Img->Span, MNL_PROT_NONE);
    if (Status) return Status;
    for (size_t Start = 0; Start < Pages;) {
        uint64_t PageVa = Img->MinVaddr + Start * Page;
        int Prot = MNL_PROT_NONE;
        for (int I = 0; I < L->LoadCount; I++) {
            const PHDR *P = &L->Load[I];
            if (P->MemSize && PageVa < P->Vaddr + P->MemSize && PageVa + Page > P->Vaddr) {
                int SegProt = (P->Flags & PF_R ? MNL_PROT_READ : 0) | (P->Flags & PF_W ? MNL_PROT_WRITE : 0) |
                              (P->Flags & PF_X ? MNL_PROT_EXEC : 0);
                if (L->RelroEnd > L->RelroStart && PageVa >= L->RelroStart && PageVa + Page <= L->RelroEnd) {
                    SegProt &= ~MNL_PROT_WRITE;
                }
                Prot |= SegProt;
            }
        }
        if ((Prot & MNL_PROT_WRITE) && (Prot & MNL_PROT_EXEC)) return MNL_E_IMAGE;
        size_t End = Start + 1;
        while (End < Pages) {
            uint64_t Va = Img->MinVaddr + End * Page;
            int P2 = MNL_PROT_NONE;
            for (int I = 0; I < L->LoadCount; I++) {
                const PHDR *P = &L->Load[I];
                if (P->MemSize && Va < P->Vaddr + P->MemSize && Va + Page > P->Vaddr) {
                    int SegProt = (P->Flags & PF_R ? MNL_PROT_READ : 0) | (P->Flags & PF_W ? MNL_PROT_WRITE : 0) |
                                  (P->Flags & PF_X ? MNL_PROT_EXEC : 0);
                    if (L->RelroEnd > L->RelroStart && Va >= L->RelroStart && Va + Page <= L->RelroEnd) {
                        SegProt &= ~MNL_PROT_WRITE;
                    }
                    P2 |= SegProt;
                }
            }
            if (P2 != Prot) break;
            End++;
        }
        if (Prot != MNL_PROT_NONE) {
            Status = MnlOsProtect(Img->Base + Start * Page, (End - Start) * Page, Prot);
            if (Status) return Status;
            if (Prot & MNL_PROT_EXEC) MnlOsFlushCode(Img->Base + Start * Page, (End - Start) * Page);
        }
        Start = End;
    }
    return MNL_OK;
}

int MnlElfLoad(const void *FileData, size_t FileSize, MNL_ELF_RESOLVE Resolve, void *Context, MNL_IMAGE *Image)
{
    LOADER L;
    const uint8_t *F = FileData;
    Zero(Image, sizeof(*Image));
    Zero(&L, sizeof(L));
    L.File = F;
    L.FileSize = FileSize;
    L.Image = Image;
    L.Resolve = Resolve;
    L.Context = Context;
    if (!F || FileSize < 64) return MNL_E_IMAGE;
    if (F[0] != 0x7f || F[1] != 'E' || F[2] != 'L' || F[3] != 'F' || F[4] != 2 || F[5] != 1 || F[6] != 1) {
        return MNL_E_IMAGE;
    }
    if (Rd16(F + 16) != 3 || Rd16(F + 18) != 183 || Rd32(F + 20) != 1) return MNL_E_IMAGE;
    uint64_t PhOff = Rd64(F + 32);
    uint16_t PhEntSize = Rd16(F + 54), PhNum = Rd16(F + 56);
    if (PhEntSize != 56 || PhNum == 0 || PhNum > 64 || PhOff > FileSize || (uint64_t)PhNum * 56 > FileSize - PhOff) {
        return MNL_E_IMAGE;
    }
    PHDR Dynamic = {0};
    int HaveDynamic = 0;
    uint64_t MinVa = ~0ull, MaxVa = 0;
    size_t Page = MnlOsPageSize();
    for (int I = 0; I < PhNum; I++) {
        const uint8_t *P = F + PhOff + 56ull * I;
        PHDR H = {Rd32(P), Rd32(P + 4), Rd64(P + 8), Rd64(P + 16), Rd64(P + 24), Rd64(P + 32), Rd64(P + 40), Rd64(P + 48)};
        if (H.Type == PT_TLS || H.Type == PT_INTERP) return MNL_E_IMAGE;
        if (H.Type == PT_DYNAMIC) {
            Dynamic = H;
            HaveDynamic = 1;
        }
        if (H.Type == PT_GNU_RELRO) {
            L.RelroStart = H.Vaddr & ~(uint64_t)(Page - 1);
            L.RelroEnd = (H.Vaddr + H.MemSize) & ~(uint64_t)(Page - 1);
            if (H.Vaddr + H.MemSize < H.Vaddr) return MNL_E_IMAGE;
        }
        if (H.Type != PT_LOAD) continue;
        if (L.LoadCount == 16) return MNL_E_IMAGE;
        if (H.FileSize > H.MemSize || H.Offset > FileSize || H.FileSize > FileSize - H.Offset) return MNL_E_IMAGE;
        if (H.MemSize > MNL_ELF_MAX_SPAN || H.Vaddr > MNL_ELF_MAX_SPAN * 4ull) return MNL_E_IMAGE;
        if (H.Align & (H.Align - 1)) return MNL_E_IMAGE;
        if (H.Align > 1 && (H.Vaddr - H.Offset) % H.Align) return MNL_E_IMAGE;
        if ((H.Flags & PF_W) && (H.Flags & PF_X)) return MNL_E_IMAGE;
        L.Load[L.LoadCount++] = H;
        if (H.Vaddr < MinVa) MinVa = H.Vaddr;
        if (H.Vaddr + H.MemSize > MaxVa) MaxVa = H.Vaddr + H.MemSize;
    }
    if (!L.LoadCount || !HaveDynamic) return MNL_E_IMAGE;
    MinVa &= ~(uint64_t)(Page - 1);
    uint64_t Span = (MaxVa - MinVa + Page - 1) & ~(uint64_t)(Page - 1);
    if (Span == 0 || Span > MNL_ELF_MAX_SPAN) return MNL_E_IMAGE;
    /* segments must not overlap */
    for (int I = 0; I < L.LoadCount; I++) {
        for (int J = I + 1; J < L.LoadCount; J++) {
            const PHDR *A = &L.Load[I], *B = &L.Load[J];
            if (A->Vaddr < B->Vaddr + B->MemSize && B->Vaddr < A->Vaddr + A->MemSize) return MNL_E_IMAGE;
        }
    }
    Image->MinVaddr = MinVa;
    Image->Span = (size_t)Span;
    Image->Base = MnlOsReserve((size_t)Span);
    if (!Image->Base) return MNL_E_MEMORY;
    for (int I = 0; I < L.LoadCount; I++) {
        const PHDR *H = &L.Load[I];
        Copy(At(&L, H->Vaddr), F + H->Offset, (size_t)H->FileSize);
        Zero(At(&L, H->Vaddr + H->FileSize), (size_t)(H->MemSize - H->FileSize)); /* BSS */
    }
    int Status = MNL_E_IMAGE;
    if (!InLoaded(&L, Dynamic.Vaddr, Dynamic.FileSize, 0) || Dynamic.FileSize % 16) goto fail;
    uint64_t Dyn[40] = {0};
    uint64_t AndroidRela = 0, AndroidRelaSize = 0, AndroidRelr = 0, AndroidRelrSize = 0, GnuHash = 0, Hash = 0;
    int Seen[40] = {0};
    for (uint64_t I = 0; I < Dynamic.FileSize / 16; I++) {
        const uint8_t *D = At(&L, Dynamic.Vaddr + 16 * I);
        uint64_t Tag = Rd64(D), Val = Rd64(D + 8);
        if (Tag == DT_NULL) break;
        if (Tag < 40) {
            Dyn[Tag] = Val;
            Seen[Tag] = 1;
        }
        if (Tag == DT_ANDROID_RELA) AndroidRela = Val;
        if (Tag == DT_ANDROID_RELASZ) AndroidRelaSize = Val;
        if (Tag == DT_ANDROID_RELR) AndroidRelr = Val;
        if (Tag == DT_ANDROID_RELRSZ) AndroidRelrSize = Val;
        if (Tag == DT_ANDROID_RELRENT && Val != 8) goto fail;
        if (Tag == DT_GNU_HASH) GnuHash = Val;
        if (Tag == DT_HASH) Hash = Val;
        if (Tag == DT_ANDROID_REL) goto fail;
    }
    if (Seen[DT_TEXTREL] || Seen[DT_REL]) goto fail;
    if (Seen[DT_SYMENT] && Dyn[DT_SYMENT] != 24) goto fail;
    if (Seen[DT_RELAENT] && Dyn[DT_RELAENT] != 24) goto fail;
    if (Seen[DT_RELRENT] && Dyn[DT_RELRENT] != 8) goto fail;
    if (Seen[DT_PLTREL] && Dyn[DT_PLTREL] != DT_RELA) goto fail;
    if (!Seen[DT_STRTAB] || !Seen[DT_SYMTAB] || !Seen[DT_STRSZ]) goto fail;
    if (!InLoaded(&L, Dyn[DT_STRTAB], Dyn[DT_STRSZ], 0)) goto fail;
    Image->StrTab = (const char *)At(&L, Dyn[DT_STRTAB]);
    Image->StrSize = Dyn[DT_STRSZ];
    if (GnuHash) {
        if (GnuHashCount(&L, GnuHash, &Image->SymCount)) goto fail;
    } else if (Hash) {
        if (!InLoaded(&L, Hash, 8, 0)) goto fail;
        Image->SymCount = Rd32(At(&L, Hash + 4));
    } else {
        goto fail;
    }
    if (!InLoaded(&L, Dyn[DT_SYMTAB], 24ull * Image->SymCount, 0)) goto fail;
    Image->SymTab = At(&L, Dyn[DT_SYMTAB]);
    if (Seen[DT_INIT]) Image->Init = Dyn[DT_INIT];
    if (Seen[DT_FINI]) Image->Fini = Dyn[DT_FINI];
    if (Seen[DT_INIT_ARRAY]) {
        if (Dyn[DT_INIT_ARRAYSZ] % 8 || !InLoaded(&L, Dyn[DT_INIT_ARRAY], Dyn[DT_INIT_ARRAYSZ], 1)) goto fail;
        Image->InitArray = Dyn[DT_INIT_ARRAY];
        Image->InitArrayCount = Dyn[DT_INIT_ARRAYSZ] / 8;
    }
    if (Seen[DT_FINI_ARRAY]) {
        if (Dyn[DT_FINI_ARRAYSZ] % 8 || !InLoaded(&L, Dyn[DT_FINI_ARRAY], Dyn[DT_FINI_ARRAYSZ], 1)) goto fail;
        Image->FiniArray = Dyn[DT_FINI_ARRAY];
        Image->FiniArrayCount = Dyn[DT_FINI_ARRAYSZ] / 8;
    }
    /* order: RELR (relative), RELA / packed RELA, then JUMP_SLOT */
    uint64_t Relr = Seen[DT_RELR] ? Dyn[DT_RELR] : AndroidRelr;
    uint64_t RelrSize = Seen[DT_RELR] ? Dyn[DT_RELRSZ] : AndroidRelrSize;
    if (Relr && (Status = ApplyRelr(&L, Relr, RelrSize))) goto fail;
    if (Seen[DT_RELA] && Dyn[DT_RELASZ] && (Status = ApplyRelaTable(&L, Dyn[DT_RELA], Dyn[DT_RELASZ], 0))) goto fail;
    if (AndroidRela && (Status = ApplyPacked(&L, AndroidRela, AndroidRelaSize))) goto fail;
    if (Seen[DT_JMPREL] && (Status = ApplyRelaTable(&L, Dyn[DT_JMPREL], Dyn[DT_PLTRELSZ], 1))) goto fail;
    if (Image->MissingImports) {
        Status = MNL_E_SYMBOL;
        goto fail;
    }
    if ((Status = ProtectAll(&L))) goto fail;
    return MNL_OK;
fail:
    if (Status == MNL_OK) Status = MNL_E_IMAGE;
    MnlOsRelease(Image->Base, Image->Span);
    Image->Base = 0;
    return Status;
}

void *MnlElfSymbol(const MNL_IMAGE *Image, const char *Name)
{
    if (!Image->Base) return 0;
    for (uint32_t I = 1; I < Image->SymCount; I++) {
        const uint8_t *S = Image->SymTab + 24ull * I;
        uint32_t NameOff = Rd32(S);
        uint16_t Shndx = Rd16(S + 6);
        uint64_t Value = Rd64(S + 8);
        uint8_t Type = S[4] & 0xf;
        if (!Shndx || NameOff >= Image->StrSize || (Type != 1 && Type != 2)) continue;
        if (StrEq(Image->StrTab + NameOff, Name) && Value >= Image->MinVaddr &&
            Value - Image->MinVaddr < Image->Span) {
            return Image->Base + (Value - Image->MinVaddr);
        }
    }
    return 0;
}

void MnlElfUnload(MNL_IMAGE *Image)
{
    if (Image->Base) {
        MnlOsRelease(Image->Base, Image->Span);
        Image->Base = 0;
    }
}
