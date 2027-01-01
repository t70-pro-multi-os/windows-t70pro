/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <ntifs.h>
#include <initguid.h>
#include <ntdddisk.h>
#include "MtkExt4.h"
#include "MtkNvData.h"

#define NV_TAG 'vNkM'
#define NV_MARK 0x4b4f564eUL /* "NVOK" */
#define COPY_BYTES 65536U
#define DEPTH 24U            /* folders below each other */
#define LAYOUT_BYTES 32768U  /* 226 partitions; the stock disk has 61 */
#define LAYOUT_LIMIT 1048576U
#define SECOND 10000000LL    /* in 100 ns */

typedef struct {
    MTK_EXT4_FILE Folder;
    uint64_t Position;
    HANDLE Handle;
} LEVEL;

/* Page-aligned as a pool block of more than a page, so that whole blocks are
 * read straight into the arena and the copy buffer. */
typedef struct {
    UCHAR Arena[MTK_EXT4_ARENA_BYTES];
    UCHAR Data[COPY_BYTES];
    MTK_NV_DISK Disk;
    MTK_NV_RECORD *Record;
    MTK_EXT4 Fs;
    MTK_EXT4_ENTRY Entry;
    MTK_EXT4_FILE File;
    LEVEL Level[DEPTH];
    union {
        FILE_DIRECTORY_INFORMATION Info;
        UCHAR Bytes[sizeof(FILE_DIRECTORY_INFORMATION) + 256 * sizeof(WCHAR)];
    } Found;
    WCHAR Name[256];
} WORK;
C_ASSERT(FIELD_OFFSET(WORK, Data) % PAGE_SIZE == 0 && MTK_EXT4_BLOCK_MAX % PAGE_SIZE == 0);

static const PCWSTR Needed[] = {L"nvdata", L"protect1", L"protect2", L"nvcfg"};

#define DRIVE(Letter, Partition, Folder) \
    {Partition, Folder, L"MD-" Letter, L"MD-" Letter L".new", L"MD-" Letter L".imported"}
static const struct {
    PCWSTR Partition;
    PCSTR Folder;
    PCWSTR Name, Temporary, Mark;
} Drives[] = {
    DRIVE(L"Z", L"nvdata", "md"), DRIVE(L"V", L"nvdata", "md_cmn"), DRIVE(L"X", L"protect1", "md"),
    DRIVE(L"Y", L"protect2", "md"), DRIVE(L"S", L"nvcfg", ""),
};
C_ASSERT(RTL_NUMBER_OF(Drives) == MTK_NV_DRIVES);

static NTSTATUS DiskChanged(PVOID Notification, PVOID Context)
{
    UNREFERENCED_PARAMETER(Notification);
    KeSetEvent(Context, IO_NO_INCREMENT, FALSE);
    return STATUS_SUCCESS;
}

/* MSDN IOCTL_DISK_GET_DRIVE_LAYOUT_EX: double the buffer until it is taken. */
static NTSTATUS ReadLayout(HANDLE File, PVOID *Layout)
{
    NTSTATUS Status = STATUS_BUFFER_TOO_SMALL;
    for (ULONG Bytes = LAYOUT_BYTES; Bytes <= LAYOUT_LIMIT &&
         (Status == STATUS_BUFFER_TOO_SMALL || Status == STATUS_INFO_LENGTH_MISMATCH); Bytes *= 2) {
        IO_STATUS_BLOCK Io;
        DRIVE_LAYOUT_INFORMATION_EX *Data = ExAllocatePool2(POOL_FLAG_PAGED, Bytes, NV_TAG);
        if (!Data)
            return STATUS_INSUFFICIENT_RESOURCES;
        Status = ZwDeviceIoControlFile(File, NULL, NULL, NULL, &Io, IOCTL_DISK_GET_DRIVE_LAYOUT_EX, NULL, 0,
                                       Data, Bytes);
        const ULONG Head = FIELD_OFFSET(DRIVE_LAYOUT_INFORMATION_EX, PartitionEntry);
        if (NT_SUCCESS(Status) && (Io.Information < Head ||
                                   Data->PartitionCount > (Io.Information - Head) / sizeof(Data->PartitionEntry[0])))
            Status = STATUS_DEVICE_DATA_ERROR;
        if (NT_SUCCESS(Status))
            *Layout = Data;
        else
            ExFreePool(Data);
    }
    return Status;
}

static const PARTITION_INFORMATION_EX *FindPartition(const DRIVE_LAYOUT_INFORMATION_EX *Layout, PCWSTR Name)
{
    if (Layout->PartitionStyle == PARTITION_STYLE_GPT)
        for (ULONG Index = 0; Index < Layout->PartitionCount; ++Index)
            if (!wcsncmp(Layout->PartitionEntry[Index].Gpt.Name, Name,
                         RTL_NUMBER_OF(Layout->PartitionEntry[Index].Gpt.Name)))
                return &Layout->PartitionEntry[Index];
    return NULL;
}

static void CloseFile(MTK_NV_DISK *Disk)
{
    if (Disk->Layout)
        ExFreePool(Disk->Layout);
    if (Disk->File)
        ZwClose(Disk->File);
    Disk->Layout = Disk->File = NULL;
}

static NTSTATUS TryDisk(MTK_NV_DISK *Disk, PCWSTR Link)
{
    UNICODE_STRING Name;
    OBJECT_ATTRIBUTES Attributes;
    IO_STATUS_BLOCK Io;
    RtlInitUnicodeString(&Name, Link);
    InitializeObjectAttributes(&Attributes, &Name, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    NTSTATUS Status = ZwOpenFile(&Disk->File, FILE_READ_DATA | SYNCHRONIZE, &Attributes, &Io,
        FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE);
    if (!NT_SUCCESS(Status)) {
        Disk->File = NULL;
        return Status;
    }
    Status = ReadLayout(Disk->File, &Disk->Layout);
    for (ULONG Index = 0; NT_SUCCESS(Status) && Index < RTL_NUMBER_OF(Needed); ++Index)
        if (!FindPartition(Disk->Layout, Needed[Index]))
            Status = STATUS_NO_SUCH_DEVICE;
    if (!NT_SUCCESS(Status))
        CloseFile(Disk);
    return Status;
}

/* Disk->Status keeps the reason of a disk that could not be looked at. */
static NTSTATUS SearchDisks(MTK_NV_DISK *Disk)
{
    PZZWSTR Links;
    NTSTATUS Status = IoGetDeviceInterfaces(&GUID_DEVINTERFACE_DISK, NULL, 0, &Links);
    if (!NT_SUCCESS(Status))
        return Status;
    Status = Disk->Status = STATUS_NO_SUCH_DEVICE;
    Disk->Disks = 0;
    for (PCWSTR Link = Links; *Link && !NT_SUCCESS(Status); Link += wcslen(Link) + 1) {
        ++Disk->Disks;
        Status = TryDisk(Disk, Link);
        if (Status != STATUS_NO_SUCH_DEVICE)
            Disk->Status = Status;
    }
    ExFreePool(Links);
    return NT_SUCCESS(Status) ? Status : STATUS_NO_SUCH_DEVICE;
}

NTSTATUS MtkNvOpenDisk(MTK_NV_DISK *Disk, PDRIVER_OBJECT Driver, PKEVENT Cancel, ULONG Seconds)
{
    const LONGLONG End = (LONGLONG)KeQueryInterruptTime() + Seconds * SECOND;
    PVOID Notification = NULL;
    KEVENT Changed;
    NTSTATUS Status;
    RtlZeroMemory(Disk, sizeof(*Disk));
    Disk->Cancel = Cancel;
    Disk->Page = ExAllocatePool2(POOL_FLAG_PAGED, PAGE_SIZE, NV_TAG);
    if (!Disk->Page)
        return STATUS_INSUFFICIENT_RESOURCES;
    KeInitializeEvent(&Changed, SynchronizationEvent, FALSE);
    while ((Status = SearchDisks(Disk)) == STATUS_NO_SUCH_DEVICE && Seconds) {
        /* Reports the present disks too, so none is missed after the search. */
        if (!Notification)
            Status = IoRegisterPlugPlayNotification(EventCategoryDeviceInterfaceChange,
                PNPNOTIFY_DEVICE_INTERFACE_INCLUDE_EXISTING_INTERFACES, (PVOID)&GUID_DEVINTERFACE_DISK, Driver,
                DiskChanged, &Changed, &Notification);
        if (!Notification)
            break;
        PVOID Events[] = {Cancel, &Changed};
        const LONGLONG Left = End - (LONGLONG)KeQueryInterruptTime();
        LARGE_INTEGER Timeout = {.QuadPart = Left > 0 ? -Left : 0};
        Status = KeWaitForMultipleObjects(RTL_NUMBER_OF(Events), Events, WaitAny, Executive, KernelMode, FALSE,
                                          &Timeout, NULL);
        if (Status != STATUS_WAIT_1) {
            Status = Status == STATUS_WAIT_0 ? STATUS_CANCELLED : Disk->Status;
            break;
        }
    }
    if (Notification) /* after it no callback uses the event any more */
        IoUnregisterPlugPlayNotificationEx(Notification);
    if (Status == STATUS_NO_SUCH_DEVICE)
        Status = Disk->Status;
    if (!NT_SUCCESS(Status))
        MtkNvCloseDisk(Disk);
    return Status;
}

void MtkNvCloseDisk(MTK_NV_DISK *Disk)
{
    CloseFile(Disk);
    if (Disk->Page)
        ExFreePool(Disk->Page);
    Disk->Page = NULL;
}

NTSTATUS MtkNvSelect(MTK_NV_DISK *Disk, PCWSTR Partition)
{
    const PARTITION_INFORMATION_EX *Entry = FindPartition(Disk->Layout, Partition);
    if (!Entry)
        return STATUS_NOT_FOUND;
    Disk->Start = (ULONGLONG)Entry->StartingOffset.QuadPart;
    Disk->Bytes = (ULONGLONG)Entry->PartitionLength.QuadPart;
    return STATUS_SUCCESS;
}

static BOOLEAN Cancelled(const MTK_NV_DISK *Disk)
{
    return Disk->Cancel && KeReadStateEvent(Disk->Cancel);
}

/* A disk takes whole sectors at sector offsets; a page holds whole sectors. */
int MtkNvRead(void *Context, uint64_t Offset, void *Buffer, uint32_t Bytes)
{
    MTK_NV_DISK *Disk = Context;
    PUCHAR To = Buffer;
    Disk->Status = Offset > Disk->Bytes || Bytes > Disk->Bytes - Offset ? STATUS_INVALID_PARAMETER : STATUS_SUCCESS;
    while (Bytes && NT_SUCCESS(Disk->Status)) {
        const ULONG Skip = (ULONG)(Offset % PAGE_SIZE);
        const BOOLEAN Direct = !Skip && Bytes >= PAGE_SIZE && !((ULONG_PTR)To % PAGE_SIZE);
        const ULONG Part = Direct ? Bytes - Bytes % PAGE_SIZE : min(Bytes, PAGE_SIZE - Skip);
        const ULONG Length = Direct ? Part : (ULONG)min(PAGE_SIZE, Disk->Bytes - (Offset - Skip));
        LARGE_INTEGER At = {.QuadPart = (LONGLONG)(Disk->Start + Offset - Skip)};
        IO_STATUS_BLOCK Io;
        Disk->Status = Cancelled(Disk) ? STATUS_CANCELLED :
            ZwReadFile(Disk->File, NULL, NULL, NULL, &Io, Direct ? To : Disk->Page, Length, &At, NULL);
        if (NT_SUCCESS(Disk->Status) && Io.Information != Length)
            Disk->Status = STATUS_END_OF_FILE;
        if (NT_SUCCESS(Disk->Status) && !Direct)
            RtlCopyMemory(To, (PUCHAR)Disk->Page + Skip, Part);
        To += Part;
        Offset += Part;
        Bytes -= Part;
    }
    return NT_SUCCESS(Disk->Status) ? 0 : -1;
}

static NTSTATUS Result(WORK *W, MTK_EXT4_STATUS Status)
{
    W->Record->Ext4 = (UCHAR)Status;
    switch (Status) {
    case MtkExt4Ok:
    case MtkExt4End: return STATUS_SUCCESS;
    case MtkExt4NotFound: return STATUS_NOT_FOUND;
    case MtkExt4Io: return W->Disk.Status;
    case MtkExt4Memory: return STATUS_INSUFFICIENT_RESOURCES;
    case MtkExt4Foreign: return STATUS_UNRECOGNIZED_VOLUME;
    case MtkExt4Unsupported: return STATUS_NOT_SUPPORTED;
    case MtkExt4Checksum: return STATUS_CRC_ERROR;
    default: return STATUS_FILE_CORRUPT_ERROR;
    }
}

static NTSTATUS Mount(WORK *W, PCWSTR Partition)
{
    MTK_NV_RECORD *R = W->Record;
    NTSTATUS Status = MtkNvSelect(&W->Disk, Partition);
    if (!NT_SUCCESS(Status))
        return Status;
    R->Step = MtkNvStepMount;
    W->Fs = (MTK_EXT4){.Read = MtkNvRead, .Context = &W->Disk, .Bytes = W->Disk.Bytes, .Arena = W->Arena,
                       .ArenaBytes = sizeof(W->Arena)};
    MTK_EXT4_STATUS Ext4 = MtkExt4Mount(&W->Fs);
    R->Features = W->Fs.Incompat;
    R->Journal = W->Fs.JournalIncompat;
    R->Replayed = W->Fs.Replayed;
    return Result(W, Ext4);
}

static NTSTATUS FindMounted(WORK *W, PCSTR Path)
{
    W->Record->Step = MtkNvStepFind;
    return Result(W, MtkExt4Find(&W->Fs, Path, &W->File));
}

static NTSTATUS Find(WORK *W, PCWSTR Partition, PCSTR Path)
{
    NTSTATUS Status = Mount(W, Partition);
    return NT_SUCCESS(Status) ? FindMounted(W, Path) : Status;
}

static NTSTATUS OpenAt(HANDLE Folder, PCWSTR Name, ACCESS_MASK Access, ULONG Disposition, ULONG Options, HANDLE *Handle)
{
    UNICODE_STRING Path;
    OBJECT_ATTRIBUTES Attributes;
    IO_STATUS_BLOCK Io;
    RtlInitUnicodeString(&Path, Name);
    InitializeObjectAttributes(&Attributes, &Path, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE | OBJ_DONT_REPARSE,
                               Folder, NULL);
    return ZwCreateFile(Handle, Access | SYNCHRONIZE, &Attributes, &Io, NULL, FILE_ATTRIBUTE_NORMAL,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, Disposition,
        Options | FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
}

/* Writes the file and its metadata to the disk, which may still cache them. */
static NTSTATUS Flush(HANDLE File)
{
    IO_STATUS_BLOCK Io;
    return ZwFlushBuffersFileEx(File, FLUSH_FLAGS_NO_SYNC, NULL, 0, &Io);
}

static NTSTATUS Delete(HANDLE File)
{
    FILE_DISPOSITION_INFORMATION_EX Info = {FILE_DISPOSITION_DELETE | FILE_DISPOSITION_POSIX_SEMANTICS |
                                            FILE_DISPOSITION_IGNORE_READONLY_ATTRIBUTE};
    IO_STATUS_BLOCK Io;
    return ZwSetInformationFile(File, &Io, &Info, sizeof(Info), FileDispositionInformationEx);
}

/* Removes a folder with all it holds, if it is there. */
static NTSTATUS DeleteTree(WORK *W, HANDLE Store, PCWSTR Name)
{
    const ACCESS_MASK Access = DELETE | FILE_LIST_DIRECTORY | FILE_TRAVERSE;
    FILE_DIRECTORY_INFORMATION *Info = &W->Found.Info;
    NTSTATUS Status = OpenAt(Store, Name, Access, FILE_OPEN, FILE_DIRECTORY_FILE, &W->Level[0].Handle);
    if (!NT_SUCCESS(Status))
        return Status == STATUS_OBJECT_NAME_NOT_FOUND ? STATUS_SUCCESS : Status;
    ULONG Open = 1;
    while (Open && NT_SUCCESS(Status)) {
        LEVEL *Level = &W->Level[Open - 1];
        IO_STATUS_BLOCK Io;
        HANDLE File;
        Status = Cancelled(&W->Disk) ? STATUS_CANCELLED :
            ZwQueryDirectoryFile(Level->Handle, NULL, NULL, NULL, &Io, Info, sizeof(W->Found) - sizeof(WCHAR),
                                 FileDirectoryInformation, TRUE, NULL, FALSE);
        if (Status == STATUS_NO_MORE_FILES) {
            Status = Delete(Level->Handle);
            ZwClose(Level->Handle);
            --Open;
            continue;
        }
        if (!NT_SUCCESS(Status))
            break;
        Info->FileName[Info->FileNameLength / sizeof(WCHAR)] = 0;
        if (!wcscmp(Info->FileName, L".") || !wcscmp(Info->FileName, L".."))
            continue;
        if (!(Info->FileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
            Status = OpenAt(Level->Handle, Info->FileName, DELETE, FILE_OPEN, FILE_NON_DIRECTORY_FILE, &File);
            if (NT_SUCCESS(Status)) {
                Status = Delete(File);
                ZwClose(File);
            }
        } else if (Open == DEPTH) {
            Status = STATUS_NAME_TOO_LONG;
        } else {
            Status = OpenAt(Level->Handle, Info->FileName, Access, FILE_OPEN, FILE_DIRECTORY_FILE, &Level[1].Handle);
            Open += NT_SUCCESS(Status);
        }
    }
    while (Open)
        ZwClose(W->Level[--Open].Handle);
    return Status;
}

static LARGE_INTEGER WindowsTime(int32_t Unix)
{
    return (LARGE_INTEGER){.QuadPart = (Unix + 11644473600LL) * SECOND};
}

/* The stock file server reports the three times of stat(), and as read-only
 * what has a mode with one of 0444 but none of 0333. */
static NTSTATUS SetInfo(HANDLE Handle, const MTK_EXT4_FILE *File)
{
    FILE_BASIC_INFORMATION Info = {
        .LastAccessTime = WindowsTime(File->Accessed), .LastWriteTime = WindowsTime(File->Modified),
        .ChangeTime = WindowsTime(File->Changed),
        .FileAttributes = File->Mode & 0444 && !(File->Mode & 0333) ? FILE_ATTRIBUTE_READONLY : 0,
    };
    IO_STATUS_BLOCK Io;
    return ZwSetInformationFile(Handle, &Io, &Info, sizeof(Info), FileBasicInformation);
}

static NTSTATUS CopyFile(WORK *W, HANDLE Folder)
{
    const MTK_EXT4_FILE *File = &W->File;
    HANDLE To;
    if (File->Bytes > W->Disk.Bytes - W->Record->Bytes) /* more than the partition holds */
        return STATUS_FILE_CORRUPT_ERROR;
    NTSTATUS Status = OpenAt(Folder, W->Name, FILE_WRITE_DATA | FILE_WRITE_ATTRIBUTES, FILE_CREATE,
                             FILE_NON_DIRECTORY_FILE, &To);
    if (!NT_SUCCESS(Status))
        return Status;
    for (uint64_t At = 0; At < File->Bytes && NT_SUCCESS(Status);) {
        const ULONG Part = (ULONG)min(File->Bytes - At, COPY_BYTES);
        LARGE_INTEGER Offset = {.QuadPart = (LONGLONG)At};
        IO_STATUS_BLOCK Io;
        Status = Result(W, MtkExt4Read(&W->Fs, File, At, W->Data, Part));
        if (NT_SUCCESS(Status))
            Status = ZwWriteFile(To, NULL, NULL, NULL, &Io, W->Data, Part, &Offset, NULL);
        At += Part;
    }
    if (NT_SUCCESS(Status))
        Status = SetInfo(To, File);
    if (NT_SUCCESS(Status))
        Status = Flush(To);
    ZwClose(To);
    if (NT_SUCCESS(Status)) {
        ++W->Record->Files;
        W->Record->Bytes += (ULONG)File->Bytes;
    }
    return Status;
}

/* The folder in W->File becomes Store\Name. */
static NTSTATUS CopyTree(WORK *W, HANDLE Store, PCWSTR Name)
{
    const ACCESS_MASK Access = FILE_ADD_FILE | FILE_TRAVERSE | FILE_WRITE_ATTRIBUTES;
    if (!MtkExt4IsFolder(&W->File))
        return STATUS_NOT_A_DIRECTORY;
    W->Level[0] = (LEVEL){.Folder = W->File};
    NTSTATUS Status = OpenAt(Store, Name, Access, FILE_CREATE, FILE_DIRECTORY_FILE, &W->Level[0].Handle);
    ULONG Open = NT_SUCCESS(Status), Entries = 0;
    while (Open && NT_SUCCESS(Status)) {
        LEVEL *Level = &W->Level[Open - 1];
        MTK_EXT4_STATUS Ext4 = MtkExt4Next(&W->Fs, &Level->Folder, &Level->Position, &W->Entry);
        if (Ext4 == MtkExt4End) {
            Status = SetInfo(Level->Handle, &Level->Folder);
            if (NT_SUCCESS(Status))
                Status = Flush(Level->Handle);
            ZwClose(Level->Handle);
            --Open;
            continue;
        }
        if (!Ext4 && ++Entries > W->Fs.Inodes) /* folders that contain each other */
            Ext4 = MtkExt4Corrupt;
        if (!Ext4)
            Ext4 = MtkExt4Open(&W->Fs, W->Entry.Inode, &W->File);
        Status = Cancelled(&W->Disk) ? STATUS_CANCELLED : Result(W, Ext4);
        if (!NT_SUCCESS(Status))
            break;
        for (ULONG Index = 0; Index < W->Entry.Length; ++Index)
            W->Name[Index] = MtkExt4NameUnit(W->Entry.Name[Index]);
        W->Name[W->Entry.Length] = 0;
        if (MtkExt4IsFile(&W->File)) {
            Status = CopyFile(W, Level->Handle);
        } else if (!MtkExt4IsFolder(&W->File)) {
            ++W->Record->Skipped;
        } else if (Open == DEPTH) {
            Status = STATUS_NAME_TOO_LONG;
        } else {
            Level[1] = (LEVEL){.Folder = W->File};
            Status = OpenAt(Level->Handle, W->Name, Access, FILE_CREATE, FILE_DIRECTORY_FILE, &Level[1].Handle);
            Open += NT_SUCCESS(Status);
        }
    }
    while (Open)
        ZwClose(W->Level[--Open].Handle);
    return Status;
}

/* MSDN FILE_RENAME_INFORMATION: a simple name stays in its folder, and a
 * folder cannot be renamed while a file below it is open. A virus scanner may
 * have the new files open for a moment. */
static NTSTATUS Rename(WORK *W, HANDLE Store, PCWSTR From, PCWSTR To)
{
    union {
        FILE_RENAME_INFORMATION Info;
        UCHAR Bytes[sizeof(FILE_RENAME_INFORMATION) + 16 * sizeof(WCHAR)];
    } Target = {0};
    Target.Info.FileNameLength = (ULONG)(wcslen(To) * sizeof(WCHAR));
    RtlCopyMemory(Target.Info.FileName, To, Target.Info.FileNameLength);
    for (ULONG Try = 1;; ++Try) {
        LARGE_INTEGER Pause = {.QuadPart = -SECOND / 10};
        IO_STATUS_BLOCK Io;
        HANDLE Folder;
        NTSTATUS Status = OpenAt(Store, From, DELETE | FILE_ADD_FILE, FILE_OPEN, FILE_DIRECTORY_FILE, &Folder);
        if (NT_SUCCESS(Status)) {
            Status = ZwSetInformationFile(Folder, &Io, &Target, sizeof(Target), FileRenameInformation);
            if (NT_SUCCESS(Status))
                Status = Flush(Folder);
            ZwClose(Folder);
        }
        if ((Status != STATUS_ACCESS_DENIED && Status != STATUS_SHARING_VIOLATION) || Try == 50)
            return Status;
        if (Cancelled(&W->Disk))
            return STATUS_CANCELLED;
        KeDelayExecutionThread(KernelMode, FALSE, &Pause);
    }
}

/* STATUS_NOT_FOUND: the copy of this drive never got complete. */
static NTSTATUS ReadMark(HANDLE Store, PCWSTR Name)
{
    LARGE_INTEGER Start = {0};
    IO_STATUS_BLOCK Io;
    ULONG Value = 0;
    HANDLE File;
    NTSTATUS Status = OpenAt(Store, Name, FILE_READ_DATA, FILE_OPEN, FILE_NON_DIRECTORY_FILE, &File);
    if (!NT_SUCCESS(Status))
        return Status == STATUS_OBJECT_NAME_NOT_FOUND ? STATUS_NOT_FOUND : Status;
    Status = ZwReadFile(File, NULL, NULL, NULL, &Io, &Value, sizeof(Value), &Start, NULL);
    ZwClose(File);
    return Status == STATUS_END_OF_FILE || (NT_SUCCESS(Status) && Value != NV_MARK) ? STATUS_NOT_FOUND : Status;
}

/* The first flush empties the disk's cache: the mark may reach the disk only
 * after everything that it vouches for. */
static NTSTATUS WriteMark(HANDLE Store, PCWSTR Name)
{
    LARGE_INTEGER Start = {0};
    IO_STATUS_BLOCK Io;
    ULONG Value = NV_MARK;
    HANDLE File;
    NTSTATUS Status = OpenAt(Store, Name, FILE_WRITE_DATA, FILE_OVERWRITE_IF, FILE_NON_DIRECTORY_FILE, &File);
    if (!NT_SUCCESS(Status))
        return Status;
    Status = ZwFlushBuffersFile(File, &Io);
    if (NT_SUCCESS(Status))
        Status = ZwWriteFile(File, NULL, NULL, NULL, &Io, &Value, sizeof(Value), &Start, NULL);
    if (NT_SUCCESS(Status))
        Status = ZwFlushBuffersFile(File, &Io);
    ZwClose(File);
    return Status;
}

static NTSTATUS ImportDrive(WORK *W, HANDLE Store, ULONG Index)
{
    MTK_NV_RECORD *R = W->Record;
    NTSTATUS Status = Find(W, Drives[Index].Partition, Drives[Index].Folder);
    /* FS_Init of ccci_mdinit creates a missing folder (0x18868, 0x18ab8,
     * 0x18b30). Not so for MD-Z: libnvram.so first restores its calibration
     * and identity from a backup, and that did not happen here. */
    if (R->Ext4 == MtkExt4NotFound && Index) {
        W->File = (MTK_EXT4_FILE){.Mode = 0x41f8}; /* a folder, 0770 */
        Status = STATUS_SUCCESS;
    }
    if (NT_SUCCESS(Status)) {
        R->Step = MtkNvStepClear;
        Status = DeleteTree(W, Store, Drives[Index].Temporary);
    }
    if (NT_SUCCESS(Status)) {
        R->Step = MtkNvStepCopy;
        Status = CopyTree(W, Store, Drives[Index].Temporary);
    }
    if (NT_SUCCESS(Status)) {
        R->Step = MtkNvStepClear;
        Status = DeleteTree(W, Store, Drives[Index].Name);
    }
    if (NT_SUCCESS(Status)) {
        R->Step = MtkNvStepRename;
        Status = Rename(W, Store, Drives[Index].Temporary, Drives[Index].Name);
    }
    if (NT_SUCCESS(Status)) {
        R->Step = MtkNvStepMark;
        Status = WriteMark(Store, Drives[Index].Mark);
    }
    return Status;
}

NTSTATUS MtkNvImport(PDRIVER_OBJECT Driver, HANDLE Store, PKEVENT Cancel, ULONG Seconds, MTK_NV_REPORT *Report)
{
    NTSTATUS First = STATUS_SUCCESS;
    WORK *W = NULL;
    RtlZeroMemory(Report, sizeof(*Report));
    for (ULONG Index = 0; Index < RTL_NUMBER_OF(Drives); ++Index) {
        MTK_NV_RECORD *R = &Report->Drives[Index];
        R->Step = MtkNvStepMark;
        R->Status = ReadMark(Store, Drives[Index].Mark);
        if (R->Status == STATUS_NOT_FOUND) {
            R->Step = MtkNvStepDisk;
            if (!W) {
                W = ExAllocatePool2(POOL_FLAG_PAGED, sizeof(*W), NV_TAG);
                Report->DiskStatus = W ? MtkNvOpenDisk(&W->Disk, Driver, Cancel, Seconds) :
                                         STATUS_INSUFFICIENT_RESOURCES;
                Report->Disks = W ? W->Disk.Disks : 0;
            }
            R->Status = Report->DiskStatus;
            if (NT_SUCCESS(R->Status)) {
                W->Record = R;
                R->Status = ImportDrive(W, Store, Index);
            }
        }
        if (NT_SUCCESS(R->Status))
            R->Step = MtkNvStepDone;
        else if (NT_SUCCESS(First))
            First = R->Status;
    }
    if (W) {
        if (NT_SUCCESS(Report->DiskStatus))
            MtkNvCloseDisk(&W->Disk);
        ExFreePool(W);
    }
    return First;
}

/* NVM_CheckFile (libnvram.so 0x15de0): a record ends with 0xaa and a sum of
 * the bytes before that adds those at even places and xors the others. */
static NTSTATUS ReadRecord(WORK *W, PVOID Buffer, ULONG Bytes, ULONG OutputBytes)
{
    const ULONG Size = (ULONG)min(W->File.Bytes, MAXULONG);
    UCHAR Sum = 0;
    if (!MtkExt4IsFile(&W->File) || Size > COPY_BYTES || (Size != Bytes && Size != Bytes + 2))
        return STATUS_INVALID_BUFFER_SIZE;
    NTSTATUS Status = Result(W, MtkExt4Read(&W->Fs, &W->File, 0, W->Data, Size));
    if (!NT_SUCCESS(Status))
        return Status;
    if (Size != Bytes) {
        for (ULONG Index = 0; Index < Bytes; ++Index)
            Sum = (UCHAR)(Index & 1 ? Sum ^ W->Data[Index] : Sum + W->Data[Index]);
        if (W->Data[Bytes] != 0xaa || W->Data[Bytes + 1] != Sum)
            return STATUS_CRC_ERROR;
    }
    RtlCopyMemory(Buffer, W->Data, OutputBytes);
    W->Record->Files = 1;
    W->Record->Bytes = Bytes;
    return STATUS_SUCCESS;
}

NTSTATUS MtkNvReadRecord(PDRIVER_OBJECT Driver, PCSTR Path, PVOID Buffer, ULONG Bytes, PKEVENT Cancel, ULONG Seconds,
                         MTK_NV_RECORD *Record)
{
    RtlZeroMemory(Record, sizeof(*Record));
    Record->Step = MtkNvStepDisk;
    Record->Status = STATUS_INSUFFICIENT_RESOURCES;
    WORK *W = ExAllocatePool2(POOL_FLAG_PAGED, sizeof(*W), NV_TAG);
    if (!W)
        return Record->Status;
    W->Record = Record;
    Record->Status = MtkNvOpenDisk(&W->Disk, Driver, Cancel, Seconds);
    if (NT_SUCCESS(Record->Status)) {
        Record->Status = Find(W, L"nvdata", Path);
        if (NT_SUCCESS(Record->Status)) {
            Record->Step = MtkNvStepCopy;
            Record->Status = ReadRecord(W, Buffer, Bytes, Bytes);
        }
        MtkNvCloseDisk(&W->Disk);
    }
    ExFreePool(W);
    if (NT_SUCCESS(Record->Status))
        Record->Step = MtkNvStepDone;
    return Record->Status;
}

/* Both records are on the same filesystem. Check each independently so a
 * missing or invalid Bluetooth record does not suppress usable WLAN data. */
NTSTATUS MtkNvReadRadioRecords(MTK_NV_RADIO_DATA *Data)
{
    WORK *W = ExAllocatePool2(POOL_FLAG_PAGED, sizeof(*W), NV_TAG);
    if (!W)
        return STATUS_INSUFFICIENT_RESOURCES;
    MTK_NV_RECORD Record = {0};
    W->Record = &Record;
    NTSTATUS Status = MtkNvOpenDisk(&W->Disk, NULL, NULL, 0);
    if (NT_SUCCESS(Status)) {
        Status = Mount(W, L"nvdata");
        if (NT_SUCCESS(Status)) {
            Data->WlanStatus = FindMounted(W, "APCFG/APRDEB/WIFI");
            if (NT_SUCCESS(Data->WlanStatus))
                Data->WlanStatus = ReadRecord(W, Data->Wlan, sizeof(Data->Wlan), sizeof(Data->Wlan));
            Data->BtStatus = FindMounted(W, "APCFG/APRDEB/BT_Addr");
            if (NT_SUCCESS(Data->BtStatus))
                Data->BtStatus = ReadRecord(W, Data->BtAddress, MTK_NV_BT_BYTES, sizeof(Data->BtAddress));
        }
        MtkNvCloseDisk(&W->Disk);
    }
    RtlSecureZeroMemory(W->Data, sizeof(W->Data));
    ExFreePool(W);
    return Status;
}
