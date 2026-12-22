/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "Ext4Read.h"
#include <string.h>

#define INCOMPAT_FILETYPE 0x2U
#define INCOMPAT_RECOVER 0x4U
/* extents, 64bit, flex_bg, metadata checksum seed, large_dir */
#define INCOMPAT_READABLE (INCOMPAT_FILETYPE | INCOMPAT_RECOVER | 0x40U | 0x80U | 0x200U | 0x2000U | 0x4000U)
#define INODE_EXTENTS 0x80000U
#define INODE_ENCRYPTED 0x800U
#define MODE_TYPE 0xF000U
#define MODE_DIRECTORY 0x4000U

#define JOURNAL_MAGIC 0xC03B3998U
#define JOURNAL_64BIT 0x2U
#define JOURNAL_CSUM2 0x8U
#define JOURNAL_CSUM3 0x10U
#define JOURNAL_READABLE (0x1U | JOURNAL_64BIT | 0x4U | JOURNAL_CSUM2 | JOURNAL_CSUM3)
#define TAG_ESCAPED 1U
#define TAG_SAME_UUID 2U
#define TAG_LAST 8U
#define SOURCE_ESCAPED (UINT64_C(1) << 63)

static uint32_t Le16(const uint8_t *P)
{
    return P[0] | (uint32_t)P[1] << 8;
}

static uint32_t Le32(const uint8_t *P)
{
    return Le16(P) | Le16(P + 2) << 16;
}

static uint32_t Be16(const uint8_t *P)
{
    return (uint32_t)P[0] << 8 | P[1];
}

static uint32_t Be32(const uint8_t *P)
{
    return Be16(P) << 16 | Be16(P + 2);
}

static MTK_EXT4_STATUS ReadBlock(MTK_EXT4 *Fs, uint64_t Block, uint8_t *Data)
{
    uint64_t Source = Block;
    if (Block >= Fs->Blocks)
        return MtkExt4Corrupt;
    for (uint32_t Index = 0; Index < Fs->RemapCount; ++Index)
        if (Fs->Remap[Index].Block == Block) {
            Source = Fs->Remap[Index].Source;
            break;
        }
    if (Fs->Read(Fs->Context, (Source & ~SOURCE_ESCAPED) * Fs->BlockBytes, Data, Fs->BlockBytes))
        return MtkExt4IoError;
    if (Source & SOURCE_ESCAPED) {
        static const uint8_t Magic[4] = {0xC0, 0x3B, 0x39, 0x98};
        memcpy(Data, Magic, sizeof(Magic));
    }
    return MtkExt4Ok;
}

MTK_EXT4_STATUS MtkExt4Inode(MTK_EXT4 *Fs, uint32_t Number, MTK_EXT4_INODE *Inode)
{
    if (!Number || Number > Fs->Inodes)
        return MtkExt4Corrupt;
    const uint64_t Descriptor = (uint64_t)((Number - 1U) / Fs->GroupInodes) * Fs->DescriptorBytes;
    const uint64_t Offset = (uint64_t)((Number - 1U) % Fs->GroupInodes) * Fs->InodeBytes;
    MTK_EXT4_STATUS Status = ReadBlock(Fs, Fs->FirstBlock + 1U + Descriptor / Fs->BlockBytes, Fs->Node);
    if (Status)
        return Status;
    const uint8_t *Raw = Fs->Node + Descriptor % Fs->BlockBytes;
    uint64_t Table = Le32(Raw + 8);
    if (Fs->DescriptorBytes >= 64U)
        Table |= (uint64_t)Le32(Raw + 0x28) << 32;
    Status = ReadBlock(Fs, Table + Offset / Fs->BlockBytes, Fs->Node);
    if (Status)
        return Status;
    Raw = Fs->Node + Offset % Fs->BlockBytes;
    Inode->Mode = Le16(Raw);
    Inode->Bytes = Le32(Raw + 4) | (uint64_t)Le32(Raw + 108) << 32;
    Inode->Flags = Le32(Raw + 32);
    memcpy(Inode->Map, Raw + 40, sizeof(Inode->Map));
    return (Inode->Flags & INODE_EXTENTS) && !(Inode->Flags & INODE_ENCRYPTED) ? MtkExt4Ok : MtkExt4Unsupported;
}

/* The extent tree; *Physical 0 = hole or unwritten extent. */
static MTK_EXT4_STATUS MapBlock(MTK_EXT4 *Fs, const MTK_EXT4_INODE *Inode, uint64_t Block, uint64_t *Physical)
{
    const uint8_t *Node = Inode->Map;
    uint32_t Capacity = sizeof(Inode->Map);
    *Physical = 0;
    for (unsigned Level = 0; Level < 6U; ++Level) {
        const uint32_t Entries = Le16(Node + 2), Depth = Le16(Node + 6);
        const uint8_t *Found = NULL;
        if (Le16(Node) != 0xF30AU || 12U + Entries * 12U > Capacity)
            return MtkExt4Corrupt;
        for (uint32_t Index = 1; Index <= Entries && Le32(Node + Index * 12U) <= Block; ++Index)
            Found = Node + Index * 12U;
        if (!Found)
            return MtkExt4Ok;
        if (!Depth) {
            const uint64_t Skip = Block - Le32(Found);
            if (Skip < Le16(Found + 4) && Le16(Found + 4) <= 32768U)
                *Physical = ((uint64_t)Le16(Found + 6) << 32 | Le32(Found + 8)) + Skip;
            return MtkExt4Ok;
        }
        const MTK_EXT4_STATUS Status = ReadBlock(Fs, (uint64_t)Le16(Found + 8) << 32 | Le32(Found + 4), Fs->Node);
        if (Status)
            return Status;
        Node = Fs->Node;
        Capacity = Fs->BlockBytes;
    }
    return MtkExt4Corrupt;
}

MTK_EXT4_STATUS MtkExt4Block(MTK_EXT4 *Fs, const MTK_EXT4_INODE *Inode, uint64_t Block, uint8_t *Data)
{
    uint64_t Physical;
    MTK_EXT4_STATUS Status = MapBlock(Fs, Inode, Block, &Physical);
    if (Status)
        return Status;
    if (Physical)
        return ReadBlock(Fs, Physical, Data);
    memset(Data, 0, Fs->BlockBytes);
    return MtkExt4Ok;
}

static void Forget(MTK_EXT4 *Fs, uint64_t Block)
{
    for (uint32_t Index = 0; Index < Fs->RemapCount; ++Index)
        if (Fs->Remap[Index].Block == Block) {
            Fs->Remap[Index] = Fs->Remap[--Fs->RemapCount];
            return;
        }
}

typedef struct {
    MTK_EXT4_INODE Inode;
    uint32_t Blocks, First, Features, TagBytes, Tail;
} JOURNAL;

static uint32_t Advance(const JOURNAL *J, uint32_t Block, uint32_t Count)
{
    Block += Count;
    return Block >= J->Blocks ? Block - J->Blocks + J->First : Block;
}

/* The block tags of a descriptor block. Replay records where each block's
 * newest copy is. */
static MTK_EXT4_STATUS Descriptor(MTK_EXT4 *Fs, const JOURNAL *J, uint32_t At, bool Replay, uint32_t *Count)
{
    uint32_t Offset = 12;
    for (*Count = 0; Offset + J->TagBytes <= Fs->BlockBytes - J->Tail;) {
        const uint8_t *Tag = Fs->Log + Offset;
        const uint32_t Flags = J->Features & JOURNAL_CSUM3 ? Be32(Tag + 4) : Be16(Tag + 6);
        uint64_t Block = Be32(Tag);
        if (J->Features & JOURNAL_64BIT)
            Block |= (uint64_t)Be32(Tag + 8) << 32;
        Offset += J->TagBytes + (Flags & TAG_SAME_UUID ? 0 : 16U);
        ++*Count;
        if (Replay) {
            uint64_t Source;
            MTK_EXT4_STATUS Status = MapBlock(Fs, &J->Inode, Advance(J, At, *Count), &Source);
            if (Status || !Source)
                return MtkExt4Journal;
            Forget(Fs, Block);
            if (Fs->RemapCount == MTK_EXT4_REMAPS)
                return MtkExt4Journal;
            Fs->Remap[Fs->RemapCount++] = (MTK_EXT4_REMAP){Block, Source | (Flags & TAG_ESCAPED ? SOURCE_ESCAPED : 0)};
        }
        if (Flags & TAG_LAST)
            break;
    }
    return MtkExt4Ok;
}

/* A revoked block was reused; its older copies in the journal are void. */
static void Revoke(MTK_EXT4 *Fs, const JOURNAL *J)
{
    const uint32_t Bytes = J->Features & JOURNAL_64BIT ? 8U : 4U;
    uint32_t End = Be32(Fs->Log + 12);
    if (End > Fs->BlockBytes)
        End = Fs->BlockBytes;
    for (uint32_t Offset = 16; Offset + Bytes <= End; Offset += Bytes)
        Forget(Fs, Bytes == 4U ? Be32(Fs->Log + Offset) :
                                 (uint64_t)Be32(Fs->Log + Offset) << 32 | Be32(Fs->Log + Offset + 4));
}

/* do_one_pass: the first pass finds the last committed transaction. */
static MTK_EXT4_STATUS WalkJournal(MTK_EXT4 *Fs, const JOURNAL *J, uint32_t Start, uint32_t Sequence,
                                   uint32_t *End, bool Replay)
{
    uint32_t At = Start;
    for (uint32_t Seen = 0; Seen < J->Blocks && (!Replay || Sequence != *End); ++Seen) {
        uint32_t Count = 0;
        MTK_EXT4_STATUS Status = MtkExt4Block(Fs, &J->Inode, At, Fs->Log);
        if (Status)
            return MtkExt4Journal;
        if (Be32(Fs->Log) != JOURNAL_MAGIC || Be32(Fs->Log + 8) != Sequence)
            break;
        switch (Be32(Fs->Log + 4)) {
        case 1:
            Status = Descriptor(Fs, J, At, Replay, &Count);
            break;
        case 2:
            ++Sequence;
            break;
        case 5:
            if (Replay)
                Revoke(Fs, J);
            break;
        default:
            Status = MtkExt4End;
            break;
        }
        if (Status == MtkExt4End)
            break;
        if (Status)
            return Status;
        At = Advance(J, At, Count + 1U);
    }
    if (!Replay)
        *End = Sequence;
    return MtkExt4Ok;
}

static MTK_EXT4_STATUS LoadJournal(MTK_EXT4 *Fs, uint32_t Number)
{
    JOURNAL J;
    MTK_EXT4_STATUS Status = MtkExt4Inode(Fs, Number, &J.Inode);
    if (!Status)
        Status = MtkExt4Block(Fs, &J.Inode, 0, Fs->Log);
    if (Status)
        return MtkExt4Journal;
    const uint8_t *Super = Fs->Log;
    const uint32_t Type = Be32(Super + 4), Start = Be32(Super + 28), Sequence = Be32(Super + 24);
    J.Blocks = Be32(Super + 16);
    J.First = Be32(Super + 20);
    J.Features = Type == 4U ? Be32(Super + 40) : 0;
    if (Be32(Super) != JOURNAL_MAGIC || (Type != 3U && Type != 4U) || Be32(Super + 12) != Fs->BlockBytes ||
        (J.Features & ~JOURNAL_READABLE) || !J.First || J.First >= J.Blocks || Start >= J.Blocks ||
        J.Blocks > J.Inode.Bytes / Fs->BlockBytes)
        return MtkExt4Journal;
    if (!Start)
        return MtkExt4Ok;
    /* journal_tag_bytes */
    J.TagBytes = J.Features & JOURNAL_CSUM3 ? 16U :
                 8U + (J.Features & JOURNAL_CSUM2 ? 2U : 0) + (J.Features & JOURNAL_64BIT ? 4U : 0);
    J.Tail = J.Features & (JOURNAL_CSUM2 | JOURNAL_CSUM3) ? 4U : 0;
    uint32_t End;
    Status = WalkJournal(Fs, &J, Start, Sequence, &End, false);
    return Status ? Status : WalkJournal(Fs, &J, Start, Sequence, &End, true);
}

MTK_EXT4_STATUS MtkExt4Open(MTK_EXT4 *Fs)
{
    uint8_t *Super = Fs->Node;
    Fs->RemapCount = 0;
    if (Fs->Read(Fs->Context, 1024, Super, 1024))
        return MtkExt4IoError;
    if (Le16(Super + 56) != 0xEF53U)
        return MtkExt4NoMagic;
    const uint32_t Incompatible = Le32(Super + 96), Journal = Le32(Super + 224), Shift = Le32(Super + 24);
    if (Shift > 2U || (Incompatible & ~INCOMPAT_READABLE) || !(Incompatible & INCOMPAT_FILETYPE))
        return MtkExt4Unsupported;
    Fs->BlockBytes = 1024U << Shift;
    Fs->Inodes = Le32(Super);
    Fs->Blocks = Le32(Super + 4) | (Incompatible & 0x80U ? (uint64_t)Le32(Super + 336) << 32 : 0);
    Fs->FirstBlock = Le32(Super + 20);
    Fs->GroupInodes = Le32(Super + 40);
    Fs->InodeBytes = Le16(Super + 88);
    Fs->DescriptorBytes = Incompatible & 0x80U ? Le16(Super + 254) : 32U;
    if (!Fs->GroupInodes || Fs->InodeBytes < 128U || (Fs->InodeBytes & (Fs->InodeBytes - 1U)) ||
        Fs->InodeBytes > Fs->BlockBytes || Fs->DescriptorBytes < 32U ||
        (Fs->DescriptorBytes & (Fs->DescriptorBytes - 1U)) || Fs->DescriptorBytes > Fs->BlockBytes)
        return MtkExt4Corrupt;
    return Incompatible & INCOMPAT_RECOVER ? LoadJournal(Fs, Journal) : MtkExt4Ok;
}

MTK_EXT4_STATUS MtkExt4Next(MTK_EXT4 *Fs, const MTK_EXT4_INODE *Directory, uint64_t *Position)
{
    while (*Position < Directory->Bytes) {
        const uint32_t Offset = (uint32_t)(*Position % Fs->BlockBytes);
        const MTK_EXT4_STATUS Status = MtkExt4Block(Fs, Directory, *Position / Fs->BlockBytes, Fs->Data);
        if (Status)
            return Status;
        const uint8_t *Raw = Fs->Data + Offset;
        if (Offset + 8U > Fs->BlockBytes)
            return MtkExt4Corrupt;
        const uint32_t Bytes = Le16(Raw + 4), Length = Raw[6], Type = Raw[7];
        if (Bytes < 8U + Length || (Bytes & 3U) || Bytes > Fs->BlockBytes - Offset)
            return MtkExt4Corrupt;
        *Position += Bytes;
        Fs->Entry.Number = Le32(Raw);
        if (!Fs->Entry.Number || (Type != 1U && Type != 2U) ||
            (Raw[8] == '.' && (Length == 1U || (Length == 2U && Raw[9] == '.'))))
            continue;
        Fs->Entry.Directory = Type == 2U;
        Fs->Entry.Length = Length;
        memcpy(Fs->Entry.Name, Raw + 8, Length);
        Fs->Entry.Name[Length] = 0;
        return MtkExt4Ok;
    }
    return MtkExt4End;
}

/* FsServer.c PathName offers the modem no other names. */
static bool Portable(const MTK_EXT4_ENTRY *Entry)
{
    for (uint32_t Index = 0; Index < Entry->Length; ++Index) {
        const uint8_t Ch = (uint8_t)Entry->Name[Index];
        if (Ch < 0x20 || strchr("\\\":<>|?*", Ch))
            return false;
    }
    return true;
}

static MTK_EXT4_STATUS CopyFile(MTK_EXT4 *Fs, const MTK_EXT4_INODE *Inode, const MDM_FS_BACKEND *Io, void *Context)
{
    void *File;
    if (Inode->Bytes > Fs->Blocks * Fs->BlockBytes)
        return MtkExt4Corrupt;
    if (Io->Open(Context, Fs->Path, MTK_FS_OPEN_CREATE_ALWAYS, &File))
        return MtkExt4WriteFailed;
    MTK_EXT4_STATUS Status = MtkExt4Ok;
    for (uint64_t Offset = 0; !Status && Offset < Inode->Bytes; Offset += Fs->BlockBytes) {
        const uint64_t Left = Inode->Bytes - Offset;
        const uint32_t Bytes = Left < Fs->BlockBytes ? (uint32_t)Left : Fs->BlockBytes;
        uint32_t Done;
        Status = Fs->Stopping(Fs->Context) ? MtkExt4Stopped :
                 MtkExt4Block(Fs, Inode, Offset / Fs->BlockBytes, Fs->Data);
        if (!Status && (Io->Write(Context, File, Offset, Fs->Data, Bytes, &Done) || Done != Bytes))
            Status = MtkExt4WriteFailed;
    }
    if (!Status && Io->Flush(Context, File))
        Status = MtkExt4WriteFailed;
    Io->Close(Context, File);
    return Status;
}

MTK_EXT4_STATUS MtkExt4Copy(MTK_EXT4 *Fs, const char *Folder, const MDM_FS_BACKEND *Io, void *Context,
                            const uint16_t *Target, uint32_t *Files)
{
    MTK_EXT4_STATUS Status = MtkExt4Inode(Fs, MTK_EXT4_ROOT, &Fs->Stack[0].Inode);
    uint32_t Level = 0, Length = 0;
    if (!Status && Folder) {
        uint64_t Position = 0;
        do
            Status = MtkExt4Next(Fs, &Fs->Stack[0].Inode, &Position);
        while (!Status && (!Fs->Entry.Directory || strcmp(Fs->Entry.Name, Folder)));
        if (Status == MtkExt4End)
            return MtkExt4NotFound;
        if (!Status)
            Status = MtkExt4Inode(Fs, Fs->Entry.Number, &Fs->Stack[0].Inode);
    }
    for (; Target[Length]; ++Length)
        Fs->Path[Length] = Target[Length];
    Fs->Stack[0].Position = 0;
    Fs->Stack[0].PathLength = Length;
    while (!Status) {
        MTK_EXT4_INODE Inode;
        Length = Fs->Stack[Level].PathLength;
        Status = Fs->Stopping(Fs->Context) ? MtkExt4Stopped :
                 MtkExt4Next(Fs, &Fs->Stack[Level].Inode, &Fs->Stack[Level].Position);
        if (Status == MtkExt4End) {
            if (!Level--)
                return MtkExt4Ok;
            Status = MtkExt4Ok;
            continue;
        }
        if (Status || !Portable(&Fs->Entry))
            continue;
        if (Length + Fs->Entry.Length + 2U > MDM_FS_PATH_CHARS)
            return MtkExt4Depth;
        Fs->Path[Length++] = '\\';
        for (uint32_t Index = 0; Index < Fs->Entry.Length; ++Index)
            Fs->Path[Length++] = (uint8_t)Fs->Entry.Name[Index];
        Fs->Path[Length] = 0;
        const bool Directory = Fs->Entry.Directory;
        Status = MtkExt4Inode(Fs, Fs->Entry.Number, &Inode);
        if (Status)
            break;
        if (((Inode.Mode & MODE_TYPE) == MODE_DIRECTORY) != Directory)
            return MtkExt4Corrupt;
        if (!Directory) {
            Status = CopyFile(Fs, &Inode, Io, Context);
            ++*Files;
            continue;
        }
        MDM_FS_STAT Stat;
        if (++Level == MTK_EXT4_DEPTH)
            return MtkExt4Depth;
        if (Io->Stat(Context, Fs->Path, &Stat) && Io->MakeDir(Context, Fs->Path))
            return MtkExt4WriteFailed;
        Fs->Stack[Level].Inode = Inode;
        Fs->Stack[Level].Position = 0;
        Fs->Stack[Level].PathLength = Length;
    }
    return Status;
}
