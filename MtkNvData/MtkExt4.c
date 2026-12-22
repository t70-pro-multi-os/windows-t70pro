/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Offsets, checks and journal passes are those of Linux 6.12 fs/ext4 and
 * fs/jbd2, the code that wrote the partitions; comments name its functions. */
#include "MtkExt4.h"
#include <string.h>

#define SUPER_OFFSET 1024U
#define SUPER_BYTES 1024U
#define ROOT_INODE 2U
#define NO_BLOCK UINT32_MAX

#define COMPAT_JOURNAL 0x4U
#define INCOMPAT_RECOVER 0x4U
#define INCOMPAT_64BIT 0x80U
#define INCOMPAT_KNOWN (0x2U /* filetype */ | INCOMPAT_RECOVER | 0x40U /* extents */ | \
                        INCOMPAT_64BIT | 0x200U /* flex_bg */)
#define RO_COMPAT_GDT_CSUM 0x10U
#define RO_COMPAT_METADATA_CSUM 0x400U
#define INODE_EXTENTS 0x80000U
#define INODE_REFUSED (0x4U /* compressed */ | 0x800U /* encrypted */ | 0x10000000U /* inline data */)

#define LOG_MAGIC 0xc03b3998U
#define LOG_DESCRIPTOR 1U
#define LOG_COMMIT 2U
#define LOG_SUPER_V1 3U
#define LOG_SUPER_V2 4U
#define LOG_REVOKE 5U
#define LOG_64BIT 0x2U
#define LOG_SUMS_V2 0x8U
#define LOG_SUMS_V3 0x10U
#define LOG_SUMS (LOG_SUMS_V2 | LOG_SUMS_V3)
/* Asynchronous commits, fast commits and version 1 checksums need mount
 * options or features that the stock fstab does not have. */
#define LOG_KNOWN (0x1U /* revoke */ | LOG_64BIT | LOG_SUMS)
#define TAG_ESCAPED 0x1U
#define TAG_SAME_UUID 0x2U
#define TAG_LAST 0x8U

typedef struct {
    uint32_t Block, From; /* From holds the newest contents of Block */
    uint32_t Order;       /* transaction, the oldest of the log is 1; 0 = free entry */
    uint32_t Escaped, Checksum;
} REPLAY;

typedef struct {
    MTK_EXT4_FILE File;
    REPLAY *Table;
    uint32_t Mask;
    uint32_t First, Blocks;   /* the log's place in the file */
    uint32_t Start, Sequence; /* its oldest transaction */
    uint32_t Count;           /* complete transactions */
    uint32_t Features, Seed, TagBytes, TailBytes;
} JOURNAL;

static uint32_t Le16(const uint8_t *P) { return P[0] | (uint32_t)P[1] << 8; }
static uint32_t Le32(const uint8_t *P) { return Le16(P) | Le16(P + 2) << 16; }
static uint32_t Be16(const uint8_t *P) { return P[1] | (uint32_t)P[0] << 8; }
static uint32_t Be32(const uint8_t *P) { return Be16(P + 2) | Be16(P) << 16; }

static uint32_t Crc16(uint32_t Sum, const uint8_t *Data, uint32_t Bytes)
{
    while (Bytes--) {
        Sum ^= *Data++;
        for (int Bit = 0; Bit < 8; ++Bit)
            Sum = Sum >> 1 ^ (Sum & 1 ? 0xa001U : 0);
    }
    return Sum;
}

/* The checksum's own four bytes, at Field, and all bytes from End on count as zeros. */
static uint32_t Crc32c(uint32_t Sum, const uint8_t *Data, uint32_t Bytes, uint32_t Field, uint32_t End)
{
    for (uint32_t At = 0; At < Bytes; ++At) {
        if (At < End && At - Field >= 4)
            Sum ^= Data[At];
        for (int Bit = 0; Bit < 8; ++Bit)
            Sum = Sum >> 1 ^ (Sum & 1 ? 0x82f63b78U : 0);
    }
    return Sum;
}

static bool SizeIn(uint32_t Bytes, uint32_t Least, uint32_t Most)
{
    return Bytes >= Least && Bytes <= Most && !(Bytes & (Bytes - 1));
}

/* The entry of a block, or the free one where it belongs: at least half of
 * the table stays free. */
static REPLAY *Lookup(REPLAY *Table, uint32_t Mask, uint32_t Block)
{
    for (uint32_t At = Block;; ++At) {
        REPLAY *Entry = &Table[At & Mask];
        if (!Entry->Order || Entry->Block == Block)
            return Entry;
    }
}

static const REPLAY *Newest(const MTK_EXT4 *Fs, uint32_t Block)
{
    const REPLAY *Entry = Fs->ReplayMask ? Lookup(Fs->Replay, Fs->ReplayMask, Block) : NULL;
    return Entry && Entry->Order ? Entry : NULL;
}

static MTK_EXT4_STATUS ReadRaw(const MTK_EXT4 *Fs, uint32_t Block, uint32_t Count, uint8_t *Buffer)
{
    if (Block >= Fs->Blocks || Count > Fs->Blocks - Block)
        return MtkExt4Corrupt;
    return Fs->Read(Fs->Context, (uint64_t)Block * Fs->BlockBytes, Buffer, Count * Fs->BlockBytes) ?
           MtkExt4Io : MtkExt4Ok;
}

static MTK_EXT4_STATUS ReadBlock(const MTK_EXT4 *Fs, uint32_t Block, uint8_t *Buffer)
{
    static const uint8_t Magic[] = {0xc0, 0x3b, 0x39, 0x98};
    const REPLAY *Copy = Newest(Fs, Block);
    const MTK_EXT4_STATUS Status = ReadRaw(Fs, Copy ? Copy->From : Block, 1, Buffer);
    if (!Status && Copy && Copy->Escaped)
        memcpy(Buffer, Magic, sizeof(Magic));
    return Status;
}

static MTK_EXT4_STATUS Load(MTK_EXT4 *Fs, unsigned Slot, uint32_t Block, const uint8_t **Data)
{
    if (Block >= Fs->Blocks)
        return MtkExt4Corrupt;
    *Data = Fs->Slots[Slot].Data;
    if (Fs->Slots[Slot].Block == Block)
        return MtkExt4Ok;
    Fs->Slots[Slot].Block = NO_BLOCK;
    const MTK_EXT4_STATUS Status = ReadBlock(Fs, Block, Fs->Slots[Slot].Data);
    if (!Status)
        Fs->Slots[Slot].Block = Block;
    return Status;
}

/* ext4_block_to_path, ext4_get_branch. The stock system makes extents, but not
 * for the folder that its e2fsck puts in place of a lost root or lost+found
 * (e2fsck/pass3.c). */
static MTK_EXT4_STATUS MapIndirect(MTK_EXT4 *Fs, const MTK_EXT4_FILE *File, uint32_t Logical, uint32_t *Physical)
{
    const uint32_t PerBlock = Fs->BlockBytes / 4;
    const uint8_t *Node = File->Map;
    uint32_t Index = Logical;
    uint64_t Rest = 0, Span = 1; /* the blocks that an entry of Node covers */
    if (Logical >= 12) {
        Index = 12;
        Rest = Logical - 12;
        for (Span = PerBlock; Rest >= Span; Span *= PerBlock, ++Index)
            Rest -= Span;
        if (Index > 14)
            return MtkExt4Corrupt;
    }
    for (;;) {
        *Physical = Le32(Node + Index * 4);
        if (*Physical && (*Physical <= Fs->FirstBlock || *Physical >= Fs->Blocks))
            return MtkExt4Corrupt;
        if (!*Physical || Span == 1)
            return MtkExt4Ok;
        const MTK_EXT4_STATUS Status = Load(Fs, MtkExt4Node, *Physical, &Node);
        if (Status)
            return Status;
        Span /= PerBlock;
        Index = (uint32_t)(Rest / Span);
        Rest %= Span;
    }
}

/* ext4_find_extent with the checks of __ext4_ext_check: the run of blocks from
 * Logical on. *Physical is 0 for a hole and for blocks that were not written. */
static MTK_EXT4_STATUS Map(MTK_EXT4 *Fs, const MTK_EXT4_FILE *File, uint32_t Logical, uint32_t *Physical, uint32_t *Run)
{
    if (!File->Extents) {
        *Run = 1;
        return MapIndirect(Fs, File, Logical, Physical);
    }
    const uint8_t *Node = File->Map;
    uint32_t Capacity = (sizeof(File->Map) - 12) / 12, Depth = Le16(Node + 6);
    uint64_t Low = 0, High = 1ULL << 32; /* what Node covers */
    if (Depth > 5) /* EXT4_MAX_EXTENT_DEPTH */
        return MtkExt4Corrupt;
    for (;; --Depth) {
        const uint32_t Entries = Le16(Node + 2), Max = Le16(Node + 4);
        if (Le16(Node) != 0xf30a || Le16(Node + 6) != Depth || !Max || Max > Capacity || Entries > Max ||
            (Depth && !Entries))
            return MtkExt4Corrupt;
        const uint8_t *Found = NULL;
        uint64_t Free = Low, Next = High;
        for (uint32_t Index = 0; Index < Entries; ++Index) {
            const uint8_t *Entry = Node + 12 + Index * 12;
            const uint64_t First = Le32(Entry);
            const uint32_t Upper = Le16(Entry + (Depth ? 8 : 6)), Start = Le32(Entry + (Depth ? 4 : 8));
            uint32_t Count = Depth ? 1 : Le16(Entry + 4);
            if (Count > 32768) /* EXT_INIT_MAX_LEN: allocated, not written */
                Count -= 32768;
            if (First < Free || (!Index && Node != File->Map && First != Low) || !Count || First + Count > High ||
                Upper || Start <= Fs->FirstBlock || Start >= Fs->Blocks || Count > Fs->Blocks - Start)
                return MtkExt4Corrupt;
            Free = First + Count;
            if (First <= Logical)
                Found = Entry;
            else if (Next == High)
                Next = First;
        }
        if (Depth && Found) {
            const uint32_t Block = Le32(Found + 4);
            Low = Le32(Found);
            High = Next;
            Capacity = (Fs->BlockBytes - 12) / 12;
            const MTK_EXT4_STATUS Status = Load(Fs, MtkExt4Node, Block, &Node);
            if (Status)
                return Status;
            continue;
        }
        if (Found) {
            const uint32_t Raw = Le16(Found + 4), Count = Raw > 32768 ? Raw - 32768 : Raw;
            const uint32_t Skip = Logical - Le32(Found);
            if (Skip < Count) {
                *Physical = Raw > 32768 ? 0 : Le32(Found + 8) + Skip;
                *Run = Count - Skip;
                return MtkExt4Ok;
            }
        }
        *Physical = 0;
        *Run = Next - Logical > UINT32_MAX ? UINT32_MAX : (uint32_t)(Next - Logical);
        return MtkExt4Ok;
    }
}

/* ext4_group_desc_csum of the uninit_bg feature. */
static uint32_t GroupSum(const MTK_EXT4 *Fs, uint32_t Group, const uint8_t *Data)
{
    const uint8_t Number[] = {(uint8_t)Group, (uint8_t)(Group >> 8), (uint8_t)(Group >> 16), (uint8_t)(Group >> 24)};
    const uint32_t Sum = Crc16(Crc16(0xffff, Fs->Uuid, sizeof(Fs->Uuid)), Number, sizeof(Number));
    return Crc16(Crc16(Sum, Data, 0x1e), Data + 0x20, Fs->GroupBytes - 0x20);
}

/* __ext4_get_inode_loc, __ext4_iget */
MTK_EXT4_STATUS MtkExt4Open(MTK_EXT4 *Fs, uint32_t Inode, MTK_EXT4_FILE *File)
{
    if (!Inode || Inode > Fs->Inodes)
        return MtkExt4Corrupt;
    const uint32_t Group = (Inode - 1) / Fs->InodesPerGroup, Index = (Inode - 1) % Fs->InodesPerGroup;
    const uint32_t Groups = Fs->BlockBytes / Fs->GroupBytes, Inodes = Fs->BlockBytes / Fs->InodeBytes;
    const uint8_t *Data;
    MTK_EXT4_STATUS Status = Load(Fs, MtkExt4Group, SUPER_OFFSET / Fs->BlockBytes + 1 + Group / Groups, &Data);
    if (Status)
        return Status;
    Data += Group % Groups * Fs->GroupBytes;
    if ((Fs->RoCompat & (RO_COMPAT_GDT_CSUM | RO_COMPAT_METADATA_CSUM)) == RO_COMPAT_GDT_CSUM &&
        GroupSum(Fs, Group, Data) != Le16(Data + 0x1e))
        return MtkExt4Checksum;
    const uint32_t Table = Le32(Data + 8), Upper = Fs->Incompat & INCOMPAT_64BIT ? Le32(Data + 0x28) : 0;
    if (Upper || Table <= Fs->FirstBlock || Table >= Fs->Blocks || Index / Inodes >= Fs->Blocks - Table)
        return MtkExt4Corrupt;
    Status = Load(Fs, MtkExt4Inode, Table + Index / Inodes, &Data);
    if (Status)
        return Status;
    Data += Index % Inodes * Fs->InodeBytes;
    memset(File, 0, sizeof(*File));
    File->Mode = (uint16_t)Le16(Data);
    if (!Le16(Data + 0x1a)) /* i_links_count: deleted */
        return MtkExt4Corrupt;
    if (!MtkExt4IsFile(File) && !MtkExt4IsFolder(File))
        return MtkExt4Ok;
    const uint32_t Flags = Le32(Data + 0x20);
    File->Bytes = Le32(Data + 4) | (MtkExt4IsFile(File) ? (uint64_t)Le32(Data + 0x6c) << 32 : 0);
    if (Flags & INODE_REFUSED || File->Bytes > Fs->Bytes)
        return MtkExt4Unsupported;
    if (MtkExt4IsFolder(File) && (!File->Bytes || File->Bytes % Fs->BlockBytes))
        return MtkExt4Corrupt;
    File->Accessed = (int32_t)Le32(Data + 0x08);
    File->Changed = (int32_t)Le32(Data + 0x0c);
    File->Modified = (int32_t)Le32(Data + 0x10);
    File->Extents = Flags & INODE_EXTENTS;
    memcpy(File->Map, Data + 0x28, sizeof(File->Map));
    return MtkExt4Ok;
}

/* The blocks of a hashed directory read as ordinary ones, with the hash data
 * inside the records of ".." and of unused entries. */
MTK_EXT4_STATUS MtkExt4Next(MTK_EXT4 *Fs, const MTK_EXT4_FILE *Folder, uint64_t *Position, MTK_EXT4_ENTRY *Entry)
{
    while (*Position < Folder->Bytes) {
        const uint32_t Left = Fs->BlockBytes - (uint32_t)(*Position % Fs->BlockBytes);
        const uint8_t *Data;
        uint32_t Block, Run;
        MTK_EXT4_STATUS Status = Map(Fs, Folder, (uint32_t)(*Position / Fs->BlockBytes), &Block, &Run);
        if (!Status)
            Status = Block ? Load(Fs, MtkExt4Name, Block, &Data) : MtkExt4Corrupt;
        if (Status)
            return Status;
        /* __ext4_check_dir_entry */
        if (Left < 12)
            return MtkExt4Corrupt;
        Data += Fs->BlockBytes - Left;
        const uint32_t Bytes = Le16(Data + 4), Length = Data[6];
        if (Bytes < 12 || Bytes % 4 || Bytes < 8 + Length || Bytes > Left || (Bytes != Left && Left - Bytes < 12))
            return MtkExt4Corrupt;
        *Position += Bytes;
        Entry->Inode = Le32(Data);
        Entry->Length = Length;
        Data += 8;
        if (!Entry->Inode || (Length == 1 && Data[0] == '.') || (Length == 2 && Data[0] == '.' && Data[1] == '.'))
            continue;
        memcpy(Entry->Name, Data, Length);
        Entry->Name[Length] = 0;
        return Length && !memchr(Data, 0, Length) && !memchr(Data, '/', Length) ? MtkExt4Ok : MtkExt4Corrupt;
    }
    return MtkExt4End;
}

MTK_EXT4_STATUS MtkExt4Find(MTK_EXT4 *Fs, const char *Path, MTK_EXT4_FILE *File)
{
    MTK_EXT4_ENTRY Entry;
    MTK_EXT4_STATUS Status = MtkExt4Open(Fs, ROOT_INODE, File);
    while (!Status && *Path) {
        uint32_t Length = 0;
        uint64_t Position = 0;
        while (Path[Length] && Path[Length] != '/')
            ++Length;
        do
            Status = MtkExt4IsFolder(File) ? MtkExt4Next(Fs, File, &Position, &Entry) : MtkExt4End;
        while (!Status && (Entry.Length != Length || memcmp(Entry.Name, Path, Length)));
        if (!Status)
            Status = MtkExt4Open(Fs, Entry.Inode, File);
        else if (Status == MtkExt4End)
            Status = MtkExt4NotFound;
        Path += Length + (Path[Length] == '/');
    }
    return Status;
}

MTK_EXT4_STATUS MtkExt4Read(MTK_EXT4 *Fs, const MTK_EXT4_FILE *File, uint64_t Offset, void *Buffer, uint32_t Bytes)
{
    uint8_t *To = Buffer;
    if (Offset > File->Bytes || Bytes > File->Bytes - Offset)
        return MtkExt4Corrupt;
    while (Bytes) {
        const uint32_t Skip = (uint32_t)(Offset % Fs->BlockBytes);
        uint32_t Block, Run, Part = Fs->BlockBytes - Skip < Bytes ? Fs->BlockBytes - Skip : Bytes;
        MTK_EXT4_STATUS Status = Map(Fs, File, (uint32_t)(Offset / Fs->BlockBytes), &Block, &Run);
        if (Status)
            return Status;
        if (!Block) {
            memset(To, 0, Part);
        } else if (Part < Fs->BlockBytes) {
            const uint8_t *Data;
            Status = Load(Fs, MtkExt4Data, Block, &Data);
            if (!Status)
                memcpy(To, Data + Skip, Part);
        } else if (Newest(Fs, Block)) {
            Status = ReadBlock(Fs, Block, To);
        } else { /* whole blocks without a newer copy, in one read */
            uint32_t Count = 1;
            while (Count < Run && Count < Bytes / Fs->BlockBytes && !Newest(Fs, Block + Count))
                ++Count;
            Part *= Count;
            Status = ReadRaw(Fs, Block, Count, To);
        }
        if (Status)
            return Status;
        To += Part;
        Offset += Part;
        Bytes -= Part;
    }
    return MtkExt4Ok;
}

/* The block at a position of the log, counted from its oldest block. */
static MTK_EXT4_STATUS LogBlock(MTK_EXT4 *Fs, const JOURNAL *J, uint32_t Position, uint32_t *Block)
{
    uint32_t Run;
    if (Position >= J->Blocks)
        return MtkExt4Corrupt;
    const MTK_EXT4_STATUS Status =
        Map(Fs, &J->File, J->First + (J->Start - J->First + Position) % J->Blocks, Block, &Run);
    return Status || *Block ? Status : MtkExt4Corrupt;
}

/* The tags of a descriptor block. With Order, each one becomes the newest
 * copy of its block; without, they are only counted (count_tags). */
static MTK_EXT4_STATUS Tags(MTK_EXT4 *Fs, const JOURNAL *J, const uint8_t *Data, uint32_t Order, uint32_t *Position)
{
    const uint32_t End = Fs->BlockBytes - J->TailBytes;
    uint32_t Flags = 0;
    for (uint32_t At = 12; At + J->TagBytes <= End && !(Flags & TAG_LAST); ++*Position) {
        const uint8_t *Tag = Data + At;
        Flags = Be16(Tag + 6);
        At += J->TagBytes + (Flags & TAG_SAME_UUID ? 0 : 16);
        if (!Order)
            continue;
        uint32_t From;
        const uint32_t Block = Be32(Tag);
        const MTK_EXT4_STATUS Status = LogBlock(Fs, J, *Position, &From);
        if (Status)
            return Status;
        if (Block >= Fs->Blocks || (J->Features & LOG_64BIT && Be32(Tag + 8)))
            return MtkExt4Corrupt;
        *Lookup(J->Table, J->Mask, Block) = (REPLAY){Block, From, Order, Flags & TAG_ESCAPED,
            J->Features & LOG_SUMS_V3 ? Be32(Tag + 12) : Be16(Tag + 4)};
    }
    return MtkExt4Ok;
}

/* scan_revoke_records and jbd2_journal_test_revoke: copies up to and in the
 * transaction of the revoke are void. Only the newest copy is looked at: if it
 * is void, so are the older ones. */
static MTK_EXT4_STATUS Revokes(const MTK_EXT4 *Fs, const JOURNAL *J, const uint8_t *Data, uint32_t Order)
{
    const uint32_t Bytes = Be32(Data + 12), Step = J->Features & LOG_64BIT ? 8 : 4;
    if (Bytes > Fs->BlockBytes - J->TailBytes)
        return MtkExt4Corrupt;
    for (uint32_t At = 16; At + Step <= Bytes; At += Step) {
        REPLAY *Entry = Lookup(J->Table, J->Mask, Be32(Data + At + Step - 4));
        if (Entry->Order && Entry->Order <= Order && (Step == 4 || !Be32(Data + At))) {
            Entry->From = Entry->Block;
            Entry->Escaped = 0;
        }
    }
    return MtkExt4Ok;
}

enum { PassScan, PassTags, PassRevokes };

/* do_one_pass. PassScan finds the complete transactions: a descriptor or
 * revoke block with a wrong checksum is left from before the journal was
 * emptied if its commit block is older than the one before, else damaged. */
static MTK_EXT4_STATUS LogPass(MTK_EXT4 *Fs, JOURNAL *J, int Pass)
{
    uint8_t *Data = Fs->Slots[MtkExt4Data].Data;
    const uint32_t Bytes = Fs->BlockBytes, Sums = J->Features & LOG_SUMS;
    uint32_t Position = 0, Done = 0;
    uint64_t Committed = 0;
    bool Wrong = false;
    while (Pass == PassScan ? Position < J->Blocks : Done < J->Count) {
        uint32_t Block;
        MTK_EXT4_STATUS Status = LogBlock(Fs, J, Position++, &Block);
        if (!Status)
            Status = ReadRaw(Fs, Block, 1, Data);
        if (Status)
            return Status;
        const uint32_t Type = Be32(Data + 4);
        if (Be32(Data) != LOG_MAGIC || Be32(Data + 8) != J->Sequence + Done)
            break;
        if (Type == LOG_COMMIT) {
            if (Pass == PassScan && Sums) {
                /* The second form is a block of which only the header got
                 * written (jbd2_commit_block_csum_verify_partial). */
                const uint32_t Sum = Be32(Data + 16);
                const uint64_t Time = (uint64_t)Be32(Data + 48) << 32 | Be32(Data + 52);
                if (Wrong || (Crc32c(J->Seed, Data, Bytes, 16, Bytes) != Sum &&
                              Crc32c(J->Seed, Data, Bytes, 16, 64) != Sum)) {
                    if (Time >= Committed)
                        return MtkExt4Checksum;
                    break;
                }
                Committed = Time;
            }
            ++Done;
            continue;
        }
        if (Type != LOG_DESCRIPTOR && Type != LOG_REVOKE)
            break;
        if (Sums && Crc32c(J->Seed, Data, Bytes, Bytes - 4, Bytes) != Be32(Data + Bytes - 4)) {
            if (Pass != PassScan)
                return MtkExt4Checksum;
            Wrong = true;
        }
        if (Type == LOG_DESCRIPTOR)
            Status = Tags(Fs, J, Data, Pass == PassTags ? Done + 1 : 0, &Position);
        else if (Pass == PassRevokes)
            Status = Revokes(Fs, J, Data, Done + 1);
        if (Status)
            return Status;
    }
    if (Pass == PassScan)
        J->Count = Done;
    return Done == J->Count ? MtkExt4Ok : MtkExt4Corrupt;
}

/* jbd2_block_tag_csum_verify for the copies in use; counts them. */
static MTK_EXT4_STATUS CheckCopies(MTK_EXT4 *Fs, const JOURNAL *J)
{
    uint8_t *Data = Fs->Slots[MtkExt4Data].Data;
    for (uint32_t Index = 0; Index <= J->Mask; ++Index) {
        const REPLAY *Entry = &J->Table[Index];
        if (!Entry->Order || Entry->From == Entry->Block)
            continue;
        ++Fs->Replayed;
        if (!(J->Features & LOG_SUMS))
            continue;
        const uint32_t Number = J->Sequence + Entry->Order - 1;
        const uint8_t Sequence[] = {(uint8_t)(Number >> 24), (uint8_t)(Number >> 16), (uint8_t)(Number >> 8),
                                    (uint8_t)Number};
        const MTK_EXT4_STATUS Status = ReadRaw(Fs, Entry->From, 1, Data);
        if (Status)
            return Status;
        const uint32_t Sum = Crc32c(Crc32c(J->Seed, Sequence, 4, 4, 4), Data, Fs->BlockBytes, Fs->BlockBytes,
                                    Fs->BlockBytes);
        if ((J->Features & LOG_SUMS_V3 ? Sum : Sum & 0xffff) != Entry->Checksum)
            return MtkExt4Checksum;
    }
    return MtkExt4Ok;
}

/* jbd2_journal_recover into a table in the arena instead of onto the disk. */
static MTK_EXT4_STATUS ReplayJournal(MTK_EXT4 *Fs, uint32_t Inode)
{
    const uint8_t *Data = Fs->Slots[MtkExt4Data].Data;
    const uint32_t SlotBytes = MtkExt4Slots * MTK_EXT4_BLOCK_MAX;
    JOURNAL J = {0};
    uint32_t Block = 0, Run;
    MTK_EXT4_STATUS Status = MtkExt4Open(Fs, Inode, &J.File);
    if (!Status && MtkExt4IsFile(&J.File))
        Status = Map(Fs, &J.File, 0, &Block, &Run);
    if (!Status)
        Status = Block ? ReadRaw(Fs, Block, 1, Fs->Slots[MtkExt4Data].Data) : MtkExt4Corrupt;
    if (Status)
        return Status;
    /* journal_check_superblock */
    const uint32_t Type = Be32(Data + 4), End = Be32(Data + 0x10);
    J.First = Be32(Data + 0x14);
    J.Sequence = Be32(Data + 0x18);
    J.Start = Be32(Data + 0x1c);
    if (Be32(Data) != LOG_MAGIC || (Type != LOG_SUPER_V1 && Type != LOG_SUPER_V2) ||
        Be32(Data + 0x0c) != Fs->BlockBytes || End > J.File.Bytes / Fs->BlockBytes || !J.First || J.First >= End)
        return MtkExt4Corrupt;
    if (Type == LOG_SUPER_V2) {
        J.Features = Fs->JournalIncompat = Be32(Data + 0x28);
        if (J.Features & ~LOG_KNOWN || Be32(Data + 0x24) || Be32(Data + 0x2c) || (J.Features & LOG_SUMS) == LOG_SUMS ||
            (J.Features & LOG_SUMS && Data[0x50] != 4 /* crc32c */))
            return MtkExt4Unsupported;
        if (J.Features & LOG_SUMS && Crc32c(~0U, Data, 1024, 0xfc, 1024) != Be32(Data + 0xfc))
            return MtkExt4Checksum;
        J.Seed = Crc32c(~0U, Data + 0x30, 16, 16, 16);
    }
    if (!J.Start) /* emptied; the crash came before the recover flag was cleared */
        return MtkExt4Ok;
    if (J.Start < J.First || J.Start >= End)
        return MtkExt4Corrupt;
    J.Blocks = End - J.First;
    J.TailBytes = J.Features & LOG_SUMS ? 4 : 0;
    /* journal_tag_bytes */
    J.TagBytes = J.Features & LOG_SUMS_V3 ? 16U :
                 8U + (J.Features & LOG_SUMS_V2 ? 2U : 0) + (J.Features & LOG_64BIT ? 4U : 0);
    uint32_t Entries = 2;
    while (Entries / 2 < J.Blocks && Entries <= (Fs->ArenaBytes - SlotBytes) / sizeof(REPLAY))
        Entries *= 2;
    if (Entries > (Fs->ArenaBytes - SlotBytes) / sizeof(REPLAY))
        return MtkExt4Memory;
    J.Mask = Entries - 1;
    J.Table = (REPLAY *)((uint8_t *)Fs->Arena + SlotBytes);
    memset(J.Table, 0, Entries * sizeof(REPLAY));
    Status = LogPass(Fs, &J, PassScan);
    if (!Status)
        Status = LogPass(Fs, &J, PassTags);
    if (!Status)
        Status = LogPass(Fs, &J, PassRevokes);
    if (!Status)
        Status = CheckCopies(Fs, &J);
    if (Status)
        return Status;
    Fs->Replay = J.Table;
    Fs->ReplayMask = J.Mask;
    for (unsigned Slot = 0; Slot < MtkExt4Slots; ++Slot)
        Fs->Slots[Slot].Block = NO_BLOCK;
    return MtkExt4Ok;
}

/* ext4_load_super, ext4_block_group_meta_init, ext4_inode_info_init, ext4_check_geometry */
static MTK_EXT4_STATUS Geometry(MTK_EXT4 *Fs, const uint8_t *Super)
{
    if (Le16(Super + 0x38) != 0xef53)
        return MtkExt4Foreign;
    Fs->Incompat = Le32(Super + 0x60);
    Fs->RoCompat = Le32(Super + 0x64);
    const uint32_t LogBlock = Le32(Super + 0x18), PerGroup = Le32(Super + 0x20), Before = Fs->BlockBytes;
    if (Fs->Incompat & ~INCOMPAT_KNOWN || LogBlock > 2 || !Le32(Super + 0x4c) /* EXT4_GOOD_OLD_REV */)
        return MtkExt4Unsupported;
    Fs->Inodes = Le32(Super);
    Fs->Blocks = Le32(Super + 0x04);
    Fs->FirstBlock = Le32(Super + 0x14);
    Fs->BlockBytes = 1024U << LogBlock;
    Fs->InodesPerGroup = Le32(Super + 0x28);
    Fs->InodeBytes = Le16(Super + 0x58);
    Fs->GroupBytes = Fs->Incompat & INCOMPAT_64BIT ? Le16(Super + 0xfe) : 32;
    memcpy(Fs->Uuid, Super + 0x68, sizeof(Fs->Uuid));
    if ((Before && Before != Fs->BlockBytes) || !SizeIn(Fs->InodeBytes, 128, Fs->BlockBytes) ||
        !SizeIn(Fs->GroupBytes, Fs->Incompat & INCOMPAT_64BIT ? 64 : 32, 1024) ||
        Le32(Super + 0x150) /* s_blocks_count_hi */ || Fs->Blocks > Fs->Bytes / Fs->BlockBytes ||
        Fs->FirstBlock != (Fs->BlockBytes == 1024) || Fs->Blocks <= Fs->FirstBlock || !PerGroup ||
        PerGroup > Fs->BlockBytes * 8 || Fs->InodesPerGroup < Fs->BlockBytes / Fs->InodeBytes ||
        Fs->InodesPerGroup > Fs->BlockBytes * 8 ||
        ((Fs->Blocks - Fs->FirstBlock - 1) / PerGroup + 1ULL) * Fs->InodesPerGroup != Fs->Inodes)
        return MtkExt4Corrupt;
    return MtkExt4Ok;
}

MTK_EXT4_STATUS MtkExt4Mount(MTK_EXT4 *Fs)
{
    const uint8_t *Super = Fs->Arena;
    if (Fs->ArenaBytes < MtkExt4Slots * MTK_EXT4_BLOCK_MAX)
        return MtkExt4Memory;
    for (unsigned Slot = 0; Slot < MtkExt4Slots; ++Slot) {
        Fs->Slots[Slot].Data = (uint8_t *)Fs->Arena + Slot * MTK_EXT4_BLOCK_MAX;
        Fs->Slots[Slot].Block = NO_BLOCK;
    }
    Fs->Incompat = Fs->RoCompat = Fs->JournalIncompat = Fs->Replayed = Fs->BlockBytes = Fs->ReplayMask = 0;
    if (Fs->Bytes < SUPER_OFFSET + SUPER_BYTES)
        return MtkExt4Foreign;
    if (Fs->Read(Fs->Context, SUPER_OFFSET, Fs->Arena, SUPER_BYTES))
        return MtkExt4Io;
    MTK_EXT4_STATUS Status = Geometry(Fs, Super);
    if (Status || !(Fs->Incompat & INCOMPAT_RECOVER))
        return Status;
    Status = Le32(Super + 0x5c) & COMPAT_JOURNAL ? ReplayJournal(Fs, Le32(Super + 0xe0)) : MtkExt4Corrupt;
    if (!Status) /* the journal may hold a newer one */
        Status = Load(Fs, MtkExt4Data, SUPER_OFFSET / Fs->BlockBytes, &Super);
    return Status ? Status : Geometry(Fs, Super + SUPER_OFFSET % Fs->BlockBytes);
}
