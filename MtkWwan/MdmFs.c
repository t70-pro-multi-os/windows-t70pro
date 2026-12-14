/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <ntifs.h>
#include "MdmFs.h"

static const WCHAR Drives[] = L"OPQRSTUVWXYZ";

static int32_t Translate(NTSTATUS Status)
{
    switch (Status) {
    case STATUS_SUCCESS: return 0;
    case STATUS_OBJECT_NAME_NOT_FOUND:
    case STATUS_OBJECT_PATH_NOT_FOUND:
    case STATUS_NO_SUCH_FILE: return MtkFsErrNotFound;
    case STATUS_ACCESS_DENIED:
    case STATUS_SHARING_VIOLATION:
    case STATUS_REPARSE_POINT_ENCOUNTERED:
    case STATUS_FILE_IS_A_DIRECTORY: return MtkFsErrAccess;
    case STATUS_MEDIA_WRITE_PROTECTED: return MtkFsErrReadOnly;
    case STATUS_NO_MORE_FILES: return MtkFsErrNoMoreFiles;
    case STATUS_INVALID_PARAMETER:
    case STATUS_OBJECT_NAME_INVALID: return MtkFsErrParam;
    default: return MtkFsErrDevice;
    }
}

NTSTATUS MdmFsInitialize(MDM_FS_STORE *Store, PDEVICE_OBJECT Pdo)
{
    return IoGetDeviceDirectory(Pdo, DeviceDirectoryData, 0, NULL, &Store->Root);
}

void MdmFsCloseFiles(MDM_FS_STORE *Store)
{
    for (unsigned Index = 0; Index < RTL_NUMBER_OF(Store->Files); ++Index) {
        MDM_FS_FILE *File = &Store->Files[Index];
        if (File->Handle)
            ZwClose(File->Handle);
        RtlZeroMemory(File, sizeof(*File));
    }
    RtlSecureZeroMemory(Store->Scratch, sizeof(Store->Scratch));
}

void MdmFsRelease(MDM_FS_STORE *Store)
{
    MdmFsCloseFiles(Store);
    if (Store->Root) {
        ZwClose(Store->Root);
        Store->Root = NULL;
    }
}

/* Produce a name relative to the OS-provided device directory. No absolute
 * path, stream name, native device name, or '..' component reaches NTFS. */
static int32_t FileName(const MDM_FS_ARG *Arg, WCHAR Path[MDM_FS_PATH_CHARS], BOOLEAN Pattern)
{
    if (Arg->Bytes < 6 || (Arg->Bytes & 1U))
        return MtkFsErrParam;
    if (Arg->Bytes / 2 > MDM_FS_PATH_CHARS - 4)
        return MtkFsErrPathTooLong;
    const uint8_t *In = Arg->Data;
    WCHAR Drive = In[0] >= 'a' && In[0] <= 'z' ? (WCHAR)(In[0] - ('a' - 'A')) : In[0];
    if (In[1] || Drive < Drives[0] || Drive > Drives[RTL_NUMBER_OF(Drives) - 2] || In[2] != ':' || In[3])
        return MtkFsErrDrive;
    if (In[4] != 0 && In[4] != '\\' && In[4] != '/')
        return MtkFsErrAccess;
    Path[0] = L'M';
    Path[1] = L'D';
    Path[2] = L'-';
    Path[3] = Drive;
    unsigned Out = 4, Component = Out, Components = 0;
    BOOLEAN Wildcard = FALSE;
    for (uint32_t Index = 4; Index < Arg->Bytes; Index += 2) {
        if (In[Index + 1])
            return MtkFsErrAccess;
        WCHAR Ch = In[Index];
        if (Ch == 0 && Index + 2 != Arg->Bytes)
            return MtkFsErrParam;
        if (Ch == '\\' || Ch == '/' || Ch == 0) {
            unsigned Length = Out - Component;
            if (Length && (Path[Out - 1] == L'.' || Path[Out - 1] == L' ' || Path[Component] == L' '))
                return MtkFsErrAccess;
            if (!Ch) {
                if (Out > 4 && Path[Out - 1] == L'\\')
                    --Out;
                Path[Out] = 0;
                return 0;
            }
            if (Wildcard || ++Components > MDM_FS_COMPONENTS)
                return MtkFsErrAccess;
            if (Out == 4 || Length) {
                Path[Out++] = L'\\';
                Component = Out;
            }
            continue;
        }
        BOOLEAN AlphaNumeric = (Ch >= '0' && Ch <= '9') || (Ch >= 'A' && Ch <= 'Z') ||
                               (Ch >= 'a' && Ch <= 'z');
        BOOLEAN Wild = Ch == '*' || Ch == '?';
        if (!AlphaNumeric && Ch != '.' && Ch != '_' && Ch != '-' && Ch != ' ' && Ch != '(' &&
            Ch != ')' && Ch != '+' && Ch != ',' && !(Pattern && Wild))
            return MtkFsErrAccess;
        Path[Out++] = Ch;
        Wildcard |= Wild;
    }
    return MtkFsErrParam;
}

static NTSTATUS Open(MDM_FS_STORE *Store, const WCHAR *Path, ACCESS_MASK Access, ULONG Disposition,
                     ULONG Options, HANDLE *Handle)
{
    if (!Store->Root)
        return STATUS_DEVICE_NOT_READY;
    UNICODE_STRING Name;
    RtlInitUnicodeString(&Name, Path);
    OBJECT_ATTRIBUTES Attributes;
    InitializeObjectAttributes(&Attributes, &Name,
        OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE | OBJ_DONT_REPARSE, Store->Root, NULL);
    IO_STATUS_BLOCK Io;
    return ZwCreateFile(Handle, Access | SYNCHRONIZE, &Attributes, &Io, NULL, FILE_ATTRIBUTE_NORMAL,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, Disposition,
        Options | FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
}

static BOOLEAN Word(const MDM_FS_ARG *Arg, uint32_t *Value)
{
    if (Arg->Bytes != 4)
        return FALSE;
    *Value = MdmFsGet32(Arg->Data);
    return TRUE;
}

static MDM_FS_FILE *HandleAt(MDM_FS_STORE *Store, const MDM_FS_ARG *Arg)
{
    uint32_t Index;
    if (!Word(Arg, &Index) || !Index || Index > MTK_FS_MAX_HANDLES ||
        !Store->Files[Index - 1].Handle)
        return NULL;
    return &Store->Files[Index - 1];
}

static MDM_FS_FILE *FreeHandle(MDM_FS_STORE *Store)
{
    for (unsigned Index = 0; Index < RTL_NUMBER_OF(Store->Files); ++Index)
        if (!Store->Files[Index].Handle)
            return &Store->Files[Index];
    return NULL;
}

static void CloseFile(MDM_FS_FILE *File)
{
    ZwClose(File->Handle);
    RtlZeroMemory(File, sizeof(*File));
}

static void EnsureDrive(MDM_FS_STORE *Store, const WCHAR *Path)
{
    WCHAR Drive[] = {Path[0], Path[1], Path[2], Path[3], 0};
    HANDLE Handle;
    if (NT_SUCCESS(Open(Store, Drive, FILE_LIST_DIRECTORY, FILE_OPEN_IF, FILE_DIRECTORY_FILE, &Handle)))
        ZwClose(Handle);
}

static int32_t OpenFile(MDM_FS_STORE *Store, uint32_t Op, const MDM_FS_ARG *Args, uint32_t Count,
                         MDM_FS_RESULT *Result)
{
    uint32_t Flags;
    if (Count != (Op == MtkFsOpOpen ? 2U : 3U) || !Word(&Args[1], &Flags))
        return MtkFsErrParam;
    if (Op == MtkFsOpOpenHint && Args[2].Bytes != 8)
        return MtkFsErrParam;
    WCHAR Path[MDM_FS_PATH_CHARS];
    int32_t Status = FileName(&Args[0], Path, FALSE);
    if (Status)
        return Status;
    MDM_FS_FILE *File = FreeHandle(Store);
    if (!File)
        return MtkFsErrTooManyFiles;
    ULONG Disposition = FILE_OPEN;
    if (Flags & MTK_FS_OPEN_CREATE_ALWAYS)
        Disposition = FILE_OVERWRITE_IF;
    else if (Flags & MTK_FS_OPEN_CREATE)
        Disposition = FILE_OPEN_IF;
    BOOLEAN Write = (Flags & MTK_FS_OPEN_READ_ONLY) == 0;
    if (!Write && Disposition != FILE_OPEN)
        return MtkFsErrReadOnly;
    if (Disposition != FILE_OPEN)
        EnsureDrive(Store, Path);
    NTSTATUS Nt = Open(Store, Path, FILE_READ_DATA | FILE_READ_ATTRIBUTES | (Write ? FILE_WRITE_DATA : 0),
                       Disposition, FILE_NON_DIRECTORY_FILE, &File->Handle);
    if (!NT_SUCCESS(Nt)) {
        File->Handle = NULL;
        return Translate(Nt);
    }
    File->Writable = Write;
    if (Op == MtkFsOpOpenHint && !MdmFsAppend(Result, Args[2].Data, Args[2].Bytes)) {
        CloseFile(File);
        return MtkFsErrParam;
    }
    return 1 + (int32_t)(File - Store->Files);
}

static int32_t FileSize(HANDLE Handle, uint32_t *Bytes)
{
    FILE_STANDARD_INFORMATION Standard;
    IO_STATUS_BLOCK Io;
    NTSTATUS Status = ZwQueryInformationFile(Handle, &Io, &Standard, sizeof(Standard), FileStandardInformation);
    if (!NT_SUCCESS(Status))
        return Translate(Status);
    if (Standard.Directory || Standard.EndOfFile.QuadPart < 0 || Standard.EndOfFile.QuadPart > MDM_FS_MAX_FILE_BYTES)
        return MtkFsErrParam;
    *Bytes = (uint32_t)Standard.EndOfFile.QuadPart;
    return 0;
}

static int32_t FileOperation(MDM_FS_STORE *Store, uint32_t Op, const MDM_FS_ARG *Args,
                              uint32_t Count, MDM_FS_RESULT *Result)
{
    if (!Count)
        return MtkFsErrParam;
    MDM_FS_FILE *File = HandleAt(Store, &Args[0]);
    if (!File)
        return MtkFsErrBadHandle;
    if (Op == MtkFsOpClose || Op == MtkFsOpFindClose) {
        if (Count != 1)
            return MtkFsErrParam;
        CloseFile(File);
        return 0;
    }
    if (File->Directory)
        return MtkFsErrBadHandle;
    if (Op == MtkFsOpGetFileSize) {
        uint32_t Bytes;
        if (Count != 1)
            return MtkFsErrParam;
        int32_t Status = FileSize(File->Handle, &Bytes);
        return Status ? Status : MdmFsAppendWord(Result, Bytes) ? 0 : MtkFsErrParam;
    }
    uint32_t Arg1, Arg2;
    if (Op == MtkFsOpSeek) {
        if (Count != 3 || !Word(&Args[1], &Arg1) || !Word(&Args[2], &Arg2) || Arg2 > 2)
            return MtkFsErrParam;
        uint32_t Base = Arg2 == 1 ? File->Offset : 0;
        if (Arg2 == 2) {
            int32_t Status = FileSize(File->Handle, &Base);
            if (Status)
                return Status;
        }
        int64_t Next = (int64_t)Base + (int32_t)Arg1;
        if (Next < 0 || Next > MDM_FS_MAX_FILE_BYTES)
            return MtkFsErrParam;
        File->Offset = (uint32_t)Next;
        return (int32_t)Next;
    }
    if (Op == MtkFsOpWrite && !File->Writable)
        return MtkFsErrReadOnly;
    BOOLEAN Writing = Op == MtkFsOpWrite;
    if (Count != (Writing ? 3U : 2U) || !Word(&Args[Writing ? 2 : 1], &Arg1) ||
        Arg1 > MDM_FS_CHUNK_BYTES || Arg1 > MDM_FS_MAX_FILE_BYTES - File->Offset ||
        (Writing && Arg1 > Args[1].Bytes))
        return MtkFsErrParam;
    LARGE_INTEGER Offset = {.QuadPart = File->Offset};
    IO_STATUS_BLOCK Io = {0};
    NTSTATUS Nt = STATUS_SUCCESS;
    if (Arg1) {
        if (Writing)
            Nt = ZwWriteFile(File->Handle, NULL, NULL, NULL, &Io, (PVOID)Args[1].Data, Arg1, &Offset, NULL);
        else
            Nt = ZwReadFile(File->Handle, NULL, NULL, NULL, &Io, Store->Scratch, Arg1, &Offset, NULL);
        if (Nt == STATUS_END_OF_FILE && !Writing) {
            Io.Information = 0;
            Nt = STATUS_SUCCESS;
        }
    }
    if (!NT_SUCCESS(Nt))
        return Translate(Nt);
    if (Io.Information > Arg1)
        return MtkFsErrDevice;
    File->Offset += (uint32_t)Io.Information;
    if (!MdmFsAppendWord(Result, (uint32_t)Io.Information) ||
        (!Writing && !MdmFsAppend(Result, Store->Scratch, (uint32_t)Io.Information)))
        return MtkFsErrParam;
    if (!Writing)
        RtlSecureZeroMemory(Store->Scratch, Io.Information);
    return 0;
}

static int32_t PathOperation(MDM_FS_STORE *Store, uint32_t Op, const MDM_FS_ARG *Args, uint32_t Count)
{
    if (Count != 1)
        return MtkFsErrParam;
    WCHAR Path[MDM_FS_PATH_CHARS];
    int32_t Status = FileName(&Args[0], Path, FALSE);
    if (Status)
        return Status;
    if (!Path[4] && Op != MtkFsOpGetAttributes && Op != MtkFsOpCreateDir)
        return MtkFsErrAccess;
    HANDLE File;
    const BOOLEAN Delete = Op == MtkFsOpRemoveDir || Op == MtkFsOpDelete;
    if (Op == MtkFsOpCreateDir)
        EnsureDrive(Store, Path);
    const ULONG Options = Op == MtkFsOpRemoveDir || Op == MtkFsOpCreateDir ? FILE_DIRECTORY_FILE :
                          Op == MtkFsOpDelete ? FILE_NON_DIRECTORY_FILE : 0;
    NTSTATUS Nt = Open(Store, Path, FILE_READ_ATTRIBUTES | (Delete ? DELETE : 0),
                       Op == MtkFsOpCreateDir ? FILE_OPEN_IF : FILE_OPEN, Options, &File);
    if (!NT_SUCCESS(Nt))
        return Translate(Nt);
    IO_STATUS_BLOCK Io;
    if (Delete) {
        FILE_DISPOSITION_INFORMATION Disposition = {.DeleteFile = TRUE};
        Nt = ZwSetInformationFile(File, &Io, &Disposition, sizeof(Disposition), FileDispositionInformation);
    } else if (Op == MtkFsOpGetAttributes) {
        FILE_BASIC_INFORMATION Info;
        Nt = ZwQueryInformationFile(File, &Io, &Info, sizeof(Info), FileBasicInformation);
        if (NT_SUCCESS(Nt))
            Status = ((Info.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? MTK_FS_ATTR_DIR : 0) |
                     ((Info.FileAttributes & FILE_ATTRIBUTE_READONLY) ? MTK_FS_ATTR_READ_ONLY : 0);
    }
    ZwClose(File);
    return NT_SUCCESS(Nt) ? Status : Translate(Nt);
}

static int32_t Rename(MDM_FS_STORE *Store, const MDM_FS_ARG *Args, uint32_t Count)
{
    if (Count != 2)
        return MtkFsErrParam;
    WCHAR From[MDM_FS_PATH_CHARS], To[MDM_FS_PATH_CHARS];
    int32_t Rc = FileName(&Args[0], From, FALSE);
    if (!Rc)
        Rc = FileName(&Args[1], To, FALSE);
    if (Rc)
        return Rc;
    if (!From[4] || !To[4] || From[3] != To[3])
        return MtkFsErrAccess;
    HANDLE File;
    NTSTATUS Nt = Open(Store, From, DELETE, FILE_OPEN, 0, &File);
    if (!NT_SUCCESS(Nt))
        return Translate(Nt);
    WCHAR *Last = NULL;
    for (WCHAR *At = To; *At; ++At)
        if (*At == L'\\')
            Last = At;
    if (!Last || !Last[1]) {
        ZwClose(File);
        return MtkFsErrAccess;
    }
    *Last = 0;
    HANDLE Target;
    Nt = Open(Store, To, FILE_LIST_DIRECTORY | FILE_ADD_FILE | FILE_ADD_SUBDIRECTORY,
              FILE_OPEN, FILE_DIRECTORY_FILE, &Target);
    if (!NT_SUCCESS(Nt)) {
        ZwClose(File);
        return Translate(Nt);
    }
    UNICODE_STRING Name;
    RtlInitUnicodeString(&Name, Last + 1);
    DECLSPEC_ALIGN(8) uint8_t Buffer[FIELD_OFFSET(FILE_RENAME_INFORMATION, FileName) + sizeof(To)] = {0};
    PFILE_RENAME_INFORMATION Info = (PFILE_RENAME_INFORMATION)Buffer;
    Info->ReplaceIfExists = TRUE;
    Info->FileNameLength = Name.Length;
    Info->RootDirectory = Target;
    RtlCopyMemory(Info->FileName, Name.Buffer, Name.Length);
    IO_STATUS_BLOCK Io;
    Nt = ZwSetInformationFile(File, &Io, Info, FIELD_OFFSET(FILE_RENAME_INFORMATION, FileName) +
                              Info->FileNameLength, FileRenameInformation);
    ZwClose(Target);
    ZwClose(File);
    return Translate(Nt);
}

static int32_t FindNext(MDM_FS_STORE *Store, MDM_FS_FILE *File, uint32_t MaxName, MDM_FS_RESULT *Result)
{
    FILE_DIRECTORY_INFORMATION *Info = (FILE_DIRECTORY_INFORMATION *)Store->Scratch;
    UNICODE_STRING Pattern;
    RtlInitUnicodeString(&Pattern, File->Pattern);
    for (unsigned Skipped = 0; Skipped < 16; ++Skipped) {
        IO_STATUS_BLOCK Io;
        NTSTATUS Nt = ZwQueryDirectoryFile(File->Handle, NULL, NULL, NULL, &Io, Info, sizeof(Store->Scratch),
                      FileDirectoryInformation, TRUE, File->FirstFind ? &Pattern : NULL, File->FirstFind);
        File->FirstFind = FALSE;
        if (!NT_SUCCESS(Nt))
            return Translate(Nt);
        if (Io.Information < FIELD_OFFSET(FILE_DIRECTORY_INFORMATION, FileName))
            return MtkFsErrDevice;
        unsigned NameBytes = Info->FileNameLength;
        if (NameBytes <= 4 && Info->FileName[0] == L'.' && (NameBytes == 2 || Info->FileName[1] == L'.'))
            continue;
        if ((NameBytes & 1) || NameBytes > (MDM_FS_PATH_CHARS - 1) * sizeof(WCHAR) ||
            NameBytes > Io.Information - FIELD_OFFSET(FILE_DIRECTORY_INFORMATION, FileName) ||
            NameBytes / 2 >= MaxName || (Info->FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
            return MtkFsErrParam;
        uint8_t Entry[0x34] = {0};
        Entry[0x0b] = (Info->FileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? MTK_FS_ATTR_DIR : 0;
        if (Info->FileAttributes & FILE_ATTRIBUTE_READONLY)
            Entry[0x0b] |= MTK_FS_ATTR_READ_ONLY;
        Entry[0x0c] = (uint8_t)(NameBytes / 2);
        if (Info->EndOfFile.QuadPart >= 0 && Info->EndOfFile.QuadPart <= MAXULONG)
            MdmFsPut32(Entry + 0x1c, (uint32_t)Info->EndOfFile.QuadPart);
        Info->FileName[NameBytes / 2] = 0;
        return MdmFsAppend(Result, Entry, sizeof(Entry)) &&
               MdmFsAppend(Result, Info->FileName, NameBytes + sizeof(WCHAR)) ? 0 : MtkFsErrParam;
    }
    return MtkFsErrNoMoreFiles;
}

static int32_t Find(MDM_FS_STORE *Store, uint32_t Op, const MDM_FS_ARG *Args, uint32_t Count,
                     MDM_FS_RESULT *Result)
{
    uint32_t MaxName;
    if (Op == MtkFsOpFindNext) {
        if (Count != 2 || !Word(&Args[1], &MaxName))
            return MtkFsErrParam;
        MDM_FS_FILE *File = HandleAt(Store, &Args[0]);
        return File && File->Directory ? FindNext(Store, File, MaxName, Result) : MtkFsErrBadHandle;
    }
    if (Count != 4 || Args[1].Bytes != 1 || Args[2].Bytes != 1 || !Word(&Args[3], &MaxName))
        return MtkFsErrParam;
    WCHAR Path[MDM_FS_PATH_CHARS];
    int32_t Rc = FileName(&Args[0], Path, TRUE);
    if (Rc)
        return Rc;
    MDM_FS_FILE *File = FreeHandle(Store);
    if (!File)
        return MtkFsErrTooManyFiles;
    WCHAR *Last = NULL;
    for (WCHAR *At = Path; *At; ++At)
        if (*At == L'\\')
            Last = At;
    if (!Last || !Last[1])
        return MtkFsErrParam;
    RtlCopyMemory(File->Pattern, Last + 1, (wcslen(Last + 1) + 1) * sizeof(WCHAR));
    *Last = 0;
    NTSTATUS Nt = Open(Store, Path, FILE_LIST_DIRECTORY, FILE_OPEN, FILE_DIRECTORY_FILE, &File->Handle);
    if (!NT_SUCCESS(Nt)) {
        File->Handle = NULL;
        return Translate(Nt);
    }
    File->FirstFind = File->Directory = TRUE;
    Rc = FindNext(Store, File, MaxName, Result);
    if (Rc) {
        CloseFile(File);
        return Rc;
    }
    return 1 + (int32_t)(File - Store->Files);
}

int32_t MdmFsDispatch(void *Context, uint32_t Op, const MDM_FS_ARG *Args,
                       uint32_t Count, MDM_FS_RESULT *Result)
{
    MDM_FS_STORE *Store = Context;
    switch (Op) {
    case MtkFsOpOpen:
    case MtkFsOpOpenHint:
        return OpenFile(Store, Op, Args, Count, Result);
    case MtkFsOpRead:
    case MtkFsOpWrite:
    case MtkFsOpSeek:
    case MtkFsOpClose:
    case MtkFsOpFindClose:
    case MtkFsOpGetFileSize:
        return FileOperation(Store, Op, Args, Count, Result);
    case MtkFsOpGetAttributes:
    case MtkFsOpCreateDir:
    case MtkFsOpRemoveDir:
    case MtkFsOpDelete:
        return PathOperation(Store, Op, Args, Count);
    case MtkFsOpRename:
        return Rename(Store, Args, Count);
    case MtkFsOpFindFirst:
    case MtkFsOpFindNext:
        return Find(Store, Op, Args, Count, Result);
    case MtkFsOpCloseAll:
    case MtkFsOpShutdown:
        if (Count)
            return MtkFsErrParam;
        MdmFsCloseFiles(Store);
        return 0;
    case MtkFsOpLockFat:
    case MtkFsOpClearDiskFlag:
    case MtkFsOpSetDiskFlag:
        return 0;
    case MtkFsOpUnlockAll:
        return 1;
    default:
        return MtkFsErrUnsupported;
    }
}
