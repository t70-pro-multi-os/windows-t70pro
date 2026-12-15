/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Execute the ARM64 Windows store and responder with modeled Win32 file I/O. */
#include "WinStore.h"
#include <bcrypt.h>
#include <winternl.h>

static DWORD Error, Violations;
static bool Collision, ReplacePhoto, WentToRoot, Renamed;
static unsigned Opens, Deletions;
static BYTE PhotoData[] = {'a', 'b', 'c'};
static BYTE UploadData[8];
static unsigned UploadBytes;
static LONGLONG Position;
static bool Temporary, Published, Folder;
static uint64_t HeapUsed;
static union { unsigned long long alignment; BYTE data[512 * 1024]; } Memory;

#define ROOT_HANDLE ((HANDLE)1)
#define PHOTO_HANDLE ((HANDLE)2)
#define TEMP_HANDLE ((HANDLE)3)
#define CHECK(x) do { if (Violations || !(x)) return __LINE__; } while (0)
#define EXPECT(x) do { if (!(x)) ++Violations; } while (0)

static void setId(FILE_ID_128 *id, BYTE byte)
{
    ZeroMemory(id, sizeof(*id));
    id->Identifier[0] = byte;
}

static bool same(const WCHAR *left, size_t units, const WCHAR *right)
{
    size_t n = wcslen(right);
    return units == n && !memcmp(left, right, units * sizeof(WCHAR));
}

static DWORD WINAPI MockError(void) { return Error; }
static HANDLE WINAPI MockHeap(void) { return (HANDLE)7; }
static void *WINAPI MockAlloc(HANDLE heap, DWORD flags, SIZE_T bytes)
{
    EXPECT(heap == (HANDLE)7);
    if (bytes > sizeof(Memory.data) - HeapUsed - 16) return NULL;
    HeapUsed = (HeapUsed + 15) & ~(uint64_t)15;
    void *p = Memory.data + HeapUsed;
    HeapUsed += bytes;
    if (flags & HEAP_ZERO_MEMORY) ZeroMemory(p, bytes);
    return p;
}

static void *WINAPI MockRealloc(HANDLE heap, DWORD flags, void *p, SIZE_T bytes)
{
    (void)heap; (void)flags; (void)p; (void)bytes;
    ++Violations;
    return NULL;
}

static BOOL WINAPI MockFree(HANDLE heap, DWORD flags, void *p)
{
    EXPECT(heap == (HANDLE)7 && flags == 0 && p != NULL);
    return TRUE;
}

static DWORD WINAPI MockPath(LPCWSTR directory, DWORD bytes, LPWSTR out, LPWSTR *tail)
{
    EXPECT(!tail && same(directory, wcslen(directory), L"D:\\Share"));
    if (!bytes) return 9;
    EXPECT(bytes >= 9 && out);
    memcpy(out, L"D:\\Share", 9 * sizeof(WCHAR));
    return 8;
}

static UINT WINAPI MockDrive(LPCWSTR drive)
{
    EXPECT(same(drive, wcslen(drive), L"D:\\"));
    return DRIVE_FIXED;
}

static HANDLE WINAPI MockRoot(LPCWSTR path, DWORD rights, DWORD share, LPSECURITY_ATTRIBUTES security,
                              DWORD disposition, DWORD attributes, HANDLE model)
{
    EXPECT(same(path, wcslen(path), L"\\\\?\\D:\\Share") && !security && !model);
    EXPECT((rights & FILE_LIST_DIRECTORY) && disposition == OPEN_EXISTING &&
           share == (FILE_SHARE_READ | FILE_SHARE_WRITE));
    EXPECT((attributes & FILE_FLAG_OPEN_REPARSE_POINT) && (attributes & FILE_FLAG_BACKUP_SEMANTICS));
    return ROOT_HANDLE;
}

static BOOL WINAPI MockClose(HANDLE file)
{
    EXPECT(file == ROOT_HANDLE || file == PHOTO_HANDLE || file == TEMP_HANDLE);
    return TRUE;
}

static HANDLE WINAPI MockCurrent(void) { return (HANDLE)5; }
static BOOL WINAPI MockDuplicate(HANDLE process, HANDLE src, HANDLE target, LPHANDLE dest,
                                 DWORD access, BOOL inherit, DWORD options)
{
    EXPECT(process == (HANDLE)5 && target == (HANDLE)5 && src == ROOT_HANDLE);
    EXPECT(!access && !inherit && options == DUPLICATE_SAME_ACCESS);
    *dest = src;
    return TRUE;
}

static ULONG addRecord(BYTE *dest, const WCHAR *name, BYTE id, DWORD attr, uint64_t size)
{
    FILE_ID_EXTD_DIR_INFO *item = (void *)dest;
    unsigned bytes = (unsigned)(wcslen(name) * sizeof(WCHAR));
    unsigned span = ((unsigned)offsetof(FILE_ID_EXTD_DIR_INFO, FileName) + bytes + 7) & ~7u;
    ZeroMemory(item, span);
    item->NextEntryOffset = span;
    item->FileAttributes = attr;
    item->FileNameLength = bytes;
    item->EndOfFile.QuadPart = (LONGLONG)size;
    setId(&item->FileId, id);
    memcpy(item->FileName, name, bytes);
    return span;
}

static BOOL WINAPI MockInfo(HANDLE file, FILE_INFO_BY_HANDLE_CLASS cls, void *out, DWORD bytes)
{
    switch (cls) {
    case FileAttributeTagInfo: {
        FILE_ATTRIBUTE_TAG_INFO *a = out;
        EXPECT(bytes == sizeof(*a));
        a->FileAttributes = file == ROOT_HANDLE || (file == TEMP_HANDLE && Folder) ?
            FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
        a->ReparseTag = 0;
        return TRUE;
    }
    case FileIdInfo: {
        FILE_ID_INFO *id = out;
        EXPECT(bytes == sizeof(*id));
        id->VolumeSerialNumber = 341;
        setId(&id->FileId, file == ROOT_HANDLE ? 1 : file == PHOTO_HANDLE ? (ReplacePhoto ? 7 : 3) : 5);
        return TRUE;
    }
    case FileIdExtdDirectoryRestartInfo: {
        EXPECT(bytes >= 512);
        if (file == TEMP_HANDLE && Folder) {
            Error = ERROR_NO_MORE_FILES;
            return FALSE;
        }
        EXPECT(file == ROOT_HANDLE);
        BYTE *p = out;
        p += addRecord(p, L"photo.txt", 3, FILE_ATTRIBUTE_NORMAL, sizeof(PhotoData));
        p += addRecord(p, L"junction", 4, FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY, 0);
        addRecord(p, L".~t70mtp-orphan", 6, FILE_ATTRIBUTE_NORMAL, 1);
        if (Published) {
            p += ((FILE_ID_EXTD_DIR_INFO *)p)->NextEntryOffset;
            addRecord(p, Folder ? L"folder" : L"upload.txt", 5,
                      Folder ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL, UploadBytes);
        }
        ((FILE_ID_EXTD_DIR_INFO *)p)->NextEntryOffset = 0;
        return TRUE;
    }
    case FileIdExtdDirectoryInfo:
        Error = ERROR_NO_MORE_FILES;
        return FALSE;
    case FileBasicInfo:
        EXPECT(bytes == sizeof(FILE_BASIC_INFO));
        ZeroMemory(out, bytes);
        return TRUE;
    default:
        ++Violations;
        return FALSE;
    }
}

static BOOL WINAPI MockLinks(HANDLE file, LPBY_HANDLE_FILE_INFORMATION info)
{
    EXPECT(file == PHOTO_HANDLE || file == TEMP_HANDLE);
    ZeroMemory(info, sizeof(*info));
    info->nNumberOfLinks = 1;
    return TRUE;
}

static DWORD WINAPI MockStatus(NTSTATUS s)
{
    if ((ULONG)s == 0xc0000034) return ERROR_FILE_NOT_FOUND;
    if ((ULONG)s == 0xc0000035) return ERROR_FILE_EXISTS;
    ++Violations;
    return ERROR_GEN_FAILURE;
}

static NTSTATUS NTAPI MockCreate(PHANDLE file, ACCESS_MASK rights, POBJECT_ATTRIBUTES attr,
                                  PIO_STATUS_BLOCK status, PLARGE_INTEGER allocation, ULONG attributes,
                                  ULONG share, ULONG disposition, ULONG options, PVOID ea, ULONG eaBytes)
{
    (void)share;
    EXPECT(status && !allocation && !ea && !eaBytes && attributes == FILE_ATTRIBUTE_NORMAL);
    EXPECT(attr->RootDirectory == ROOT_HANDLE && attr->ObjectName && (rights & SYNCHRONIZE));
    EXPECT((attr->Attributes & OBJ_DONT_REPARSE) && (options & FILE_OPEN_REPARSE_POINT));
    ++Opens;
    const WCHAR *leaf = attr->ObjectName->Buffer;
    size_t length = attr->ObjectName->Length / sizeof(WCHAR);
    if (disposition == FILE_CREATE) {
        EXPECT(!Temporary && length == 41 && !memcmp(leaf, L".~t70mtp-", 9 * sizeof(WCHAR)));
        Temporary = true;
        Folder = (options & FILE_DIRECTORY_FILE) != 0;
        UploadBytes = 0;
        Position = 0;
        *file = TEMP_HANDLE;
        return 0;
    }
    EXPECT(disposition == FILE_OPEN);
    if (same(leaf, length, L"photo.txt")) {
        *file = PHOTO_HANDLE;
        return 0;
    }
    if (Published && same(leaf, length, Folder ? L"folder" : L"upload.txt")) {
        *file = TEMP_HANDLE;
        return 0;
    }
    return (NTSTATUS)0xc0000034;
}

static NTSTATUS NTAPI MockRename(HANDLE file, PIO_STATUS_BLOCK status, PVOID data,
                                 ULONG length, ULONG informationClass);

static BOOL WINAPI MockSetInfo(HANDLE file, FILE_INFO_BY_HANDLE_CLASS cls, void *info, DWORD bytes)
{
    EXPECT(file == TEMP_HANDLE && cls == FileDispositionInfo && bytes == sizeof(FILE_DISPOSITION_INFO));
    EXPECT(((FILE_DISPOSITION_INFO *)info)->DeleteFile && (Temporary || Published));
    Temporary = Published = false;
    ++Deletions;
    return TRUE;
}

static BOOL WINAPI MockFileSize(HANDLE file, PLARGE_INTEGER length)
{
    EXPECT(file == PHOTO_HANDLE);
    length->QuadPart = sizeof(PhotoData);
    return TRUE;
}

static BOOL WINAPI MockSeek(HANDLE file, LARGE_INTEGER offset, PLARGE_INTEGER result, DWORD method)
{
    EXPECT((file == PHOTO_HANDLE || file == TEMP_HANDLE) && !result && method == FILE_BEGIN);
    Position = offset.QuadPart;
    return TRUE;
}

static BOOL WINAPI MockRead(HANDLE file, LPVOID buffer, DWORD length, LPDWORD done, LPOVERLAPPED ov)
{
    EXPECT(file == PHOTO_HANDLE && !ov);
    if (Position < 0 || (uint64_t)Position + length > sizeof(PhotoData)) return FALSE;
    memcpy(buffer, PhotoData + Position, length);
    *done = length;
    return TRUE;
}

static BOOL WINAPI MockWrite(HANDLE file, LPCVOID buffer, DWORD length, LPDWORD done, LPOVERLAPPED ov)
{
    EXPECT(file == TEMP_HANDLE && Temporary && !Folder && !ov);
    if (Position < 0 || (uint64_t)Position + length > sizeof(UploadData)) return FALSE;
    memcpy(UploadData + Position, buffer, length);
    if (Position + length > UploadBytes) UploadBytes = (unsigned)Position + length;
    *done = length;
    return TRUE;
}

static BOOL WINAPI MockFlush(HANDLE file)
{
    EXPECT(file == TEMP_HANDLE && Temporary && !Folder);
    return TRUE;
}

static NTSTATUS WINAPI MockRandom(BCRYPT_ALG_HANDLE alg, PUCHAR bytes, ULONG count, ULONG flags)
{
    EXPECT(!alg && flags == BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    memset(bytes, 3, count);
    return 0;
}

static DWORD WINAPI MockWait(HANDLE event, DWORD time)
{
    (void)event; (void)time;
    return WAIT_TIMEOUT;
}
static BOOL WINAPI MockFileTime(const FILETIME *time, LPSYSTEMTIME out)
{
    (void)time; (void)out;
    return FALSE;
}
static BOOL WINAPI MockDisk(LPCWSTR path, PULARGE_INTEGER free, PULARGE_INTEGER size, PULARGE_INTEGER unused)
{
    EXPECT(same(path, wcslen(path), L"\\\\?\\D:\\Share") && !unused);
    free->QuadPart = 1024;
    size->QuadPart = 2048;
    return TRUE;
}
#define MTK_MTP_STORE_TEST
#define GetLastError MockError
#define GetProcessHeap MockHeap
#define HeapAlloc MockAlloc
#define HeapReAlloc MockRealloc
#define HeapFree MockFree
#define GetFullPathNameW MockPath
#define GetDriveTypeW MockDrive
#define CreateFileW MockRoot
#define CloseHandle MockClose
#define GetCurrentProcess MockCurrent
#define DuplicateHandle MockDuplicate
#define GetFileInformationByHandleEx MockInfo
#define GetFileInformationByHandle MockLinks
#define RtlNtStatusToDosError MockStatus
#define NtCreateFile MockCreate
#define NtSetInformationFile MockRename
#define SetFileInformationByHandle MockSetInfo
#define GetFileSizeEx MockFileSize
#define SetFilePointerEx MockSeek
#define ReadFile MockRead
#define WriteFile MockWrite
#define FlushFileBuffers MockFlush
#define BCryptGenRandom MockRandom
#define WaitForSingleObject MockWait
#define FileTimeToSystemTime MockFileTime
#define GetDiskFreeSpaceExW MockDisk
#include "WinStore.c"

static NTSTATUS NTAPI MockRename(HANDLE file, PIO_STATUS_BLOCK status, PVOID data,
                                 ULONG length, ULONG informationClass)
{
    RELATIVE_RENAME *rename = data;
    EXPECT(file == TEMP_HANDLE && Temporary && status && informationClass == NT_FILE_RENAME_INFORMATION);
    EXPECT(!rename->replace && rename->directory == ROOT_HANDLE &&
           length == offsetof(RELATIVE_RENAME, name) + rename->nameBytes);
    EXPECT(same(rename->name, rename->nameBytes / sizeof(WCHAR), Folder ? L"folder" : L"upload.txt"));
    if (Collision) return (NTSTATUS)0xc0000035;
    Temporary = false;
    Published = Renamed = WentToRoot = true;
    return 0;
}

typedef struct {
    uint8_t bytes[2048];
    size_t used;
} WIRE;

static bool capture(void *context, const uint8_t *bytes, size_t length, bool end)
{
    WIRE *wire = context;
    EXPECT(end && length <= sizeof(wire->bytes) - wire->used);
    if (length > sizeof(wire->bytes) - wire->used) return false;
    memcpy(wire->bytes + wire->used, bytes, length);
    wire->used += length;
    return true;
}

static void uploadName(MTK_MTP_UPLOAD *upload, const WCHAR *name)
{
    upload->Name.Length = (uint16_t)wcslen(name);
    memcpy(upload->Name.Text, name, upload->Name.Length * sizeof(WCHAR));
}

int TestMain(void)
{
    WIN_MTP_STORE *s;
    CHECK(WinMtpStoreOpen(L"D:\\Share", true, NULL, &s) == WIN_MTP_STORE_OK);
    MTK_MTP_STORE ops;
    WinMtpStoreCallbacks(s, &ops);
    MTK_MTP_STORAGE space;
    CHECK(ops.GetStorage(s, &space) == MtkMtpRcOk && !space.ReadOnly && space.FreeBytes == 1024);
    uint64_t list;
    uint32_t count;
    MTK_MTP_OBJECT o;
    CHECK(ops.ListOpen(s, MTK_MTP_ROOT, 0, &list, &count) == MtkMtpRcOk && count == 1);
    CHECK(ops.ListAt(s, list, 0, &o) == MtkMtpRcOk && o.Size == 3 && o.PersistentId[0] == 3);
    CHECK(o.Name.Length == 9 && same(o.Name.Text, o.Name.Length, L"photo.txt"));
    uint32_t photo = o.Handle;
    ops.ListClose(s, list);

    ReplacePhoto = true;
    uint64_t read, size;
    CHECK(ops.ReadOpen(s, photo, &read, &size) == MtkMtpRcInvalidHandle);
    ReplacePhoto = false;

    MTK_MTP_CORE core;
    static WIRE wire;
    MTK_MTP_TRANSPORT transport = {.Context = &wire, .Send = capture};
    CHECK(MtkMtpCoreInitialize(&core, &ops, &transport, NULL) == MtkMtpOk);
    const uint8_t open[] = {16,0,0,0,1,0,2,0x10,0,0,0,0,1,0,0,0};
    CHECK(MtkMtpCoreFeed(&core, open, sizeof(open)) == MtkMtpOk && wire.used == 12);
    wire.used = 0;
    const uint8_t getObject[] = {16,0,0,0,1,0,9,0x10,1,0,0,0,(uint8_t)photo,0,0,0};
    CHECK(MtkMtpCoreFeed(&core, getObject, sizeof(getObject)) == MtkMtpOk && wire.used == 27);
    CHECK(!memcmp(wire.bytes + 12, PhotoData, sizeof(PhotoData)));
    CHECK(wire.bytes[21] == 1 && wire.bytes[22] == 0x20);
    MtkMtpCoreReset(&core);

    MTK_MTP_UPLOAD upload = {.Parent = MTK_MTP_ROOT, .Format = MTK_MTP_FORMAT_FILE, .Size = 4};
    uploadName(&upload, L"..\\secret");
    uint32_t handle;
    uint64_t cookie;
    unsigned before = Opens;
    CHECK(ops.BeginUpload(s, &upload, &cookie, &handle) == MtkMtpRcInvalidDataset && Opens == before);

    uploadName(&upload, L"upload.txt");
    CHECK(ops.BeginUpload(s, &upload, &cookie, &handle) == MtkMtpRcOk && Temporary && !Published);
    CHECK(ops.Lookup(s, handle, &o) == MtkMtpRcInvalidHandle);
    CHECK(ops.WriteUpload(s, cookie, 1, (const uint8_t *)"xy", 2) == MtkMtpRcInvalidDataset);
    CHECK(ops.WriteUpload(s, cookie, 0, (const uint8_t *)"xy", 2) == MtkMtpRcOk);
    CHECK(ops.CommitUpload(s, cookie) == MtkMtpRcInvalidDataset && Temporary && !Renamed);
    CHECK(ops.WriteUpload(s, cookie, 0, (const uint8_t *)"data", 4) == MtkMtpRcOk);
    Collision = true;
    CHECK(ops.CommitUpload(s, cookie) == MtkMtpRcAccessDenied && Temporary && !Published);
    Collision = false;
    CHECK(ops.CommitUpload(s, cookie) == MtkMtpRcOk && Published && !Temporary && WentToRoot);
    CHECK(!memcmp(UploadData, "data", 4) && ops.Lookup(s, handle, &o) == MtkMtpRcOk && o.Size == 4);
    CHECK(ops.Delete(s, handle) == MtkMtpRcOk && !Published && Deletions == 1);

    CHECK(ops.BeginUpload(s, &upload, &cookie, &handle) == MtkMtpRcOk);
    ops.AbortUpload(s, cookie);
    CHECK(!Temporary && !Published && Deletions == 2);

    upload.Format = MTK_MTP_FORMAT_FOLDER;
    upload.Size = 0;
    uploadName(&upload, L"folder");
    CHECK(ops.BeginUpload(s, &upload, &cookie, &handle) == MtkMtpRcOk && Folder);
    CHECK(ops.CommitUpload(s, cookie) == MtkMtpRcOk && Published && !Temporary);
    CHECK(ops.Lookup(s, handle, &o) == MtkMtpRcOk && o.Format == MTK_MTP_FORMAT_FOLDER);
    WinMtpStoreClose(s);
    return Violations ? __LINE__ : 0;
}
