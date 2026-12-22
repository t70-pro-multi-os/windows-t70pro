/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Ext4Test IMAGE FOLDER TARGET copies a folder out of an image; the exit code
 * is the MTK_EXT4_STATUS. Built with -DFUZZ it is a libFuzzer target that
 * damages the metadata of the image named by EXT4_IMAGE. */
#include "../MtkExt4.c"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(Condition) do { if (!(Condition)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #Condition); \
                                                  abort(); } } while (0)
#define DEPTH 24

static uint8_t *Image;
static size_t ImageBytes;
static MTK_EXT4 Fs;

/* A request outside the partition is a missing check, whatever the image holds. */
static int ReadImage(void *Context, uint64_t Offset, void *Buffer, uint32_t Bytes)
{
    (void)Context;
    CHECK(Offset <= ImageBytes && Bytes <= ImageBytes - Offset);
    memcpy(Buffer, Image + Offset, Bytes);
    return 0;
}

static void LoadImage(const char *Path)
{
    struct stat Info;
    const int File = open(Path, O_RDONLY);
    CHECK(File >= 0 && !fstat(File, &Info));
    ImageBytes = (size_t)Info.st_size;
    Image = mmap(NULL, ImageBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE, File, 0);
    CHECK(Image != MAP_FAILED);
    close(File);
    Fs = (MTK_EXT4){.Read = ReadImage, .Bytes = ImageBytes, .ArenaBytes = MTK_EXT4_ARENA_BYTES};
    Fs.Arena = malloc(Fs.ArenaBytes);
}

#ifdef FUZZ
static uint32_t Meta[65536], Metas, BlockBytes, Seed;
static uint64_t Budget;

static int Watch(void *Context, uint64_t Offset, void *Buffer, uint32_t Bytes)
{
    const bool Mounting = Context != NULL;
    const uint8_t *At = Buffer;
    if (Mounting || (At >= Fs.Slots[0].Data && At < Fs.Slots[MtkExt4Data].Data)) {
        CHECK(Metas < sizeof(Meta) / sizeof(Meta[0]));
        Meta[Metas++] = (uint32_t)(Offset / 1024);
    }
    return ReadImage(NULL, Offset, Buffer, Bytes);
}

static MTK_EXT4_STATUS Walk(const MTK_EXT4_FILE *Folder, unsigned Depth)
{
    static uint8_t Buffer[9000];
    MTK_EXT4_ENTRY Entry;
    MTK_EXT4_FILE File;
    uint64_t Position = 0;
    MTK_EXT4_STATUS Status;
    while (!(Status = MtkExt4Next(&Fs, Folder, &Position, &Entry))) {
        CHECK(Entry.Length && Entry.Length == strlen((char *)Entry.Name));
        if (!Budget--)
            return MtkExt4Ok;
        if (MtkExt4Open(&Fs, Entry.Inode, &File))
            continue;
        if (MtkExt4IsFolder(&File) && Depth < 4)
            (void)Walk(&File, Depth + 1);
        /* The start, the end and one place between, over several blocks. */
        for (uint64_t Third = 0; MtkExt4IsFile(&File) && Third < 3; ++Third) {
            const uint64_t At = File.Bytes / 2 * Third;
            const uint32_t Part = File.Bytes - At < sizeof(Buffer) ? (uint32_t)(File.Bytes - At) : sizeof(Buffer);
            (void)MtkExt4Read(&Fs, &File, At, Buffer, Part);
        }
    }
    return Status;
}

static void Round(void)
{
    MTK_EXT4_FILE Root;
    Budget = 300;
    if (!MtkExt4Mount(&Fs) && !MtkExt4Find(&Fs, "", &Root))
        (void)Walk(&Root, 0);
}

/* Give damaged group descriptors and journal blocks a valid checksum, or
 * nothing behind the checks is ever reached. */
static void Repair(uint8_t *Block)
{
    if (Block == Image + (BlockBytes == 1024 ? 2048 : 4096)) {
        MTK_EXT4 Shape = {.GroupBytes = Le32(Image + 1024 + 0x60) & INCOMPAT_64BIT ? 64 : 32};
        memcpy(Shape.Uuid, Image + 1024 + 0x68, 16);
        for (uint32_t Group = 0; Group < 16; ++Group) {
            uint8_t *Data = Block + Group * Shape.GroupBytes;
            const uint32_t Sum = GroupSum(&Shape, Group, Data);
            Data[0x1e] = (uint8_t)Sum;
            Data[0x1f] = (uint8_t)(Sum >> 8);
        }
    }
    if (!Seed || Be32(Block) != LOG_MAGIC)
        return;
    const uint32_t Type = Be32(Block + 4), Super = Type == LOG_SUPER_V2;
    const uint32_t Field = Super ? 0xfc : Type == LOG_COMMIT ? 16 : BlockBytes - 4;
    const uint32_t End = Super ? 1024 : BlockBytes;
    const uint32_t Sum = Crc32c(Super ? ~0U : Seed, Block, End, Field, End);
    for (int Byte = 0; Byte < 4; ++Byte)
        Block[Field + Byte] = (uint8_t)(Sum >> (24 - 8 * Byte));
}

/* Seven bytes a patch: which 1 KiB of metadata, where in it, how, the value. */
int LLVMFuzzerTestOneInput(const uint8_t *Input, size_t Size)
{
    static uint8_t Saved[16][4096];
    uint8_t *Blocks[16];
    size_t Patches = 0;
    if (!Image) {
        LoadImage(getenv("EXT4_IMAGE"));
        Fs.Read = Watch;
        Fs.Context = &Fs;
        CHECK(!MtkExt4Mount(&Fs));
        BlockBytes = Fs.BlockBytes;
        for (size_t At = 0; Fs.JournalIncompat & LOG_SUMS && At < ImageBytes; At += 1024)
            if (Be32(Image + At) == LOG_MAGIC && Be32(Image + At + 4) == LOG_SUPER_V2)
                Seed = Crc32c(~0U, Image + At + 0x30, 16, 16, 16);
        Fs.Context = NULL;
        Round();
        CHECK(Metas > 4);
        Fs.Read = ReadImage;
    }
    for (; Size >= 7 && Patches < 16; Input += 7, Size -= 7, ++Patches) {
        const uint32_t Bytes = BlockBytes;
        uint8_t *Block = Image + Meta[Le16(Input) % Metas] * 1024ULL / Bytes * Bytes;
        const uint32_t Place = Le16(Input + 2) % (Bytes - 4), Value = Input[5] | (uint32_t)Input[6] << 8;
        memcpy(Saved[Patches], Blocks[Patches] = Block, Bytes);
        switch (Input[4] & 7) {
        case 0: Block[Place] = (uint8_t)Value; break;
        case 1: Block[Place & ~1U] = (uint8_t)Value; Block[Place | 1U] = (uint8_t)(Value >> 8); break;
        case 2: memset(Block + (Place & ~3U), Value & 1 ? 0xff : 0, 4); break;
        case 3: Block[Place & ~3U] = (uint8_t)Value; memset(Block + (Place | 1U), 0, 3); break;
        case 4: memset(Block + (Place & ~3U), 0, 2); Block[Place | 3U] = (uint8_t)Value; break;
        case 5: memcpy(Block, Image + Meta[Value % Metas] * 1024ULL / Bytes * Bytes, Bytes); break;
        case 6: Block[Place] ^= (uint8_t)(1U << (Value & 7)); break;
        default: memmove(Block + Place, Block + Value % Bytes, Bytes - (Place > Value % Bytes ? Place : Value % Bytes));
        }
        if (!(Input[4] & 0x80))
            Repair(Block);
    }
    Round();
    while (Patches--)
        memcpy(Blocks[Patches], Saved[Patches], BlockBytes);
    return 0;
}
#else
static uint32_t Files, Folders, Others;

static MTK_EXT4_STATUS Copy(const MTK_EXT4_FILE *Folder, int Target, unsigned Depth)
{
    MTK_EXT4_ENTRY Entry;
    MTK_EXT4_FILE File;
    uint64_t Position = 0;
    MTK_EXT4_STATUS Status;
    CHECK(Depth < DEPTH);
    while (!(Status = MtkExt4Next(&Fs, Folder, &Position, &Entry))) {
        const char *Name = (const char *)Entry.Name;
        if ((Status = MtkExt4Open(&Fs, Entry.Inode, &File)))
            return Status;
        int To = -1;
        if (MtkExt4IsFolder(&File)) {
            CHECK(!mkdirat(Target, Name, 0700) && (To = openat(Target, Name, O_RDONLY | O_DIRECTORY)) >= 0);
            if ((Status = Copy(&File, To, Depth + 1)))
                return Status;
            ++Folders;
        } else if (MtkExt4IsFile(&File)) {
            /* In one call and in pieces that no block boundary fits. */
            uint8_t *Whole = malloc(File.Bytes + 1), *Pieces = malloc(File.Bytes + 1);
            if ((Status = MtkExt4Read(&Fs, &File, 0, Whole, (uint32_t)File.Bytes))) {
                free(Whole);
                free(Pieces);
                return Status;
            }
            for (uint32_t At = 0, Part; At < File.Bytes; At += Part) {
                Part = File.Bytes - At < 9001 ? (uint32_t)File.Bytes - At : 9001;
                CHECK(!MtkExt4Read(&Fs, &File, At, Pieces + At, Part));
            }
            CHECK(!memcmp(Whole, Pieces, File.Bytes));
            CHECK(MtkExt4Read(&Fs, &File, File.Bytes, Pieces, 1) && MtkExt4Read(&Fs, &File, UINT64_MAX, Pieces, 1));
            CHECK((To = openat(Target, Name, O_CREAT | O_EXCL | O_WRONLY, 0600)) >= 0);
            CHECK(write(To, Whole, File.Bytes) == (ssize_t)File.Bytes);
            free(Whole);
            free(Pieces);
            ++Files;
        } else {
            ++Others;
            continue;
        }
        const struct timespec Times[] = {{File.Accessed, 0}, {File.Modified, 0}};
        CHECK(!fchmod(To, File.Mode & 07777) && !futimens(To, Times));
        close(To);
    }
    return Status == MtkExt4End ? MtkExt4Ok : Status;
}

/* The last block that a block map reaches, and the one after it. */
static void CheckReach(void)
{
    const MTK_EXT4_FILE Empty = {.Mode = 0x8000};
    const uint32_t Per = Fs.BlockBytes / 4, Reach = 12 + Per + Per * Per + Per * Per * Per;
    uint32_t Block, Run;
    CHECK(!Map(&Fs, &Empty, Reach - 1, &Block, &Run) && !Block && Run == 1);
    CHECK(Map(&Fs, &Empty, Reach, &Block, &Run) == MtkExt4Corrupt);
}

int main(int Count, char **Arguments)
{
    MTK_EXT4_FILE Folder;
    CHECK(Count == 4);
    LoadImage(Arguments[1]);
    MTK_EXT4_STATUS Status = MtkExt4Mount(&Fs);
    if (!Status) {
        CheckReach();
        Status = MtkExt4Find(&Fs, Arguments[2], &Folder);
    }
    const int Target = open(Arguments[3], O_RDONLY | O_DIRECTORY);
    CHECK(Target >= 0);
    if (!Status)
        Status = MtkExt4IsFolder(&Folder) ? Copy(&Folder, Target, 0) : MtkExt4NotFound;
    printf("%#x %#x %#x %u %u %u %u\n", Fs.Incompat, Fs.RoCompat, Fs.JournalIncompat, Fs.Replayed, Files, Folders,
           Others);
    free(Fs.Arena);
    return Status;
}
#endif
