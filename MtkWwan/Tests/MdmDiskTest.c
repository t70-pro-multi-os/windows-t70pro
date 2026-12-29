/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Synthetic md1img read through the production partition reader. */
#include "../MdmDisk.h"

#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)
#define SECTOR 4096U
#define PAYLOAD (128U * 1024U)
static DECLSPEC_ALIGN(SECTOR) UCHAR Image[PAYLOAD + 2 * SECTOR];
static DECLSPEC_ALIGN(SECTOR) UCHAR TestPool[sizeof(Image)];
static DECLSPEC_ALIGN(SECTOR) UCHAR Header[SECTOR];
static unsigned BulkReads, SingleReads, Frees;
static BOOLEAN SmallOnly, ShortRead, Cancel;
static const UCHAR Check[] = {0x81, 0x53, 0x7a, 0x22};

static NTSTATUS ReadDisk(PIO_STATUS_BLOCK Io, PUCHAR Out, ULONG Bytes, PLARGE_INTEGER At)
{
    if (At->QuadPart < 0 || At->QuadPart % SECTOR || Bytes % SECTOR ||
        (ULONG_PTR)Out % SECTOR || (ULONGLONG)At->QuadPart + Bytes > sizeof(Image))
        return STATUS_IO_DEVICE_ERROR;
    if (Bytes > SECTOR) {
        ++BulkReads;
        if (SmallOnly) return STATUS_INVALID_BUFFER_SIZE;
    } else {
        ++SingleReads;
    }
    RtlCopyMemory(Out, Image + At->QuadPart, Bytes);
    Io->Information = ShortRead && Bytes > SECTOR ? Bytes - 1 : Bytes;
    return STATUS_SUCCESS;
}

static int Stopping(void *Context)
{
    (void)Context;
    return Cancel && BulkReads != 0;
}

/* The model supplies the partition directly and never enumerates disks. */
#define IoGetDeviceInterfaces(Class,Pdo,Flags,Links) STATUS_NOT_SUPPORTED
#define ZwReadFile(Disk,Event,Routine,Ctx,Io,Out,Bytes,At,Key) ReadDisk(Io,Out,Bytes,At)
#define ExAllocatePool2(Flags,Bytes,Tag) ((Bytes) <= sizeof(TestPool) ? (void *)TestPool : NULL)
#undef ExFreePool
#define ExFreePool(Ptr) ((void)(Ptr), ++Frees)
#include "../MdmDisk.c"

static NTSTATUS Load(DRDI *Result)
{
    PARTITION P = {.Bytes = sizeof(Image), .Block = Header, .Cached = MAXULONGLONG, .Stopping = Stopping};
    *Result = (DRDI){Check, sizeof(Check), NULL, 0};
    BulkReads = SingleReads = Frees = 0;
    return ReadDrdi(&P, Result);
}

int TestMain(void)
{
    const ULONG Magic = 0x58881688U, RomSize = 768, ImageSize = PAYLOAD;
    const ULONG Part = 512 + RomSize, Offset = Part + 512;
    RtlCopyMemory(Image, &Magic, 4);
    RtlCopyMemory(Image + 4, &RomSize, 4);
    RtlCopyMemory(Image + 8, "md1rom", 7);
    RtlCopyMemory(Image + Part - sizeof(Check), Check, sizeof(Check));
    RtlCopyMemory(Image + Part, &Magic, 4);
    RtlCopyMemory(Image + Part + 4, &ImageSize, 4);
    RtlCopyMemory(Image + Part + 8, "md1drdi", 8);
    for (ULONG I = 0; I < PAYLOAD; ++I) Image[Offset + I] = (UCHAR)(I * 7U + I / SECTOR);
    DRDI Result;
    CHECK(Load(&Result) == STATUS_SUCCESS && Result.Bytes == PAYLOAD && Result.Image == TestPool);
    CHECK(BulkReads == 2 && SingleReads == 2 && !Frees);
    CHECK(RtlEqualMemory(TestPool, Image + Offset, PAYLOAD));
    SmallOnly = TRUE;
    CHECK(Load(&Result) == STATUS_SUCCESS && BulkReads == 1 && SingleReads == 34);
    CHECK(RtlEqualMemory(TestPool, Image + Offset, PAYLOAD));
    SmallOnly = FALSE;
    ShortRead = TRUE;
    CHECK(Load(&Result) == STATUS_END_OF_FILE && Frees == 1 && !Result.Image && !Result.Bytes);
    ShortRead = FALSE;
    Cancel = TRUE;
    CHECK(Load(&Result) == STATUS_CANCELLED && Frees == 1 && !Result.Image && BulkReads == 1);
    return 0;
}
