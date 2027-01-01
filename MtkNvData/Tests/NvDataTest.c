/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* MtkNvData.c on a small model of Windows: disks that appear late or refuse,
 * a volume with handles, sharing rules and a disk cache, a clock. Any call can
 * fail, cancel the work or be the last one before a power loss.
 * NvDataTest SOURCE IMAGES: SOURCE holds the folders nvdata, protect1,
 * protect2 and nvcfg, IMAGES their ext4 images and a few broken ones. */
#include "../MtkNvData.c"
#include <dirent.h>
#include <fcntl.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(C) do { if (!(C)) { fprintf(stderr, "NvDataTest.c:%d: %s (call %u)\n", __LINE__, #C, Calls); \
                                  abort(); } } while (0)
#define STATUS_FILE_IS_A_DIRECTORY ((NTSTATUS)0xc00000ba)

/* What can hit a call */
static ULONG Calls, FailAt, CancelAt, CrashAt;
static jmp_buf Crash;
static KEVENT Cancel;

static BOOLEAN Hit(void)
{
    ++Calls;
    if (Calls == CrashAt)
        longjmp(Crash, 1);
    if (Calls == CancelAt)
        Cancel.State = 1;
    return Calls == FailAt;
}

/* Pool */
static struct { void *Block; } Pool[64];
static ULONG Blocks;

PVOID ExAllocatePool2(ULONGLONG Flags, SIZE_T Bytes, ULONG Tag)
{
    void *Block;
    CHECK(Flags == POOL_FLAG_PAGED && Bytes && Tag == NV_TAG);
    if (Hit())
        return NULL;
    CHECK(Blocks < RTL_NUMBER_OF(Pool) && !posix_memalign(&Block, Bytes >= PAGE_SIZE ? PAGE_SIZE : 16, Bytes));
    Pool[Blocks++].Block = Block;
    return memset(Block, 0, Bytes);
}

void ExFreePool(PVOID Block)
{
    ULONG Index = 0;
    while (Index < Blocks && Pool[Index].Block != Block)
        ++Index;
    CHECK(Index < Blocks);
    Pool[Index] = Pool[--Blocks];
    free(Block);
}

/* Disks */
enum { DISKS = 6, STOCK = 5, NAMES = 240 };
typedef struct { const WCHAR *Name; const char *Image; UCHAR *Data; ULONGLONG Start, Bytes; } PART;
static struct {
    BOOLEAN Present;
    NTSTATUS Open, Layout;
    ULONG Style, Parts, Sector;
    PART Part[NAMES];
} Disks[DISKS];
static ULONG DiskOpens;

/* The volume: node 0 is the store. State: 0 in the file cache, 1 in the disk's cache, 2 safe. */
enum { NODES = 400, HANDLES = 40, DISK_HANDLE = 1000 };
typedef struct {
    BOOLEAN Used, Folder, ReadOnly;
    int Parent, State, Was; /* Was: the state of a rename from OldName, -1 = none */
    WCHAR Name[256], OldName[16];
    UCHAR *Data;
    ULONG Bytes;
    LONGLONG Accessed, Written, Changed;
} NODE;
static NODE Nodes[NODES];
static struct { BOOLEAN Used, Doomed; int Node, Phase; ACCESS_MASK Access; WCHAR Last[256]; } Handles[HANDLES];
static int LastWritten = -1;
static ULONGLONG Now, ScannerUntil; /* 100 ns; a scanner has a new file open until then */
static NTSTATUS MarkStatus;         /* of opening a mark */

static WCHAR Up(WCHAR C) { return (C >= 'a' && C <= 'z') || (C >= 0xe0 && C <= 0xfe && C != 0xf7) ? C - 0x20 : C; }

static int Order(const WCHAR *A, const WCHAR *B)
{
    while (*A && Up(*A) == Up(*B))
        ++A, ++B;
    return (int)Up(*A) - (int)Up(*B);
}

static int Lookup(int Parent, const WCHAR *Name)
{
    for (int Index = 1; Index < NODES; ++Index)
        if (Nodes[Index].Used && Nodes[Index].Parent == Parent && !Order(Nodes[Index].Name, Name))
            return Index;
    return -1;
}

static int NewNode(int Parent, const WCHAR *Name, BOOLEAN Folder)
{
    int Index = 1;
    while (Nodes[Index].Used)
        CHECK(++Index < NODES);
    Nodes[Index] = (NODE){.Used = TRUE, .Folder = Folder, .Parent = Parent, .Was = -1};
    for (ULONG At = 0; (Nodes[Index].Name[At] = Name[At]); ++At)
        CHECK(At < 254 || !Name[At + 1]);
    return Index;
}

static void SetData(int Node, const void *Data, ULONG At, ULONG Bytes)
{
    NODE *N = &Nodes[Node];
    if (At + Bytes > N->Bytes) {
        CHECK((N->Data = realloc(N->Data, At + Bytes)));
        memset(N->Data + N->Bytes, 0xee, At + Bytes - N->Bytes);
        N->Bytes = At + Bytes;
    }
    memcpy(N->Data + At, Data, Bytes);
    N->State = 0;
    N->Written = N->Changed = (LONGLONG)Now;
}

static void Remove(int Node)
{
    for (int Index = 1; Index < NODES; ++Index)
        if (Nodes[Index].Used && Nodes[Index].Parent == Node)
            Remove(Index);
    free(Nodes[Node].Data);
    Nodes[Node] = (NODE){0};
}

static HANDLE NewHandle(int Node, ACCESS_MASK Access)
{
    int Index = 0;
    while (Handles[Index].Used)
        CHECK(++Index < HANDLES);
    Handles[Index].Used = TRUE;
    Handles[Index].Doomed = FALSE;
    Handles[Index].Node = Node;
    Handles[Index].Phase = 0;
    Handles[Index].Access = Access;
    Handles[Index].Last[0] = 0;
    return (HANDLE)(uintptr_t)(0x4000 + Index * 4);
}

#define OPENED(Handle) (*({ const uintptr_t N_ = ((uintptr_t)(Handle) - 0x4000) / 4; \
                            CHECK(N_ < HANDLES && Handles[N_].Used); &Handles[N_]; }))

NTSTATUS ZwOpenFile(HANDLE *File, ACCESS_MASK Access, OBJECT_ATTRIBUTES *Attributes, IO_STATUS_BLOCK *Io, ULONG Share,
                    ULONG Options)
{
    const PCWSTR Link = Attributes->ObjectName->Buffer;
    const ULONG Disk = (ULONG)(Link[4] - '0');
    CHECK(Io && Access == (FILE_READ_DATA | SYNCHRONIZE) && Share == (FILE_SHARE_READ | FILE_SHARE_WRITE) &&
          Options == (FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE) && !Attributes->RootDirectory &&
          Attributes->Attributes == (OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE) && Disk < DISKS && Disks[Disk].Present);
    if (Hit())
        return STATUS_IO_DEVICE_ERROR;
    if (Disks[Disk].Open)
        return Disks[Disk].Open;
    ++DiskOpens;
    *File = NewHandle(DISK_HANDLE + (int)Disk, Access);
    return STATUS_SUCCESS;
}

NTSTATUS ZwDeviceIoControlFile(HANDLE File, HANDLE Event, PVOID Apc, PVOID Context, IO_STATUS_BLOCK *Io, ULONG Code,
                               PVOID In, ULONG InBytes, PVOID Out, ULONG OutBytes)
{
    const int Disk = OPENED(File).Node - DISK_HANDLE;
    DRIVE_LAYOUT_INFORMATION_EX *Layout = Out;
    CHECK(Disk >= 0 && Code == IOCTL_DISK_GET_DRIVE_LAYOUT_EX && !Event && !Apc && !Context && !In && !InBytes);
    if (Hit())
        return STATUS_IO_DEVICE_ERROR;
    if (Disks[Disk].Layout)
        return Disks[Disk].Layout;
    const ULONG Bytes = (ULONG)(offsetof(DRIVE_LAYOUT_INFORMATION_EX, PartitionEntry) +
                                Disks[Disk].Parts * sizeof(PARTITION_INFORMATION_EX));
    if (OutBytes < Bytes)
        return OutBytes < 40000 ? STATUS_BUFFER_TOO_SMALL : STATUS_INFO_LENGTH_MISMATCH;
    *Layout = (DRIVE_LAYOUT_INFORMATION_EX){.PartitionStyle = Disks[Disk].Style, .PartitionCount = Disks[Disk].Parts};
    for (ULONG Index = 0; Index < Disks[Disk].Parts; ++Index) {
        const PART *P = &Disks[Disk].Part[Index];
        PARTITION_INFORMATION_EX *E = &Layout->PartitionEntry[Index];
        *E = (PARTITION_INFORMATION_EX){.PartitionStyle = (int)Disks[Disk].Style,
                                        .StartingOffset.QuadPart = (LONGLONG)P->Start,
                                        .PartitionLength.QuadPart = (LONGLONG)P->Bytes};
        memset(E->Gpt.Name, 0x55, sizeof(E->Gpt.Name)); /* nothing promises zeros behind the name's end */
        for (ULONG At = 0; At < 36 && (E->Gpt.Name[At] = P->Name[At]); ++At) {
        }
    }
    Io->Information = Bytes;
    return STATUS_SUCCESS;
}

NTSTATUS ZwReadFile(HANDLE File, HANDLE Event, PVOID Apc, PVOID Context, IO_STATUS_BLOCK *Io, PVOID Data, ULONG Bytes,
                    PLARGE_INTEGER Offset, ULONG *Key)
{
    const int Node = OPENED(File).Node;
    const ULONGLONG At = (ULONGLONG)Offset->QuadPart;
    CHECK(!Event && !Apc && !Context && !Key && OPENED(File).Access & FILE_READ_DATA);
    if (Hit())
        return STATUS_IO_DEVICE_ERROR;
    if (Node < DISK_HANDLE) {
        const NODE *N = &Nodes[Node];
        if (At >= N->Bytes)
            return STATUS_END_OF_FILE;
        Io->Information = min(Bytes, N->Bytes - At);
        memcpy(Data, N->Data + At, Io->Information);
        return STATUS_SUCCESS;
    }
    const ULONG Sector = Disks[Node - DISK_HANDLE].Sector;
    CHECK(Bytes && !(At % Sector) && !(Bytes % Sector) && !((uintptr_t)Data % PAGE_SIZE));
    for (ULONG Index = 0; Index < Disks[Node - DISK_HANDLE].Parts; ++Index) {
        const PART *P = &Disks[Node - DISK_HANDLE].Part[Index];
        if (P->Data && At >= P->Start && Bytes <= P->Bytes && At - P->Start <= P->Bytes - Bytes) {
            memcpy(Data, P->Data + (At - P->Start), Bytes);
            Io->Information = Bytes;
            return STATUS_SUCCESS;
        }
    }
    CHECK(!"a read outside the partitions");
    return STATUS_SUCCESS;
}

NTSTATUS ZwCreateFile(HANDLE *File, ACCESS_MASK Access, OBJECT_ATTRIBUTES *Attributes, IO_STATUS_BLOCK *Io,
                      PLARGE_INTEGER Allocation, ULONG FileAttributes, ULONG Share, ULONG Disposition, ULONG Options,
                      PVOID Ea, ULONG EaBytes)
{
    const PCWSTR Name = Attributes->ObjectName->Buffer;
    const int Parent = OPENED(Attributes->RootDirectory).Node;
    const BOOLEAN Folder = (Options & FILE_DIRECTORY_FILE) != 0;
    CHECK(Io && !Allocation && !Ea && !EaBytes && FileAttributes == FILE_ATTRIBUTE_NORMAL && Access & SYNCHRONIZE &&
          Share == (FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE) &&
          Attributes->Attributes == (OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE | OBJ_DONT_REPARSE) &&
          Options == (FILE_SYNCHRONOUS_IO_NONALERT | (Folder ? FILE_DIRECTORY_FILE : FILE_NON_DIRECTORY_FILE)));
    if (Hit())
        return STATUS_IO_DEVICE_ERROR;
    CHECK(*Name && wcslen(Name) <= 255);
    for (PCWSTR C = Name; *C; ++C)
        if (*C < 0x20 || (*C < 0x80 && strchr("\"*/:<>?\\|", *C)))
            return STATUS_OBJECT_NAME_INVALID;
    int Node = Lookup(Parent, Name);
    if (Node < 0 && Disposition == FILE_OPEN)
        return STATUS_OBJECT_NAME_NOT_FOUND;
    if (Node >= 0 && Disposition == FILE_CREATE)
        return STATUS_OBJECT_NAME_COLLISION;
    if (Node >= 0 && Nodes[Node].Folder != Folder)
        return Folder ? STATUS_NOT_A_DIRECTORY : STATUS_FILE_IS_A_DIRECTORY;
    if (MarkStatus && wcslen(Name) > 9)
        return MarkStatus;
    if (Node >= 0 && Nodes[Node].ReadOnly && Access & FILE_WRITE_DATA)
        return STATUS_ACCESS_DENIED;
    if (Node < 0) {
        Node = NewNode(Parent, Name, Folder);
    } else if (Disposition == FILE_OVERWRITE_IF) {
        Nodes[Node].Bytes = 0;
        Nodes[Node].State = 0;
    }
    *File = NewHandle(Node, Access);
    return STATUS_SUCCESS;
}

NTSTATUS ZwWriteFile(HANDLE File, HANDLE Event, PVOID Apc, PVOID Context, IO_STATUS_BLOCK *Io, PVOID Data, ULONG Bytes,
                     PLARGE_INTEGER Offset, ULONG *Key)
{
    const int Node = OPENED(File).Node;
    CHECK(Node < DISK_HANDLE && !Nodes[Node].Folder && !Event && !Apc && !Context && !Key && Bytes &&
          OPENED(File).Access & FILE_WRITE_DATA);
    if (Hit())
        return STATUS_IO_DEVICE_ERROR;
    SetData(Node, Data, (ULONG)Offset->QuadPart, Bytes);
    LastWritten = Node;
    Io->Information = Bytes;
    return STATUS_SUCCESS;
}

/* A flush writes what the cache holds of this one file. Without NO_SYNC the
 * disk then empties its own cache, which also holds what was flushed before. */
NTSTATUS ZwFlushBuffersFileEx(HANDLE File, ULONG Flags, PVOID Parameters, ULONG Bytes, IO_STATUS_BLOCK *Io)
{
    NODE *N = &Nodes[OPENED(File).Node];
    CHECK(Io && !Parameters && !Bytes && (!Flags || Flags == FLUSH_FLAGS_NO_SYNC));
    if (Hit())
        return STATUS_IO_DEVICE_ERROR;
    if (!(OPENED(File).Access & FILE_WRITE_DATA))
        return STATUS_ACCESS_DENIED;
    N->State = N->State ? N->State : 1;
    N->Was = N->Was ? N->Was : 1;
    for (int Index = 1; !Flags && Index < NODES; ++Index) {
        Nodes[Index].State = Nodes[Index].State ? 2 : 0;
        Nodes[Index].Was = Nodes[Index].Was > 0 ? 2 : Nodes[Index].Was;
    }
    return STATUS_SUCCESS;
}

NTSTATUS ZwFlushBuffersFile(HANDLE File, IO_STATUS_BLOCK *Io) { return ZwFlushBuffersFileEx(File, 0, NULL, 0, Io); }

static BOOLEAN Below(int Node, int Folder)
{
    while (Node && Node < DISK_HANDLE)
        if ((Node = Nodes[Node].Parent) == Folder)
            return TRUE;
    return FALSE;
}

static BOOLEAN Empty(int Folder)
{
    for (int Index = 1; Index < NODES; ++Index)
        if (Nodes[Index].Used && Nodes[Index].Parent == Folder)
            return FALSE;
    return TRUE;
}

NTSTATUS ZwSetInformationFile(HANDLE File, IO_STATUS_BLOCK *Io, PVOID Info, ULONG Bytes, FILE_INFORMATION_CLASS Class)
{
    const int Node = OPENED(File).Node;
    const ACCESS_MASK Access = OPENED(File).Access;
    NODE *N = &Nodes[Node];
    CHECK(Io && Node && Node < DISK_HANDLE);
    if (Hit())
        return STATUS_IO_DEVICE_ERROR;
    if (Class == FileBasicInformation) {
        const FILE_BASIC_INFORMATION *Basic = Info;
        CHECK(Bytes == sizeof(*Basic) && Access & FILE_WRITE_ATTRIBUTES && !Basic->CreationTime.QuadPart);
        N->Accessed = Basic->LastAccessTime.QuadPart;
        N->Written = Basic->LastWriteTime.QuadPart;
        N->Changed = Basic->ChangeTime.QuadPart;
        CHECK(!(Basic->FileAttributes & ~FILE_ATTRIBUTE_READONLY));
        N->ReadOnly = Basic->FileAttributes ? TRUE : N->ReadOnly;
        return STATUS_SUCCESS;
    }
    if (!(Access & DELETE))
        return STATUS_ACCESS_DENIED;
    if (Class == FileDispositionInformationEx) {
        const ULONG Flags = ((FILE_DISPOSITION_INFORMATION_EX *)Info)->Flags;
        CHECK(Bytes == 4 && Flags & FILE_DISPOSITION_DELETE && Flags & FILE_DISPOSITION_POSIX_SEMANTICS);
        if (N->ReadOnly && !(Flags & FILE_DISPOSITION_IGNORE_READONLY_ATTRIBUTE))
            return STATUS_CANNOT_DELETE;
        if (N->Folder && !Empty(Node))
            return STATUS_DIRECTORY_NOT_EMPTY;
        OPENED(File).Doomed = TRUE;
        return STATUS_SUCCESS;
    }
    const FILE_RENAME_INFORMATION *Rename = Info;
    WCHAR Name[256] = {0};
    CHECK(Class == FileRenameInformation && Bytes >= sizeof(*Rename) + Rename->FileNameLength &&
          !Rename->RootDirectory && !Rename->ReplaceIfExists);
    memcpy(Name, Rename->FileName, Rename->FileNameLength);
    if (Lookup(N->Parent, Name) >= 0)
        return STATUS_OBJECT_NAME_COLLISION;
    for (ULONG Index = 0; Index < HANDLES; ++Index)
        if (Handles[Index].Used && Below(Handles[Index].Node, Node))
            return STATUS_ACCESS_DENIED;
    if (Now < ScannerUntil)
        return STATUS_ACCESS_DENIED;
    memcpy(N->OldName, N->Name, sizeof(N->OldName));
    memcpy(N->Name, Name, sizeof(Name));
    N->Was = 0;
    return STATUS_SUCCESS;
}

NTSTATUS ZwQueryDirectoryFile(HANDLE File, HANDLE Event, PVOID Apc, PVOID Context, IO_STATUS_BLOCK *Io, PVOID Info,
                              ULONG Bytes, FILE_INFORMATION_CLASS Class, BOOLEAN Single, UNICODE_STRING *Name,
                              BOOLEAN Restart)
{
    typeof(Handles[0]) *H = &OPENED(File);
    FILE_DIRECTORY_INFORMATION *Found = Info;
    CHECK(Io && !Event && !Apc && !Context && Class == FileDirectoryInformation && Single && !Name && !Restart &&
          H->Access & FILE_LIST_DIRECTORY && Nodes[H->Node].Folder);
    if (Hit())
        return STATUS_IO_DEVICE_ERROR;
    int Next = -1;
    const WCHAR *Text = H->Phase == 0 ? L"." : L"..";
    if (H->Phase == 2) {
        for (int Index = 1; Index < NODES; ++Index)
            if (Nodes[Index].Used && Nodes[Index].Parent == H->Node && Order(Nodes[Index].Name, H->Last) > 0 &&
                (Next < 0 || Order(Nodes[Index].Name, Nodes[Next].Name) < 0))
                Next = Index;
        if (Next < 0)
            return STATUS_NO_MORE_FILES;
        memcpy(H->Last, Nodes[Next].Name, sizeof(H->Last));
        Text = H->Last;
    } else {
        ++H->Phase;
    }
    const ULONG Length = (ULONG)(wcslen(Text) * sizeof(WCHAR));
    CHECK(FIELD_OFFSET(FILE_DIRECTORY_INFORMATION, FileName) + Length <= Bytes);
    memset(Info, 0x55, Bytes);
    Found->FileAttributes = Next < 0 || Nodes[Next].Folder ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
    Found->FileNameLength = Length;
    memcpy(Found->FileName, Text, Length);
    return STATUS_SUCCESS;
}

NTSTATUS ZwClose(HANDLE File)
{
    const int Node = OPENED(File).Node;
    if (OPENED(File).Doomed)
        Remove(Node);
    OPENED(File).Used = FALSE;
    return STATUS_SUCCESS;
}

/* Events, time and the arrival of disks */
static DRIVER_NOTIFICATION_CALLBACK_ROUTINE *Callback;
static PVOID CallbackContext;
static ULONG Registrations;
static struct { ULONGLONG Time; int Disk; } Plan[4]; /* Disk -1: cancel */
static ULONG Plans;

void KeInitializeEvent(PKEVENT Event, int Type, BOOLEAN State) { *Event = (KEVENT){Type, State}; }
LONG KeSetEvent(PKEVENT Event, int Increment, BOOLEAN Wait) { CHECK(!Increment && !Wait); Event->State = 1; return 0; }
LONG KeReadStateEvent(PKEVENT Event) { (void)Hit(); return Event->State; }
ULONGLONG KeQueryInterruptTime(void) { return Now; }

static void Arrive(int Disk)
{
    Disks[Disk].Present = TRUE;
    for (int Twice = 0; Callback && Twice < 2; ++Twice)
        CHECK(!Callback(NULL, CallbackContext));
}

static void Advance(ULONGLONG To)
{
    if (!Plans || Plan[0].Time > To) {
        Now = To;
        return;
    }
    const int Disk = Plan[0].Disk;
    Now = Plan[0].Time;
    memmove(Plan, Plan + 1, --Plans * sizeof(Plan[0]));
    if (Disk < 0)
        Cancel.State = 1;
    else
        Arrive(Disk);
}

NTSTATUS KeWaitForMultipleObjects(ULONG Count, PVOID Events[], int Type, int Reason, int Mode, BOOLEAN Alertable,
                                  PLARGE_INTEGER Timeout, PVOID WaitBlocks)
{
    const ULONGLONG End = Now + (ULONGLONG)-Timeout->QuadPart;
    CHECK(Type == WaitAny && Reason == Executive && Mode == KernelMode && !Alertable && !WaitBlocks &&
          Timeout->QuadPart <= 0);
    for (;;) {
        for (ULONG Index = 0; Index < Count; ++Index) {
            KEVENT *Event = Events[Index];
            if (Event->State) {
                Event->State = Event->Type == NotificationEvent;
                return (NTSTATUS)Index;
            }
        }
        if (Now >= End)
            return STATUS_TIMEOUT;
        Advance(End);
    }
}

NTSTATUS KeDelayExecutionThread(int Mode, BOOLEAN Alertable, PLARGE_INTEGER Interval)
{
    const ULONGLONG End = Now + (ULONGLONG)-Interval->QuadPart;
    CHECK(Mode == KernelMode && !Alertable && Interval->QuadPart < 0);
    while (Now < End)
        Advance(End);
    return STATUS_SUCCESS;
}

void RtlInitUnicodeString(UNICODE_STRING *String, PCWSTR Text)
{
    String->Buffer = (PWSTR)Text;
    String->Length = (USHORT)(wcslen(Text) * sizeof(WCHAR));
    String->MaximumLength = (USHORT)(String->Length + sizeof(WCHAR));
}

NTSTATUS IoGetDeviceInterfaces(const GUID *Class, PDEVICE_OBJECT Pdo, ULONG Flags, PZZWSTR *Links)
{
    CHECK(Class == &GUID_DEVINTERFACE_DISK && !Pdo && !Flags);
    WCHAR *To = ExAllocatePool2(POOL_FLAG_PAGED, 6 * DISKS * sizeof(WCHAR) + sizeof(WCHAR), NV_TAG);
    if (!To)
        return STATUS_INSUFFICIENT_RESOURCES;
    *Links = To;
    for (WCHAR Disk = 0; Disk < DISKS; ++Disk)
        if (Disks[Disk].Present) {
            memcpy(To, L"DISK0", 12);
            To[4] += Disk;
            To += 6;
        }
    return STATUS_SUCCESS;
}

NTSTATUS IoRegisterPlugPlayNotification(int Category, ULONG Flags, PVOID Data, PDRIVER_OBJECT Driver,
                                        DRIVER_NOTIFICATION_CALLBACK_ROUTINE *Routine, PVOID Context, PVOID *Entry)
{
    CHECK(Category == EventCategoryDeviceInterfaceChange && Data == &GUID_DEVINTERFACE_DISK && Driver && !Callback &&
          Flags == PNPNOTIFY_DEVICE_INTERFACE_INCLUDE_EXISTING_INTERFACES);
    if (Hit())
        return STATUS_INSUFFICIENT_RESOURCES;
    Callback = Routine;
    CallbackContext = Context;
    ++Registrations;
    for (int Disk = 0; Disk < DISKS; ++Disk)
        if (Disks[Disk].Present)
            Arrive(Disk);
    *Entry = &Callback;
    return STATUS_SUCCESS;
}

NTSTATUS IoUnregisterPlugPlayNotificationEx(PVOID Entry)
{
    CHECK(Entry == &Callback && Callback);
    Callback = NULL;
    return STATUS_SUCCESS;
}

/* The test */
static const char *Source;
static HANDLE Store;
static MTK_NV_REPORT Report;
static struct DRIVER_OBJECT { int Dummy; } Driver;

static void *MapFile(const char *Folder, const char *Name, ULONGLONG *Bytes)
{
    char Path[4096];
    struct stat Info;
    snprintf(Path, sizeof(Path), "%s/%s", Folder, Name);
    const int File = open(Path, O_RDONLY);
    CHECK(File >= 0 && !fstat(File, &Info));
    *Bytes = (ULONGLONG)Info.st_size;
    void *Data = mmap(NULL, *Bytes, PROT_READ, MAP_PRIVATE, File, 0);
    CHECK(Data != MAP_FAILED);
    close(File);
    return Data;
}

static PART *Part(ULONG Disk, const WCHAR *Name)
{
    for (ULONG Index = 0; Index < Disks[Disk].Parts; ++Index)
        if (!wcscmp(Disks[Disk].Part[Index].Name, Name))
            return &Disks[Disk].Part[Index];
    CHECK(!"partition");
    return NULL;
}

static PART *AddPart(ULONG Disk, const WCHAR *Name, void *Data, ULONGLONG Bytes)
{
    static ULONGLONG Next = 1 << 20;
    PART *P = &Disks[Disk].Part[Disks[Disk].Parts++];
    *P = (PART){.Name = Name, .Data = Data, .Start = Next, .Bytes = Bytes};
    Next += (Bytes + 0xfffff) & ~0xfffffULL;
    return P;
}

static void MakeDisks(const char *Images)
{
    static const WCHAR *const Near[] = {L"nvdata2", L"nvdat", L"NVDATA", L"protect", L"nvcf", L"",
                                        L"nvdata_with_a_name_of_36_characters_"};
    ULONGLONG Bytes;
    for (ULONG Disk = 0; Disk < DISKS; ++Disk) {
        Disks[Disk].Style = PARTITION_STYLE_GPT;
        Disks[Disk].Sector = 4096;
    }
    AddPart(0, L"EFI system partition", NULL, 1 << 28); /* the card with Windows */
    AddPart(0, L"Basic data partition", NULL, 1ULL << 36);
    Disks[1].Style = PARTITION_STYLE_MBR;
    for (ULONG Index = 0; Index < RTL_NUMBER_OF(Needed); ++Index)
        AddPart(1, Needed[Index], NULL, 1 << 20);
    Disks[2].Open = STATUS_DEVICE_NOT_READY;
    Disks[3].Layout = STATUS_IO_DEVICE_ERROR;
    for (ULONG Index = 0; Index < 3; ++Index) /* no nvcfg */
        AddPart(4, Needed[Index], NULL, 1 << 20);
    for (ULONG Index = 0; Index < 230; ++Index)
        AddPart(STOCK, Near[Index % RTL_NUMBER_OF(Near)], NULL, 1 << 20);
    void *Data = MapFile(Images, "nvdata.img", &Bytes);
    AddPart(STOCK, L"nvdata", Data, Bytes);
    Data = MapFile(Images, "protect1.img", &Bytes);
    AddPart(STOCK, L"protect1", Data, Bytes);
    Data = MapFile(Images, "protect2.img", &Bytes);
    AddPart(STOCK, L"protect2", Data, Bytes);
    Data = MapFile(Images, "nvcfg.img", &Bytes);
    AddPart(STOCK, L"nvcfg", Data, Bytes);
    UCHAR *Pattern = malloc(5 * 4096 + 3 * 512);
    for (ULONG Index = 0; Index < 5 * 4096 + 3 * 512; ++Index)
        Pattern[Index] = (UCHAR)(Index * 7 + Index / 251);
    AddPart(STOCK, L"md1img_a", Pattern, 5 * 4096 + 3 * 512);
}

/* The store as the driver without an import left it, and two foreign drives. */
static void MakeStore(void)
{
    for (int Index = 1; Index < NODES; ++Index)
        if (Nodes[Index].Used && !Nodes[Index].Parent)
            Remove(Index);
    memset(Handles, 0, sizeof(Handles));
    Nodes[0] = (NODE){.Used = TRUE, .Folder = TRUE, .State = 2, .Was = -1};
    Store = NewHandle(0, 0);
    for (ULONG Index = 0; Index < 8; ++Index) {
        WCHAR Name[] = L"MD-?";
        Name[3] = L"OQSUVXYZ"[Index];
        const int Folder = NewNode(0, Name, TRUE);
        if (Index == 2 || Index == 4)
            continue;
        const int Deep = NewNode(NewNode(Folder, L"NVRAM", TRUE), L"NVD_DATA", TRUE);
        const int File = NewNode(Deep, L"MADE_BY_AN_EMPTY_MODEM", FALSE);
        SetData(File, Name, 0, 8);
        Nodes[File].ReadOnly = TRUE;
        SetData(NewNode(Folder, L"md", FALSE), "old", 0, 3);
    }
    for (int Index = 1; Index < NODES; ++Index)
        Nodes[Index].State = 2;
    LastWritten = -1;
    Plans = 0;
    ScannerUntil = Now = 0;
    MarkStatus = 0;
    Cancel = (KEVENT){NotificationEvent, 0};
    Calls = FailAt = CancelAt = CrashAt = Registrations = DiskOpens = 0;
}

/* mke2fs gives the root of a partition its own times and a lost+found. */
static BOOLEAN Same(int Node, const char *Path, BOOLEAN Root)
{
    struct stat Info;
    ULONG Count = 0;
    const NODE *N = &Nodes[Node];
    CHECK(!lstat(Path, &Info));
    if (N->Folder != S_ISDIR(Info.st_mode) ||
        (!Root && (N->Written != (Info.st_mtime + 11644473600LL) * 10000000 ||
                   N->Changed != (Info.st_ctime + 11644473600LL) * 10000000)) ||
        N->ReadOnly != (Info.st_mode & 0444 && !(Info.st_mode & 0333)))
        return FALSE;
    if (!N->Folder) {
        UCHAR *Data = malloc((size_t)Info.st_size + 1);
        const int File = open(Path, O_RDONLY);
        CHECK(File >= 0 && read(File, Data, (size_t)Info.st_size) == Info.st_size);
        close(File);
        const BOOLEAN Equal = N->Bytes == Info.st_size && (!N->Bytes || !memcmp(Data, N->Data, N->Bytes));
        free(Data);
        return Equal;
    }
    BOOLEAN Equal = TRUE;
    DIR *Folder = opendir(Path);
    CHECK(Folder);
    for (struct dirent *E; Equal && (E = readdir(Folder)); ) {
        char Child[4096];
        WCHAR Name[256] = {0};
        if (!strcmp(E->d_name, ".") || !strcmp(E->d_name, "..") || E->d_type == DT_LNK)
            continue;
        for (ULONG At = 0; E->d_name[At]; ++At) /* the names of the test files use these three */
            Name[At] = (UCHAR)E->d_name[At] == ':' || (UCHAR)E->d_name[At] == '?' || (UCHAR)E->d_name[At] == 1 ?
                       0xf000 | E->d_name[At] : (UCHAR)E->d_name[At];
        snprintf(Child, sizeof(Child), "%s/%s", Path, E->d_name);
        const int Found = Lookup(Node, Name);
        Equal = Found >= 0 && !wcscmp(Nodes[Found].Name, Name) && Same(Found, Child, FALSE);
        ++Count;
    }
    closedir(Folder);
    for (int Index = 1; Index < NODES; ++Index)
        Count -= Nodes[Index].Used && Nodes[Index].Parent == Node;
    return Equal && Count + Root == 0;
}

static ULONG Vacant; /* the drives whose folder the partition lacks */

static BOOLEAN Complete(ULONG Drive)
{
    static const char *const Folders[] = {"nvdata/md", "nvdata/md_cmn", "protect1/md", "protect2/md", "nvcfg"};
    char Path[4096];
    const int Node = Lookup(0, Drives[Drive].Name);
    if (Vacant >> Drive & 1)
        return Node > 0 && Nodes[Node].Folder && !Nodes[Node].ReadOnly && Empty(Node);
    snprintf(Path, sizeof(Path), "%s/%s", Source, Folders[Drive]);
    return Node > 0 && Same(Node, Path, Drive == 4);
}

static BOOLEAN Marked(ULONG Drive)
{
    const ULONG Mark = NV_MARK;
    const int Node = Lookup(0, Drives[Drive].Mark);
    return Node > 0 && Nodes[Node].Bytes == 4 && !memcmp(Nodes[Node].Data, &Mark, 4);
}

static void CheckStore(BOOLEAN All)
{
    ULONG Handle = 0;
    for (ULONG Index = 0; Index < HANDLES; ++Index)
        Handle += Handles[Index].Used;
    CHECK(Handle == 1 && !Blocks && !Callback);
    for (ULONG Drive = 0; Drive < MTK_NV_DRIVES; ++Drive) {
        CHECK(!Marked(Drive) || Complete(Drive));
        CHECK(!All || (Marked(Drive) && Lookup(0, Drives[Drive].Temporary) < 0));
    }
    for (ULONG Index = 0; Index < 3; ++Index) { /* the drives that stock has no partition for */
        const int Node = Lookup(0, &L"MD-O\0MD-Q\0MD-U"[Index * 5]);
        CHECK(Node > 0 && Lookup(Node, L"md") > 0 && Lookup(Lookup(Node, L"NVRAM"), L"NVD_DATA") > 0);
    }
}

static NTSTATUS Import(ULONG Seconds)
{
    Calls = 0;
    memset(&Report, 0xaa, sizeof(Report));
    const NTSTATUS Status = MtkNvImport((PDRIVER_OBJECT)&Driver, Store, &Cancel, Seconds, &Report);
    NTSTATUS First = STATUS_SUCCESS;
    for (ULONG Drive = MTK_NV_DRIVES; Drive--;) {
        CHECK((Report.Drives[Drive].Step == MtkNvStepDone) == NT_SUCCESS(Report.Drives[Drive].Status));
        CHECK(NT_SUCCESS(Report.Drives[Drive].Status) == Marked(Drive) || Report.Drives[Drive].Step == MtkNvStepMark);
        First = NT_SUCCESS(Report.Drives[Drive].Status) ? First : Report.Drives[Drive].Status;
    }
    CHECK(Status == First);
    CheckStore(NT_SUCCESS(Status));
    return Status;
}

static void OnlyStock(void)
{
    for (ULONG Disk = 0; Disk < DISKS; ++Disk)
        Disks[Disk].Present = Disk == STOCK;
}

/* What a power loss may leave: everything; the names, but not the contents
 * that were not safe; or nothing that was not safe. In the last two cases the
 * file written last made it to the disk or did not. */
static void PowerLoss(ULONG Kind)
{
    for (int Index = NODES; Kind && --Index;) {
        NODE *N = &Nodes[Index];
        if (!N->Used || (Kind & 4 && Index == LastWritten))
            continue;
        if (N->Was >= 0 && N->Was < 2 && Kind & 2) {
            memset(N->Name, 0, sizeof(N->Name));
            memcpy(N->Name, N->OldName, sizeof(N->OldName));
        }
        if (N->State < 2 && Kind & 2 && (!N->Folder || Empty(Index)))
            Remove(Index);
        else if (N->State < 2 && N->Data)
            memset(N->Data, 0, N->Bytes);
    }
    for (int Index = 1; Index < NODES; ++Index)
        Nodes[Index].State = 2, Nodes[Index].Was = -1;
    while (Blocks)
        free(Pool[--Blocks].Block);
    memset(Handles, 0, sizeof(Handles));
    Store = NewHandle(0, 0);
    Callback = NULL;
    CrashAt = 0;
}

static ULONG Interrupt(void)
{
    ULONG Total;
    MakeStore();
    CHECK(!Import(60) && !Registrations && DiskOpens == 1);
    Total = Calls;
    for (ULONG At = 1; At <= Total; ++At) {
        MakeStore();
        FailAt = At;
        (void)Import(0);
        CHECK(Calls >= At);
        FailAt = 0;
        CHECK(!Import(0));

        MakeStore();
        CancelAt = At;
        const NTSTATUS Status = Import(60);
        CHECK((!Status || Status == STATUS_CANCELLED) && Calls < At + 100);
        CancelAt = 0;
        Cancel.State = 0;
        CHECK(!Import(60));

        static const ULONG Kinds[] = {0, 1, 2, 5, 6};
        for (ULONG Kind = 0; Kind < RTL_NUMBER_OF(Kinds); ++Kind) {
            MakeStore();
            CrashAt = At;
            if (!setjmp(Crash)) {
                (void)Import(60);
                CHECK(!"no power loss");
            }
            PowerLoss(Kinds[Kind]);
            CheckStore(FALSE);
            CHECK(!Import(60));
        }
    }
    return Total;
}

static void Kept(void)
{
    MakeStore();
    CHECK(!Import(0));
    const MTK_NV_RECORD Z = Report.Drives[0];
    CHECK(Report.Disks == 1 && !Report.DiskStatus && Z.Features == 0x46 && Z.Journal == 1 && Z.Replayed == 1 &&
          Z.Skipped == 1 && Z.Files == 7 && Z.Ext4 == MtkExt4Ok);
    PowerLoss(2); /* right after the call */
    CheckStore(TRUE);
    /* From now on the modem's changes stay, and no disk is needed. */
    const int Drive = Lookup(0, L"MD-Z"), File = Lookup(Drive, L"big");
    SetData(File, "changed by the modem", 100, 20);
    Remove(Lookup(Drive, L"none"));
    Disks[STOCK].Present = FALSE;
    DiskOpens = 0;
    Calls = 0;
    CHECK(!MtkNvImport((PDRIVER_OBJECT)&Driver, Store, &Cancel, 60, &Report) && !DiskOpens && !Report.Disks && !Now);
    CHECK(!memcmp(Nodes[File].Data + 100, "changed by the modem", 20) && Lookup(Drive, L"none") < 0);
    /* A mark that cannot be read is no reason to start again. */
    OnlyStock();
    MarkStatus = STATUS_SHARING_VIOLATION;
    CHECK(MtkNvImport((PDRIVER_OBJECT)&Driver, Store, &Cancel, 60, &Report) == STATUS_SHARING_VIOLATION && !DiskOpens &&
          Lookup(Drive, L"none") < 0);
}

static void Waiting(void)
{
    const ULONGLONG Second = 10000000;
    for (ULONG Disk = 0; Disk < DISKS; ++Disk)
        Disks[Disk].Present = Disk != STOCK && Disk != 4;
    MakeStore();
    CHECK(Import(0) == STATUS_IO_DEVICE_ERROR && !Registrations && !Now && Report.Disks == 4 &&
          Report.Drives[4].Step == MtkNvStepDisk);
    MakeStore(); /* another disk alone does not make the wait longer */
    Plan[0].Time = 2 * Second, Plan[0].Disk = 4;
    Plans = 1;
    CHECK(Import(60) == STATUS_IO_DEVICE_ERROR && Registrations == 1 && Now == 60 * Second && Report.Disks == 5);
    Disks[4].Present = FALSE;
    MakeStore(); /* then the right one */
    Plan[0].Time = 2 * Second, Plan[0].Disk = 4;
    Plan[1].Time = 50 * Second, Plan[1].Disk = STOCK;
    Plans = 2;
    CHECK(!Import(60) && Registrations == 1 && Now == 50 * Second && Report.Disks == DISKS);
    for (ULONG Disk = 0; Disk < DISKS; ++Disk)
        Disks[Disk].Present = Disk < 2;
    MakeStore();
    CHECK(Import(5) == STATUS_NO_SUCH_DEVICE && Now == 5 * Second);
    MakeStore();
    Plan[0].Time = 7 * Second, Plan[0].Disk = -1;
    Plans = 1;
    CHECK(Import(60) == STATUS_CANCELLED && Now == 7 * Second && Report.DiskStatus == STATUS_CANCELLED);
    for (ULONG At = 1; At < 40; ++At) { /* the registration is one of these */
        MakeStore();
        FailAt = At;
        CHECK(Import(5));
    }
    OnlyStock();
}

static void Scanner(void)
{
    MakeStore();
    ScannerUntil = 20000000;
    CHECK(!Import(0) && Now >= ScannerUntil && Now < ScannerUntil + 2000000);
    MakeStore();
    ScannerUntil = 20000000;
    CHECK(!MtkNvImport(NULL, Store, NULL, 0, &Report) && Now >= ScannerUntil);
    MakeStore();
    ScannerUntil = MAXULONG * 1000ULL;
    CHECK(Import(0) == STATUS_ACCESS_DENIED && Report.Drives[0].Step == MtkNvStepRename && Now < 5 * 60000000ULL);
    ScannerUntil = 0;
    CHECK(!Import(0));
    MakeStore();
    ScannerUntil = MAXULONG * 1000ULL;
    Plan[0].Time = 2500000, Plan[0].Disk = -1;
    Plans = 1;
    CHECK(Import(0) == STATUS_CANCELLED && Now == 3000000);
}

/* One partition replaced by a broken image; the other drives still come. */
static void Broken(const char *Images)
{
    static const struct { const char *Image; ULONG Step; NTSTATUS Status; } Cases[] = {
        {"foreign.img", MtkNvStepMount, STATUS_UNRECOGNIZED_VOLUME},
        {"feature.img", MtkNvStepMount, STATUS_NOT_SUPPORTED}, {"group.img", MtkNvStepFind, STATUS_CRC_ERROR},
        {"file.img", MtkNvStepCopy, STATUS_NOT_A_DIRECTORY}, {"case.img", MtkNvStepCopy, STATUS_OBJECT_NAME_COLLISION},
        {"deep.img", MtkNvStepCopy, STATUS_NAME_TOO_LONG}, {"loop.img", MtkNvStepCopy, STATUS_NAME_TOO_LONG},
        {"web.img", MtkNvStepCopy, STATUS_FILE_CORRUPT_ERROR},
    };
    PART *P = Part(STOCK, L"protect1");
    const PART Good = *P;
    for (ULONG Index = 0; Index < RTL_NUMBER_OF(Cases); ++Index) {
        P->Data = MapFile(Images, Cases[Index].Image, &P->Bytes);
        CHECK(P->Bytes <= Good.Bytes);
        MakeStore();
        const NTSTATUS Status = Import(60);
        if (Status != Cases[Index].Status || Report.Drives[2].Step != Cases[Index].Step)
            fprintf(stderr, "%s: %#x step %u\n", Cases[Index].Image, (ULONG)Status, Report.Drives[2].Step);
        CHECK(Status == Cases[Index].Status && Report.Drives[2].Step == Cases[Index].Step);
        for (ULONG Drive = 0; Drive < MTK_NV_DRIVES; ++Drive)
            CHECK(Marked(Drive) == (Drive != 2));
        munmap(P->Data, P->Bytes);
        *P = Good;
        CHECK(!Import(60) && Report.Drives[2].Files && !Report.Drives[0].Files);
    }
}

/* The stock file server creates md_cmn and the folders of protect1 and protect2
 * when they are missing; nvdata:/md has been restored from a backup by then. */
static void Missing(const char *Images)
{
    PART *const Parts[] = {Part(STOCK, L"protect1"), Part(STOCK, L"nvdata")};
    for (ULONG Index = 0; Index < RTL_NUMBER_OF(Parts); ++Index) {
        const PART Good = *Parts[Index];
        const ULONG Drive = Index ? 1 : 2;
        Parts[Index]->Data = MapFile(Images, "empty.img", &Parts[Index]->Bytes);
        Vacant = 1U << Drive;
        MakeStore();
        CHECK(Import(60) == (Index ? STATUS_NOT_FOUND : STATUS_SUCCESS));
        CHECK(Report.Drives[Drive].Ext4 == MtkExt4NotFound && Report.Drives[Drive].Status == STATUS_SUCCESS &&
              !Report.Drives[Drive].Files && Report.Drives[3].Files == 2);
        CHECK(!Index || (Report.Drives[0].Step == MtkNvStepFind && !Marked(0)));
        munmap(Parts[Index]->Data, Parts[Index]->Bytes);
        *Parts[Index] = Good;
        CHECK(!Import(60) && !Report.Drives[0].Files == !Index && !Report.Drives[Drive].Files); /* stays as it is */
        Vacant = 0;
    }
}

static void Records(void)
{
    static const struct { const char *Path; ULONG Bytes; NTSTATUS Status; } Cases[] = {
        {"APCFG/APRDEB/WIFI", 2048, 0}, {"APCFG/APRDEB/BT_Addr", 6136, 0}, {"APCFG/APRDEB/PLAIN", 2048, 0},
        {"APCFG/APRDEB/WIFI", 2050, 0}, {"APCFG/APRDEB/WIFI", 2047, STATUS_INVALID_BUFFER_SIZE},
        {"APCFG/APRDEB/BADSUM", 2048, STATUS_CRC_ERROR}, {"APCFG/APRDEB/BADMARK", 2048, STATUS_CRC_ERROR},
        {"APCFG/APRDEB", 4094, STATUS_INVALID_BUFFER_SIZE}, {"APCFG/APRDEB/wifi", 2048, STATUS_NOT_FOUND},
        {"md/big", 200000, STATUS_INVALID_BUFFER_SIZE},
    };
    static UCHAR Buffer[200001], Expected[200001];
    MTK_NV_RECORD R;
    for (ULONG Index = 0; Index < RTL_NUMBER_OF(Cases); ++Index) {
        char Path[4096];
        snprintf(Path, sizeof(Path), "%s/nvdata/%s", Source, Cases[Index].Path);
        MakeStore();
        memset(Buffer, 0x77, sizeof(Buffer));
        CHECK(MtkNvReadRecord(NULL, Cases[Index].Path, Buffer + 1, Cases[Index].Bytes, NULL, 0, &R) ==
              Cases[Index].Status);
        CHECK(R.Status == Cases[Index].Status && (R.Step == MtkNvStepDone) == !R.Status && R.Files == !R.Status);
        memset(Expected, 0x77, sizeof(Expected));
        if (!R.Status) {
            const int File = open(Path, O_RDONLY);
            CHECK(read(File, Expected + 1, Cases[Index].Bytes) == Cases[Index].Bytes);
            close(File);
        }
        CHECK(!memcmp(Buffer, Expected, sizeof(Buffer)));
        CheckStore(FALSE);
    }
    MakeStore();
    MTK_NV_RADIO_DATA Radio = {0};
    CHECK(MtkNvReadRadioRecords(&Radio) == STATUS_SUCCESS && DiskOpens == 1 &&
          Radio.WlanStatus == STATUS_SUCCESS && Radio.BtStatus == STATUS_SUCCESS);
    CHECK(!MtkNvReadRecord(NULL, "APCFG/APRDEB/WIFI", Buffer, MTK_NV_WLAN_BYTES, NULL, 0, &R));
    CHECK(!memcmp(Radio.Wlan, Buffer, sizeof(Radio.Wlan)));
    CHECK(!MtkNvReadRecord(NULL, "APCFG/APRDEB/BT_Addr", Buffer, MTK_NV_BT_BYTES, NULL, 0, &R));
    CHECK(!memcmp(Radio.BtAddress, Buffer, sizeof(Radio.BtAddress)));
    MakeStore();
    CHECK(!MtkNvReadRecord(NULL, "APCFG/APRDEB/WIFI", Buffer, 2048, NULL, 0, &R));
    const ULONG Total = Calls;
    for (ULONG At = 1; At <= Total; ++At) {
        MakeStore();
        FailAt = At;
        memset(Buffer, 0x77, sizeof(Buffer));
        memset(Expected, 0x77, sizeof(Expected));
        if (MtkNvReadRecord(NULL, "APCFG/APRDEB/WIFI", Buffer, 2048, NULL, 0, &R))
            CHECK(!memcmp(Buffer, Expected, sizeof(Buffer)));
        CheckStore(FALSE);
    }
    MakeStore();
    Cancel.State = 1;
    CHECK(MtkNvReadRecord((PDRIVER_OBJECT)&Driver, "APCFG/APRDEB/WIFI", Buffer, 2048, &Cancel, 60, &R) ==
          STATUS_CANCELLED && R.Step == MtkNvStepMount);
    MakeStore();
    Disks[STOCK].Present = FALSE;
    CHECK(MtkNvReadRecord(NULL, "APCFG/APRDEB/WIFI", Buffer, 2048, NULL, 0, &R) == STATUS_NO_SUCH_DEVICE &&
          R.Step == MtkNvStepDisk && !Registrations && !Now);
    Disks[STOCK].Present = TRUE;
}

/* Any range of a partition whose last page is not whole, on 512-byte sectors. */
static void Ranges(void)
{
    static _Alignas(4096) UCHAR Buffer[8 * 4096];
    MTK_NV_DISK Disk;
    MakeStore();
    Disks[STOCK].Sector = 512;
    const PART *P = Part(STOCK, L"md1img_a");
    CHECK(!MtkNvOpenDisk(&Disk, NULL, NULL, 0) && MtkNvSelect(&Disk, L"md1img_b") == STATUS_NOT_FOUND &&
          !MtkNvSelect(&Disk, L"md1img_a") && Disk.Bytes == P->Bytes);
    for (ULONG Index = 0; Index < 20000; ++Index) {
        ULONG Offset = (ULONG)rand() % (ULONG)P->Bytes, Bytes = (ULONG)rand() % (ULONG)(P->Bytes - Offset + 1);
        ULONG Skew = (ULONG)rand() % 3 * 512;
        if (Index & 1)
            Offset &= ~4095U, Bytes = min(Bytes, (ULONG)P->Bytes - Offset);
        CHECK(!MtkNvRead(&Disk, Offset, Buffer + Skew, Bytes) && !memcmp(Buffer + Skew, P->Data + Offset, Bytes));
    }
    CHECK(MtkNvRead(&Disk, P->Bytes, Buffer, 1) && MtkNvRead(&Disk, 1, Buffer, (uint32_t)P->Bytes) &&
          MtkNvRead(&Disk, UINT64_MAX, Buffer, 1) && Disk.Status == STATUS_INVALID_PARAMETER &&
          !MtkNvRead(&Disk, P->Bytes, Buffer, 0));
    MtkNvCloseDisk(&Disk);
    CheckStore(FALSE);
    Disks[STOCK].Sector = 4096;
}

int main(int Count, char **Arguments)
{
    CHECK(Count == 3);
    Source = Arguments[1];
    MakeDisks(Arguments[2]);
    OnlyStock();
    Kept();
    Waiting();
    Scanner();
    Broken(Arguments[2]);
    Missing(Arguments[2]);
    Records();
    Ranges();
    printf("MtkNvData: an import of %u calls, each one failed, cancelled and cut off\n", Interrupt());
    MakeStore();
    for (int Index = 1; Index < NODES; ++Index)
        free(Nodes[Index].Data);
    return 0;
}
