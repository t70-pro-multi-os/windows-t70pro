/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* NTFS backend of the modem file server. */
#include <ntifs.h>
#include "MdmFs.h"

C_ASSERT(FIELD_OFFSET(FILE_DIRECTORY_INFORMATION, FileName) == 64);

/* FS_ErrorConv: ENOENT -9, EACCES -16, everything else -18. */
static int32_t Translate(NTSTATUS Status)
{
    switch (Status) {
    case STATUS_OBJECT_NAME_NOT_FOUND:
    case STATUS_OBJECT_PATH_NOT_FOUND: return MtkFsErrNotFound;
    case STATUS_ACCESS_DENIED: return MtkFsErrAccess;
    case STATUS_NO_SUCH_FILE:
    case STATUS_NO_MORE_FILES: return MtkFsErrNoMoreFiles;
    default: return NT_SUCCESS(Status) ? 0 : MtkFsErrDevice;
    }
}

/* Names are relative to the OS-provided device directory; PathName admits no
 * stream, device or '..' component. */
static NTSTATUS OpenAt(MDM_FS_STORE *Store, const uint16_t *Path, ACCESS_MASK Access, ULONG Disposition,
                       ULONG Options, HANDLE *Handle)
{
    UNICODE_STRING Name;
    RtlInitUnicodeString(&Name, Path);
    OBJECT_ATTRIBUTES Attributes;
    InitializeObjectAttributes(&Attributes, &Name,
        OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE | OBJ_DONT_REPARSE, Store->Root, NULL);
    IO_STATUS_BLOCK Io;
    NTSTATUS Status = ZwCreateFile(Handle, Access | SYNCHRONIZE, &Attributes, &Io, NULL, FILE_ATTRIBUTE_NORMAL,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, Disposition,
        Options | FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
    if (!NT_SUCCESS(Status))
        *Handle = NULL;
    return Status;
}

static int32_t Open(void *Context, const uint16_t *Path, uint32_t Flags, void **File)
{
    const BOOLEAN Create = (Flags & (MTK_FS_OPEN_CREATE | MTK_FS_OPEN_CREATE_ALWAYS)) != 0;
    const BOOLEAN Write = Create || !(Flags & MTK_FS_OPEN_READ_ONLY);
    return Translate(OpenAt(Context, Path, FILE_READ_DATA | FILE_READ_ATTRIBUTES | (Write ? FILE_WRITE_DATA : 0),
        Flags & MTK_FS_OPEN_CREATE_ALWAYS ? FILE_OVERWRITE_IF : Create ? FILE_OPEN_IF : FILE_OPEN,
        Write ? FILE_NON_DIRECTORY_FILE : 0, File));
}

static int32_t OpenDir(void *Context, const uint16_t *Path, void **Directory)
{
    return Translate(OpenAt(Context, Path, FILE_LIST_DIRECTORY, FILE_OPEN, FILE_DIRECTORY_FILE, Directory));
}

static int64_t UnixTime(LARGE_INTEGER Time)
{
    return (Time.QuadPart - INT64_C(116444736000000000)) / 10000000;
}

static uint32_t FsAttributes(ULONG Attributes)
{
    return (Attributes & FILE_ATTRIBUTE_DIRECTORY ? MTK_FS_ATTR_DIR : 0) |
           (Attributes & FILE_ATTRIBUTE_READONLY ? MTK_FS_ATTR_READ_ONLY : 0);
}

static int32_t NextEntry(void *Context, void *Directory, MDM_FS_ENTRY *Entry)
{
    MDM_FS_STORE *Store = Context;
    FILE_DIRECTORY_INFORMATION *Info = (FILE_DIRECTORY_INFORMATION *)Store->Found;
    IO_STATUS_BLOCK Io;
    NTSTATUS Status = ZwQueryDirectoryFile(Directory, NULL, NULL, NULL, &Io, Info, sizeof(Store->Found),
                                           FileDirectoryInformation, TRUE, NULL, FALSE);
    if (Status != STATUS_SUCCESS)
        return NT_SUCCESS(Status) ? MtkFsErrDevice : Translate(Status);
    Entry->Length = Info->FileNameLength / sizeof(WCHAR);
    if (Entry->Length >= MDM_FS_NAME_CHARS)
        return MtkFsErrDevice;
    RtlCopyMemory(Entry->Name, Info->FileName, Info->FileNameLength);
    Entry->Name[Entry->Length] = 0;
    Entry->Stat = (MDM_FS_STAT){FsAttributes(Info->FileAttributes), (uint64_t)Info->EndOfFile.QuadPart,
        UnixTime(Info->LastWriteTime), UnixTime(Info->LastAccessTime), UnixTime(Info->ChangeTime)};
    return 0;
}

static int32_t Read(void *Context, void *File, uint64_t Offset, void *Data, uint32_t Bytes, uint32_t *Done)
{
    UNREFERENCED_PARAMETER(Context);
    LARGE_INTEGER At = {.QuadPart = (LONGLONG)Offset};
    IO_STATUS_BLOCK Io = {0};
    NTSTATUS Status = ZwReadFile(File, NULL, NULL, NULL, &Io, Data, Bytes, &At, NULL);
    *Done = NT_SUCCESS(Status) ? (uint32_t)Io.Information : 0;
    return Status == STATUS_END_OF_FILE ? 0 : Translate(Status);
}

static int32_t Write(void *Context, void *File, uint64_t Offset, const void *Data, uint32_t Bytes, uint32_t *Done)
{
    UNREFERENCED_PARAMETER(Context);
    LARGE_INTEGER At = {.QuadPart = (LONGLONG)Offset};
    IO_STATUS_BLOCK Io = {0};
    NTSTATUS Status = ZwWriteFile(File, NULL, NULL, NULL, &Io, (PVOID)Data, Bytes, &At, NULL);
    *Done = NT_SUCCESS(Status) ? (uint32_t)Io.Information : 0;
    return Translate(Status);
}

static NTSTATUS Query(HANDLE File, FILE_NETWORK_OPEN_INFORMATION *Info)
{
    IO_STATUS_BLOCK Io;
    return ZwQueryInformationFile(File, &Io, Info, sizeof(*Info), FileNetworkOpenInformation);
}

static int32_t Size(void *Context, void *File, uint64_t *Bytes)
{
    UNREFERENCED_PARAMETER(Context);
    FILE_NETWORK_OPEN_INFORMATION Info = {0};
    NTSTATUS Status = Query(File, &Info);
    *Bytes = (uint64_t)Info.EndOfFile.QuadPart;
    return Translate(Status);
}

static int32_t Flush(void *Context, void *File)
{
    UNREFERENCED_PARAMETER(Context);
    IO_STATUS_BLOCK Io;
    return Translate(ZwFlushBuffersFile(File, &Io));
}

static void Close(void *Context, void *File)
{
    UNREFERENCED_PARAMETER(Context);
    ZwClose(File);
}

static int32_t Stat(void *Context, const uint16_t *Path, MDM_FS_STAT *Out)
{
    HANDLE File;
    FILE_NETWORK_OPEN_INFORMATION Info;
    NTSTATUS Status = OpenAt(Context, Path, FILE_READ_ATTRIBUTES, FILE_OPEN, 0, &File);
    if (!NT_SUCCESS(Status))
        return Translate(Status);
    Status = Query(File, &Info);
    ZwClose(File);
    if (NT_SUCCESS(Status))
        *Out = (MDM_FS_STAT){FsAttributes(Info.FileAttributes), (uint64_t)Info.EndOfFile.QuadPart,
            UnixTime(Info.LastWriteTime), UnixTime(Info.LastAccessTime), UnixTime(Info.ChangeTime)};
    return Translate(Status);
}

static int32_t MakeDir(void *Context, const uint16_t *Path)
{
    HANDLE Directory;
    NTSTATUS Status = OpenAt(Context, Path, FILE_LIST_DIRECTORY, FILE_CREATE, FILE_DIRECTORY_FILE, &Directory);
    if (NT_SUCCESS(Status))
        ZwClose(Directory);
    return Translate(Status);
}

/* unlink and rmdir take effect at once, also with the file open, and do not
 * look at the file's own write permission. */
static int32_t Remove(void *Context, const uint16_t *Path, bool Directory)
{
    HANDLE File;
    NTSTATUS Status = OpenAt(Context, Path, DELETE, FILE_OPEN,
                             Directory ? FILE_DIRECTORY_FILE : FILE_NON_DIRECTORY_FILE, &File);
    if (!NT_SUCCESS(Status))
        return Translate(Status);
    FILE_DISPOSITION_INFORMATION_EX Info = {FILE_DISPOSITION_DELETE | FILE_DISPOSITION_POSIX_SEMANTICS |
                                            FILE_DISPOSITION_IGNORE_READONLY_ATTRIBUTE};
    IO_STATUS_BLOCK Io;
    Status = ZwSetInformationFile(File, &Io, &Info, sizeof(Info), FileDispositionInformationEx);
    ZwClose(File);
    return Translate(Status);
}

/* MSDN FILE_RENAME_INFORMATION: RootDirectory is the target directory, the
 * name a simple one, the buffer at least the structure plus the name. */
static int32_t Rename(void *Context, const uint16_t *From, const uint16_t *To)
{
    const WCHAR *Leaf = To + wcslen(To);
    while (Leaf > To && Leaf[-1] != L'\\')
        --Leaf;
    if (Leaf == To)
        return MtkFsErrDevice; /* a drive root */
    HANDLE File, Parent;
    NTSTATUS Status = OpenAt(Context, From, DELETE, FILE_OPEN, 0, &File);
    if (!NT_SUCCESS(Status))
        return Translate(Status);
    DECLSPEC_ALIGN(8) UCHAR Buffer[sizeof(FILE_RENAME_INFORMATION) + MDM_FS_PATH_CHARS * sizeof(WCHAR)] = {0};
    PFILE_RENAME_INFORMATION Info = (PFILE_RENAME_INFORMATION)Buffer;
    RtlCopyMemory(Info->FileName, To, (Leaf - To - 1) * sizeof(WCHAR));
    Status = OpenAt(Context, Info->FileName, FILE_TRAVERSE | FILE_READ_ATTRIBUTES, FILE_OPEN, FILE_DIRECTORY_FILE,
                    &Parent);
    if (NT_SUCCESS(Status)) {
        Info->Flags = FILE_RENAME_REPLACE_IF_EXISTS | FILE_RENAME_POSIX_SEMANTICS |
                      FILE_RENAME_IGNORE_READONLY_ATTRIBUTE;
        Info->RootDirectory = Parent;
        Info->FileNameLength = (ULONG)(wcslen(Leaf) * sizeof(WCHAR));
        RtlCopyMemory(Info->FileName, Leaf, Info->FileNameLength);
        IO_STATUS_BLOCK Io;
        Status = ZwSetInformationFile(File, &Io, Info, sizeof(*Info) + Info->FileNameLength,
                                      FileRenameInformationEx);
        ZwClose(Parent);
    }
    ZwClose(File);
    return Translate(Status);
}

static int32_t Volume(void *Context, uint32_t *BlockBytes, uint64_t *Blocks)
{
    FILE_FS_SIZE_INFORMATION Info;
    IO_STATUS_BLOCK Io;
    NTSTATUS Status = ZwQueryVolumeInformationFile(((MDM_FS_STORE *)Context)->Root, &Io, &Info, sizeof(Info),
                                                   FileFsSizeInformation);
    if (!NT_SUCCESS(Status))
        return Translate(Status);
    *BlockBytes = Info.SectorsPerAllocationUnit * Info.BytesPerSector;
    *Blocks = (uint64_t)Info.TotalAllocationUnits.QuadPart;
    return 0;
}

static int32_t UtcOffset(void *Context)
{
    UNREFERENCED_PARAMETER(Context);
    LARGE_INTEGER Now, Local;
    KeQuerySystemTime(&Now);
    ExSystemTimeToLocalTime(&Now, &Local);
    return (int32_t)((Local.QuadPart - Now.QuadPart) / 10000000);
}

static const MDM_FS_BACKEND Backend = {
    Open, OpenDir, NextEntry, Read, Write, Size, Flush, Close, Stat, MakeDir, Remove, Rename, Volume, UtcOffset
};

NTSTATUS MdmFsInitialize(MDM_FS_STORE *Store, PDEVICE_OBJECT Pdo)
{
    NTSTATUS Status = IoGetDeviceDirectory(Pdo, DeviceDirectoryData, 0, NULL, &Store->Root);
    /* FS_Init (ccci_mdinit 0x18600) creates the roots. */
    static PCWSTR const Roots[] = {L"MD-O", L"MD-Q", L"MD-S", L"MD-U", L"MD-V", L"MD-X", L"MD-Y", L"MD-Z"};
    for (unsigned Index = 0; NT_SUCCESS(Status) && Index < RTL_NUMBER_OF(Roots); ++Index) {
        HANDLE Root;
        Status = OpenAt(Store, Roots[Index], FILE_LIST_DIRECTORY, FILE_OPEN_IF, FILE_DIRECTORY_FILE, &Root);
        if (NT_SUCCESS(Status))
            ZwClose(Root);
    }
    Store->Server.Io = &Backend;
    Store->Server.Context = Store;
    return Status;
}

void MdmFsRelease(MDM_FS_STORE *Store)
{
    if (!Store->Root)
        return;
    MdmFsCloseAll(&Store->Server);
    ZwClose(Store->Root);
    Store->Root = NULL;
}
