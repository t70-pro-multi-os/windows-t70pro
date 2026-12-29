/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <initguid.h>
#include "MdmDisk.h"
#include "Ext4Read.h"
#include "MdImage.h"
#include <ntdddisk.h>

#define DISK_TAG 'dDkM'
#define BLOCK_BYTES 4096U /* a multiple of every sector size in use */
#define LAYOUT_BYTES 65536U
#define DRDI_LIMIT (4U * 1024U * 1024U)
#define DRDI_READ_BYTES (64U * 1024U)

typedef struct {
    HANDLE Disk;
    ULONGLONG Start, Bytes;
    PUCHAR Block;
    ULONGLONG Cached; /* image offset of Block, MAXULONGLONG = none */
    NTSTATUS ReadStatus;
    MDM_DISK_STOP Stopping;
    void *StopContext;
} PARTITION;

/* STATUS_SUCCESS ends the search. */
typedef NTSTATUS USE_PARTITION(PARTITION *P, void *Context);

/* MSDN "Reading, writing, and flushing": direct disk reads start and end on
 * sector boundaries. */
static NTSTATUS ReadBlocks(const PARTITION *P, ULONGLONG Offset, PVOID Buffer, ULONG Bytes)
{
    IO_STATUS_BLOCK Io = {0};
    LARGE_INTEGER At = {.QuadPart = (LONGLONG)(P->Start + Offset)};
    NTSTATUS Status = ZwReadFile(P->Disk, NULL, NULL, NULL, &Io, Buffer, Bytes, &At, NULL);
    return Status == STATUS_SUCCESS && Io.Information != Bytes ? STATUS_END_OF_FILE : Status;
}

static int ReadImage(void *Context, uint64_t Offset, void *Buffer, uint32_t Bytes)
{
    PARTITION *P = Context;
    if (Offset > P->Bytes || Bytes > P->Bytes - Offset)
        return -1;
    for (uint32_t Done = 0; Done < Bytes;) {
        if (P->Stopping(P->StopContext)) {
            P->ReadStatus = STATUS_CANCELLED;
            return -1;
        }
        const ULONGLONG Block = (Offset + Done) & ~(ULONGLONG)(BLOCK_BYTES - 1);
        const ULONG Skip = (ULONG)(Offset + Done - Block);
        const ULONG Part = min(BLOCK_BYTES - Skip, Bytes - Done);
        if (P->Cached != Block) {
            P->Cached = MAXULONGLONG;
            P->ReadStatus = ReadBlocks(P, Block, P->Block, BLOCK_BYTES);
            if (P->ReadStatus != STATUS_SUCCESS)
                return -1;
            P->Cached = Block;
        }
        RtlCopyMemory((PUCHAR)Buffer + Done, P->Block + Skip, Part);
        Done += Part;
    }
    return 0;
}

static NTSTATUS SearchDisk(PCWSTR Link, DRIVE_LAYOUT_INFORMATION_EX *Layout, PUCHAR Block,
                           PCWSTR Partition, USE_PARTITION *Use, void *Context, BOOLEAN *Found,
                           MDM_DISK_STOP Stopping, void *StopContext)
{
    if (Stopping(StopContext))
        return STATUS_CANCELLED;
    UNICODE_STRING Name;
    OBJECT_ATTRIBUTES Attributes;
    IO_STATUS_BLOCK Io;
    HANDLE Disk;
    RtlInitUnicodeString(&Name, Link);
    InitializeObjectAttributes(&Attributes, &Name, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    NTSTATUS Status = ZwCreateFile(&Disk, FILE_READ_DATA | SYNCHRONIZE, &Attributes, &Io, NULL, 0,
        FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0);
    if (!NT_SUCCESS(Status))
        return Status;
    Status = Stopping(StopContext) ? STATUS_CANCELLED :
             ZwDeviceIoControlFile(Disk, NULL, NULL, NULL, &Io, IOCTL_DISK_GET_DRIVE_LAYOUT_EX, NULL, 0,
                                   Layout, LAYOUT_BYTES);
    if (NT_SUCCESS(Status)) {
        const ULONG Count = Layout->PartitionStyle == PARTITION_STYLE_GPT ? Layout->PartitionCount : 0;
        Status = STATUS_NOT_FOUND;
        for (ULONG Index = 0; Index < Count && Status != STATUS_SUCCESS; ++Index) {
            const PARTITION_INFORMATION_EX *Entry = &Layout->PartitionEntry[Index];
            if (Entry->PartitionStyle != PARTITION_STYLE_GPT ||
                wcsncmp(Entry->Gpt.Name, Partition, RTL_NUMBER_OF(Entry->Gpt.Name)))
                continue;
            PARTITION P = {Disk, (ULONGLONG)Entry->StartingOffset.QuadPart,
                           (ULONGLONG)Entry->PartitionLength.QuadPart, Block, MAXULONGLONG, STATUS_SUCCESS,
                           Stopping, StopContext};
            *Found = TRUE;
            Status = Stopping(StopContext) ? STATUS_CANCELLED : Use(&P, Context);
            if (Status == STATUS_CANCELLED)
                break;
        }
    }
    ZwClose(Disk);
    return Status;
}

/* Only disks that report the named partition can decide its read status. */
static NTSTATUS WithPartition(PCWSTR Partition, USE_PARTITION *Use, void *Context,
                              MDM_DISK_STOP Stopping, void *StopContext)
{
    if (Stopping(StopContext))
        return STATUS_CANCELLED;
    PWSTR Links = NULL;
    NTSTATUS Status = IoGetDeviceInterfaces(&GUID_DEVINTERFACE_DISK, NULL, 0, &Links);
    if (!NT_SUCCESS(Status))
        return Status;
    PUCHAR Buffer = ExAllocatePool2(POOL_FLAG_NON_PAGED, LAYOUT_BYTES + BLOCK_BYTES, DISK_TAG);
    Status = Buffer ? STATUS_NO_SUCH_DEVICE : STATUS_INSUFFICIENT_RESOURCES;
    BOOLEAN Matched = FALSE;
    for (PCWSTR Link = Links; Buffer && *Link && Status != STATUS_SUCCESS; Link += wcslen(Link) + 1) {
        BOOLEAN Found = FALSE;
        const NTSTATUS Result = SearchDisk(Link, (DRIVE_LAYOUT_INFORMATION_EX *)(Buffer + BLOCK_BYTES), Buffer,
                                           Partition, Use, Context, &Found, Stopping, StopContext);
        if (Result == STATUS_CANCELLED) {
            Status = Result;
            break;
        }
        if (Found && (!Matched || Result == STATUS_SUCCESS || MdmDiskNotReady(Result)))
            Status = Result;
        Matched |= Found;
    }
    if (Buffer)
        ExFreePool(Buffer);
    ExFreePool(Links);
    return Status;
}

typedef struct {
    const uint8_t *Check;
    uint32_t CheckBytes;
    uint8_t *Image;
    uint32_t Bytes;
} DRDI;

static NTSTATUS ReadDrdi(PARTITION *P, DRDI *Drdi)
{
    const MTK_MD_IMAGE View = {P, ReadImage, P->Bytes};
    uint64_t Offset;
    uint32_t Size;
    if (!MtkMdImageMatches(&View, Drdi->Check, Drdi->CheckBytes))
        return P->ReadStatus == STATUS_SUCCESS ? STATUS_REVISION_MISMATCH : P->ReadStatus;
    if (!MtkMdImageFind(&View, "md1drdi", &Offset, &Size) || !Size || Size > DRDI_LIMIT)
        return P->ReadStatus == STATUS_SUCCESS ? STATUS_INVALID_IMAGE_FORMAT : P->ReadStatus;
    /* Header walks benefit from the single-block cache. The payload is
     * contiguous, so read whole aligned runs directly into its allocation. */
    const ULONG Skip = (ULONG)(Offset % BLOCK_BYTES);
    const ULONGLONG First = Offset - Skip;
    const ULONG Span = (Skip + Size + BLOCK_BYTES - 1U) & ~(BLOCK_BYTES - 1U);
    if (Span > P->Bytes - First)
        return STATUS_END_OF_FILE;
    PUCHAR Data = ExAllocatePool2(POOL_FLAG_PAGED, Span, DISK_TAG);
    if (!Data)
        return STATUS_INSUFFICIENT_RESOURCES;
    ULONG Limit = DRDI_READ_BYTES;
    for (ULONG Done = 0; Done < Span;) {
        const ULONG Chunk = min(Span - Done, Limit);
        const NTSTATUS Status = P->Stopping(P->StopContext) ? STATUS_CANCELLED :
            ReadBlocks(P, First + Done, Data + Done, Chunk);
        if (Chunk > BLOCK_BYTES && (Status == STATUS_INVALID_PARAMETER ||
            Status == STATUS_INVALID_BUFFER_SIZE || Status == STATUS_NOT_SUPPORTED)) {
            Limit = BLOCK_BYTES;
            continue;
        }
        if (Status != STATUS_SUCCESS) {
            ExFreePool(Data);
            return Status;
        }
        Done += Chunk;
    }
    if (Skip)
        RtlMoveMemory(Data, Data + Skip, Size);
    RtlZeroMemory(Data + Size, Span - Size);
    Drdi->Image = Data;
    Drdi->Bytes = Size;
    return STATUS_SUCCESS;
}

static NTSTATUS LoadDrdi(PARTITION *P, void *Context)
{
    return ReadDrdi(P, Context);
}

NTSTATUS MdmDiskLoadDrdi(const uint8_t *Check, uint32_t CheckBytes, MDM_DISK_STOP Stopping,
                         void *Context, uint8_t **Image, uint32_t *Bytes)
{
    DRDI Drdi = {Check, CheckBytes, NULL, 0};
    NTSTATUS Status = WithPartition(L"md1img_a", LoadDrdi, &Drdi, Stopping, Context);
    if (Status != STATUS_SUCCESS && Status != STATUS_CANCELLED) {
        const NTSTATUS Other = WithPartition(L"md1img_b", LoadDrdi, &Drdi, Stopping, Context);
        /* Keep an actual read failure over an absent alternate slot. */
        if (Other == STATUS_SUCCESS || Other == STATUS_CANCELLED || Status == STATUS_NO_SUCH_DEVICE ||
            (Other != STATUS_NO_SUCH_DEVICE && MdmDiskNotReady(Other)))
            Status = Other;
    }
    *Image = Drdi.Image;
    *Bytes = Drdi.Bytes;
    return Status;
}

typedef struct {
    MDM_FS_STORE *Store;
    MTK_EXT4 *Fs;
    PARTITION *P;
    MDM_DISK_STOP Stopping;
    void *Context;
    const char *Folder;
    PCWSTR Drive;
    uint32_t *Files;
    MTK_EXT4_STATUS Status;
} IMPORT;

static int ReadExt4(void *Context, uint64_t Offset, void *Buffer, uint32_t Bytes)
{
    return ReadImage(((IMPORT *)Context)->P, Offset, Buffer, Bytes);
}

static int StopImport(void *Context)
{
    IMPORT *I = Context;
    return I->Stopping(I->Context);
}

static NTSTATUS ImportDrive(PARTITION *P, void *Context)
{
    IMPORT *I = Context;
    I->P = P;
    I->Fs->Context = I;
    I->Fs->Read = ReadExt4;
    I->Fs->Stopping = StopImport;
    I->Status = MtkExt4Open(I->Fs);
    /* Files that a modem without this NVRAM, or a copy that was cut off, left. */
    if (I->Status == MtkExt4Ok && MdmFsClear(&I->Store->Server, I->Drive))
        I->Status = MtkExt4WriteFailed;
    if (I->Status == MtkExt4Ok)
        I->Status = MtkExt4Copy(I->Fs, I->Folder, I->Store->Server.Io, I->Store, I->Drive, I->Files);
    if (I->Status == MtkExt4NotFound)
        I->Status = MtkExt4Ok; /* stock creates a missing folder (FS_Init, init.cccimdinit.rc) */
    return MdmDiskNotReady(P->ReadStatus) ? P->ReadStatus : STATUS_SUCCESS;
}

/* The marker is written after the last file, and never removed: from then on
 * the modem's own changes are kept. */
static BOOLEAN Marker(MDM_FS_STORE *Store, PCWSTR Drive, BOOLEAN Create)
{
    WCHAR Name[] = L"Imported-?";
    void *File;
    Name[RTL_NUMBER_OF(Name) - 2] = Drive[3];
    if (Store->Server.Io->Open(Store, Name, Create ? MTK_FS_OPEN_CREATE : MTK_FS_OPEN_READ_ONLY, &File))
        return FALSE;
    Store->Server.Io->Close(Store, File);
    return TRUE;
}

uint32_t MdmDiskImportNvram(MDM_FS_STORE *Store, MDM_DISK_STOP Stopping, void *Context, uint32_t *Files)
{
    /* FsProtocol.h: the mount points behind the modem's drives. */
    static const struct {
        PCWSTR Drive, Partition;
        const char *Folder;
    } Drives[] = {{L"MD-Z", L"nvdata", "md"}, {L"MD-V", L"nvdata", "md_cmn"}, {L"MD-X", L"protect1", "md"},
                  {L"MD-Y", L"protect2", "md"}, {L"MD-S", L"nvcfg", NULL}};
    IMPORT I = {.Store = Store, .Stopping = Stopping, .Context = Context, .Files = Files};
    uint32_t Result = 0;
    for (unsigned Index = 0; Index < RTL_NUMBER_OF(Drives); ++Index) {
        if (Stopping(Context)) {
            Result |= 0xfU << (Index * 4U);
            continue;
        }
        if (Marker(Store, Drives[Index].Drive, FALSE))
            continue;
        if (!I.Fs)
            I.Fs = ExAllocatePool2(POOL_FLAG_PAGED, sizeof(*I.Fs), DISK_TAG);
        I.Drive = Drives[Index].Drive;
        I.Folder = Drives[Index].Folder;
        uint32_t Code = 0xf;
        if (I.Fs &&
            WithPartition(Drives[Index].Partition, ImportDrive, &I, Stopping, Context) == STATUS_SUCCESS &&
            !Stopping(Context))
            Code = I.Status || Marker(Store, I.Drive, TRUE) ? (uint32_t)I.Status : MtkExt4WriteFailed;
        Result |= Code << (Index * 4U);
    }
    if (I.Fs)
        ExFreePool(I.Fs);
    return Result;
}
