/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "WinStore.h"
#include <bcrypt.h>
#include <winternl.h>

#define MTP_FORMAT_UNDEFINED 0x3000U
#define MTP_FORMAT_ASSOCIATION 0x3001U
#define NT_FILE_RENAME_INFORMATION 10
#define DIRECTORY_BUFFER_BYTES 65536U

/* The SDK Win32 rename API documents a null RootDirectory. The native
 * FileRenameInformation request accepts a single destination name relative
 * to our held directory handle. */
#ifndef MTK_MTP_STORE_TEST
__declspec(dllimport) NTSTATUS NTAPI NtSetInformationFile(
    HANDLE file, PIO_STATUS_BLOCK status, PVOID buffer, ULONG length, ULONG informationClass);
#endif

typedef struct {
    BOOLEAN replace;
    HANDLE directory;
    ULONG nameBytes;
    WCHAR name[T70_MTP_NAME_UNITS];
} RELATIVE_RENAME;

typedef struct {
    WIN_MTP_OBJECT object;
    FILE_ID_INFO identity;
    uint64_t seen;
    bool visible;
} ENTRY;

struct WIN_MTP_STORE {
    HANDLE root;
    HANDLE cancel;
    HANDLE reader;
    HANDLE pending;
    HANDLE pendingDirectory;
    WCHAR *path;
    uint64_t volume;
    ENTRY *entries;
    size_t count, allocated;
    uint64_t scan;
    bool scanning, writable;
    uint64_t serial, readCookie, uploadCookie, listCookie;
    uint32_t *listing;
    uint32_t listCount;
    uint32_t uploadHandle;
    uint64_t uploaded;
    WIN_MTP_OBJECT uploadInfo;
};

static WIN_MTP_STORE_RESULT fileError(DWORD error)
{
    switch (error) {
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
    case ERROR_DELETE_PENDING:
        return WIN_MTP_STORE_NOT_FOUND;
    case ERROR_ACCESS_DENIED:
    case ERROR_SHARING_VIOLATION:
    case ERROR_LOCK_VIOLATION:
    case ERROR_WRITE_PROTECT:
    case ERROR_FILE_EXISTS:
    case ERROR_ALREADY_EXISTS:
    case ERROR_DIR_NOT_EMPTY:
        return WIN_MTP_STORE_DENIED;
    case ERROR_DISK_FULL:
    case ERROR_HANDLE_DISK_FULL:
        return WIN_MTP_STORE_FULL;
    case ERROR_OPERATION_ABORTED:
        return WIN_MTP_STORE_CANCELLED;
    default:
        return WIN_MTP_STORE_IO;
    }
}

static void freeHeap(void *p)
{
    if (p) HeapFree(GetProcessHeap(), 0, p);
}

static void closeHandle(HANDLE *h)
{
    if (*h) {
        CloseHandle(*h);
        *h = NULL;
    }
}

static const ENTRY *entry(const WIN_MTP_STORE *s, uint32_t handle)
{
    if (!handle || handle > s->count) return NULL;
    const ENTRY *e = &s->entries[handle - 1];
    bool visible = s->scanning ? e->seen == s->scan : e->visible;
    return visible ? e : NULL;
}

static size_t nameLength(const uint16_t *name)
{
    size_t i = 0;
    while (i <= T70_MTP_NAME_UNITS && name[i]) ++i;
    return i;
}

static bool identityEqual(const FILE_ID_INFO *a, const FILE_ID_INFO *b)
{
    return a->VolumeSerialNumber == b->VolumeSerialNumber &&
           !memcmp(&a->FileId, &b->FileId, sizeof(a->FileId));
}

static bool fileIdentity(HANDLE file, bool directory, FILE_ID_INFO *id)
{
    FILE_ATTRIBUTE_TAG_INFO attributes;
    if (!GetFileInformationByHandleEx(file, FileAttributeTagInfo, &attributes, sizeof(attributes)) ||
        (attributes.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
        !!(attributes.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != directory)
        return false;
    if (!directory) {
        BY_HANDLE_FILE_INFORMATION links;
        if (!GetFileInformationByHandle(file, &links) || links.nNumberOfLinks != 1) return false;
    }
    return GetFileInformationByHandleEx(file, FileIdInfo, id, sizeof(*id)) != FALSE;
}

static WIN_MTP_STORE_RESULT openRelative(HANDLE directory, const uint16_t *name, size_t length,
                                        ACCESS_MASK access, ULONG share, ULONG disposition,
                                        bool childDirectory, HANDLE *file)
{
    if (!length || length > T70_MTP_NAME_UNITS) return WIN_MTP_STORE_INVALID;
    UNICODE_STRING relative = {(USHORT)(length * sizeof(WCHAR)), (USHORT)(length * sizeof(WCHAR)),
                               (PWSTR)name};
    OBJECT_ATTRIBUTES attributes;
    IO_STATUS_BLOCK iosb;
    InitializeObjectAttributes(&attributes, &relative, OBJ_CASE_INSENSITIVE | OBJ_DONT_REPARSE,
                               directory, NULL);
    ULONG options = FILE_SYNCHRONOUS_IO_NONALERT | FILE_OPEN_REPARSE_POINT |
                    (childDirectory ? FILE_DIRECTORY_FILE : FILE_NON_DIRECTORY_FILE);
    NTSTATUS status = NtCreateFile(file, access | SYNCHRONIZE, &attributes, &iosb, NULL,
                                   FILE_ATTRIBUTE_NORMAL, share, disposition, options, NULL, 0);
    return status >= 0 ? WIN_MTP_STORE_OK : fileError(RtlNtStatusToDosError(status));
}

static WIN_MTP_STORE_RESULT openDirectory(const WIN_MTP_STORE *s, uint32_t handle,
                                           ACCESS_MASK finalAccess, HANDLE *dir)
{
    *dir = NULL;
    size_t depth = 0;
    for (uint32_t id = handle; id;) {
        const ENTRY *e = entry(s, id);
        if (!e || !e->object.directory || e->object.parent >= id) return WIN_MTP_STORE_NOT_FOUND;
        id = e->object.parent;
        ++depth;
    }
    if (depth > SIZE_MAX / sizeof(uint32_t)) return WIN_MTP_STORE_IO;
    uint32_t *chain = depth ? HeapAlloc(GetProcessHeap(), 0, depth * sizeof(*chain)) : NULL;
    if (depth && !chain) return WIN_MTP_STORE_IO;
    for (size_t i = depth; i; --i) {
        chain[i - 1] = handle;
        handle = s->entries[handle - 1].object.parent;
    }
    if (!DuplicateHandle(GetCurrentProcess(), s->root, GetCurrentProcess(), dir,
                         0, FALSE, DUPLICATE_SAME_ACCESS)) {
        freeHeap(chain);
        return fileError(GetLastError());
    }
    WIN_MTP_STORE_RESULT result = WIN_MTP_STORE_OK;
    for (size_t i = 0; i < depth; ++i) {
        const ENTRY *e = &s->entries[chain[i] - 1];
        HANDLE child = NULL;
        ACCESS_MASK access = FILE_LIST_DIRECTORY | FILE_TRAVERSE | FILE_READ_ATTRIBUTES;
        if (i + 1 == depth) access |= finalAccess;
        result = openRelative(*dir, e->object.name, nameLength(e->object.name), access,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN, true, &child);
        if (result != WIN_MTP_STORE_OK) break;
        FILE_ID_INFO found;
        if (!fileIdentity(child, true, &found) || !identityEqual(&found, &e->identity)) {
            CloseHandle(child);
            result = WIN_MTP_STORE_NOT_FOUND;
            break;
        }
        CloseHandle(*dir);
        *dir = child;
    }
    if (result != WIN_MTP_STORE_OK) closeHandle(dir);
    freeHeap(chain);
    return result;
}

static WIN_MTP_STORE_RESULT openObject(const WIN_MTP_STORE *s, const ENTRY *e,
                                       ACCESS_MASK access, ULONG share, HANDLE *file)
{
    HANDLE dir = NULL;
    WIN_MTP_STORE_RESULT result = openDirectory(s, e->object.parent, 0, &dir);
    if (result != WIN_MTP_STORE_OK) return result;
    result = openRelative(dir, e->object.name, nameLength(e->object.name),
                          access | FILE_READ_ATTRIBUTES, share, FILE_OPEN, e->object.directory, file);
    CloseHandle(dir);
    if (result != WIN_MTP_STORE_OK) return result;
    FILE_ID_INFO id;
    if (!fileIdentity(*file, e->object.directory, &id) || !identityEqual(&id, &e->identity)) {
        closeHandle(file);
        return WIN_MTP_STORE_NOT_FOUND;
    }
    return WIN_MTP_STORE_OK;
}

static bool reserveEntry(WIN_MTP_STORE *s)
{
    if (s->count >= UINT32_MAX - 1) return false;
    if (s->count < s->allocated) return true;
    const size_t limit = min(SIZE_MAX / sizeof(ENTRY), (size_t)UINT32_MAX - 1);
    if (s->allocated >= limit) return false;
    size_t capacity = s->allocated ? min(s->allocated * 2, limit) : 128;
    void *newEntries = s->entries ?
        HeapReAlloc(GetProcessHeap(), 0, s->entries, capacity * sizeof(ENTRY)) :
        HeapAlloc(GetProcessHeap(), 0, capacity * sizeof(ENTRY));
    if (!newEntries) return false;
    s->entries = newEntries;
    s->allocated = capacity;
    return true;
}

static void digits(uint16_t *out, unsigned width, unsigned value)
{
    while (width) {
        out[--width] = (uint16_t)('0' + value % 10);
        value /= 10;
    }
}

static void mtpTime(const LARGE_INTEGER *time, uint16_t *out)
{
    FILETIME file = {time->LowPart, (DWORD)time->HighPart};
    SYSTEMTIME utc;
    out[0] = 0;
    if (!time->QuadPart || !FileTimeToSystemTime(&file, &utc) || utc.wYear > 9999) return;
    digits(out, 4, utc.wYear);
    digits(out + 4, 2, utc.wMonth);
    digits(out + 6, 2, utc.wDay);
    out[8] = 'T';
    digits(out + 9, 2, utc.wHour);
    digits(out + 11, 2, utc.wMinute);
    digits(out + 13, 2, utc.wSecond);
    out[15] = 'Z';
    out[16] = 0;
}

static bool scanEntry(WIN_MTP_STORE *s, uint32_t parent, const FILE_ID_EXTD_DIR_INFO *item,
                      size_t length, size_t previousCount)
{
    if ((item->FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
        !T70MtpFileNameValid((const uint16_t *)item->FileName, length) || item->EndOfFile.QuadPart < 0)
        return true;

    FILE_ID_INFO id = {.VolumeSerialNumber = s->volume, .FileId = item->FileId};
    ENTRY *found = NULL;
    for (size_t i = 0; i < previousCount; ++i) {
        ENTRY *e = &s->entries[i];
        if (e->object.parent == parent && identityEqual(&e->identity, &id) &&
            nameLength(e->object.name) == length &&
            !memcmp(e->object.name, item->FileName, length * sizeof(WCHAR))) {
            found = e;
            break;
        }
    }
    if (!found) {
        if (!reserveEntry(s)) return false;
        found = &s->entries[s->count++];
        ZeroMemory(found, sizeof(*found));
        found->object.handle = (uint32_t)s->count;
        found->object.parent = parent;
        found->identity = id;
        memcpy(found->object.name, item->FileName, length * sizeof(WCHAR));
    }
    WIN_MTP_OBJECT *o = &found->object;
    o->directory = !!(item->FileAttributes & FILE_ATTRIBUTE_DIRECTORY);
    o->readOnly = !s->writable || !!(item->FileAttributes & FILE_ATTRIBUTE_READONLY);
    o->size = o->directory ? 0 : (uint64_t)item->EndOfFile.QuadPart;
    o->format = o->directory ? MTP_FORMAT_ASSOCIATION : MTP_FORMAT_UNDEFINED;
    mtpTime(&item->CreationTime, o->created);
    mtpTime(&item->LastWriteTime, o->modified);
    found->seen = s->scan;
    return true;
}

static WIN_MTP_STORE_RESULT scanDirectory(WIN_MTP_STORE *s, uint32_t parent, BYTE *buffer, size_t old)
{
    HANDLE dir = NULL;
    WIN_MTP_STORE_RESULT status = openDirectory(s, parent, 0, &dir);
    if (status != WIN_MTP_STORE_OK) return status;
    FILE_INFO_BY_HANDLE_CLASS query = FileIdExtdDirectoryRestartInfo;
    const size_t head = offsetof(FILE_ID_EXTD_DIR_INFO, FileName);
    for (;;) {
        if (s->cancel && WaitForSingleObject(s->cancel, 0) == WAIT_OBJECT_0) {
            CloseHandle(dir);
            return WIN_MTP_STORE_CANCELLED;
        }
        if (!GetFileInformationByHandleEx(dir, query, buffer, DIRECTORY_BUFFER_BYTES)) break;
        query = FileIdExtdDirectoryInfo;
        size_t offset = 0;
        for (;;) {
            if (offset > DIRECTORY_BUFFER_BYTES - head) goto broken;
            const FILE_ID_EXTD_DIR_INFO *item = (const void *)(buffer + offset);
            size_t next = item->NextEntryOffset;
            if ((item->FileNameLength % sizeof(WCHAR)) ||
                item->FileNameLength > DIRECTORY_BUFFER_BYTES - offset - head ||
                (next && (next < head + item->FileNameLength || (next & 7) ||
                          next > DIRECTORY_BUFFER_BYTES - offset - head))) goto broken;
            if (!scanEntry(s, parent, item, item->FileNameLength / sizeof(WCHAR), old)) goto broken;
            if (!next) break;
            offset += next;
        }
    }
    DWORD error = GetLastError();
    CloseHandle(dir);
    return error == ERROR_NO_MORE_FILES || error == ERROR_FILE_NOT_FOUND ?
        WIN_MTP_STORE_OK : fileError(error);
broken:
    CloseHandle(dir);
    return WIN_MTP_STORE_IO;
}

WIN_MTP_STORE_RESULT WinMtpStoreOpen(const WCHAR *directory, bool writable, HANDLE cancel, WIN_MTP_STORE **out)
{
    *out = NULL;
    if (!directory || !*directory || directory[1] != ':' ||
        (directory[2] != '\\' && directory[2] != '/')) return WIN_MTP_STORE_INVALID;
    DWORD required = GetFullPathNameW(directory, 0, NULL, NULL);
    if (required < 4 || required > 32763) return WIN_MTP_STORE_INVALID;
    WCHAR *path = HeapAlloc(GetProcessHeap(), 0, ((size_t)required + 4) * sizeof(WCHAR));
    if (!path) return WIN_MTP_STORE_IO;
    DWORD length = GetFullPathNameW(directory, required, path + 4, NULL);
    if (!length || length >= required || path[5] != ':' || path[6] != '\\') {
        freeHeap(path);
        return WIN_MTP_STORE_INVALID;
    }
    WCHAR drive[] = {path[4], ':', '\\', 0};
    UINT type = GetDriveTypeW(drive);
    if (type == DRIVE_REMOTE || type == DRIVE_NO_ROOT_DIR || type == DRIVE_UNKNOWN) {
        freeHeap(path);
        return WIN_MTP_STORE_INVALID;
    }
    while (length > 3 && path[length + 3] == '\\') path[--length + 4] = 0;
    memcpy(path, L"\\\\?\\", 4 * sizeof(WCHAR));
    DWORD access = FILE_LIST_DIRECTORY | FILE_TRAVERSE | FILE_READ_ATTRIBUTES;
    if (writable) access |= FILE_ADD_FILE | FILE_ADD_SUBDIRECTORY;
    HANDLE root = CreateFileW(path, access, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                              FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (root == INVALID_HANDLE_VALUE) {
        WIN_MTP_STORE_RESULT status = fileError(GetLastError());
        freeHeap(path);
        return status;
    }
    FILE_ID_INFO id;
    if (!fileIdentity(root, true, &id)) {
        CloseHandle(root);
        freeHeap(path);
        return WIN_MTP_STORE_DENIED;
    }
    WIN_MTP_STORE *s = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*s));
    if (!s) {
        CloseHandle(root);
        freeHeap(path);
        return WIN_MTP_STORE_IO;
    }
    s->path = path;
    s->root = root;
    s->cancel = cancel;
    s->volume = id.VolumeSerialNumber;
    s->writable = writable;
    *out = s;
    return WIN_MTP_STORE_OK;
}

void WinMtpStoreClose(WIN_MTP_STORE *s)
{
    if (!s) return;
    WinMtpStoreAbort(s);
    WinMtpStoreEndRead(s);
    freeHeap(s->listing);
    closeHandle(&s->root);
    freeHeap(s->entries);
    freeHeap(s->path);
    freeHeap(s);
}

WIN_MTP_STORE_RESULT WinMtpStoreScan(WIN_MTP_STORE *s)
{
    BYTE *buffer = HeapAlloc(GetProcessHeap(), 0, DIRECTORY_BUFFER_BYTES);
    if (!buffer) return WIN_MTP_STORE_IO;
    s->scanning = true;
    if (++s->scan == 0) {
        for (size_t i = 0; i < s->count; ++i) s->entries[i].seen = 0;
        s->scan = 1;
    }
    size_t old = s->count;
    WIN_MTP_STORE_RESULT status = scanDirectory(s, 0, buffer, old);
    for (size_t i = 0; status == WIN_MTP_STORE_OK && i < s->count; ++i) {
        const ENTRY *e = &s->entries[i];
        if (e->seen != s->scan || !e->object.directory) continue;
        WIN_MTP_STORE_RESULT child = scanDirectory(s, e->object.handle, buffer, old);
        if (child == WIN_MTP_STORE_IO || child == WIN_MTP_STORE_FULL || child == WIN_MTP_STORE_CANCELLED) status = child;
    }
    /* Publish the scan only once complete, and never recycle a handle. */
    if (status == WIN_MTP_STORE_OK) {
        for (size_t i = 0; i < s->count; ++i)
            s->entries[i].visible = s->entries[i].seen == s->scan;
    }
    s->scanning = false;
    freeHeap(buffer);
    return status;
}

size_t WinMtpStoreSlots(const WIN_MTP_STORE *s)
{
    return s->count;
}

bool WinMtpStoreLookup(const WIN_MTP_STORE *s, uint32_t handle, WIN_MTP_OBJECT *object)
{
    const ENTRY *e = entry(s, handle);
    if (!e) return false;
    *object = e->object;
    return true;
}

bool WinMtpStoreStorage(const WIN_MTP_STORE *s, uint64_t *capacity, uint64_t *available)
{
    ULARGE_INTEGER total, free;
    if (!GetDiskFreeSpaceExW(s->path, &free, &total, NULL)) return false;
    *capacity = total.QuadPart;
    *available = free.QuadPart;
    return true;
}

bool WinMtpStoreWritable(const WIN_MTP_STORE *s)
{
    return s->writable;
}

WIN_MTP_STORE_RESULT WinMtpStoreBeginRead(WIN_MTP_STORE *s, uint32_t handle, uint64_t *size)
{
    const ENTRY *e = entry(s, handle);
    if (!e || e->object.directory) return WIN_MTP_STORE_NOT_FOUND;
    WinMtpStoreEndRead(s);
    WIN_MTP_STORE_RESULT result = openObject(s, e, FILE_READ_DATA, FILE_SHARE_READ, &s->reader);
    if (result != WIN_MTP_STORE_OK) return result;
    LARGE_INTEGER bytes;
    if (!GetFileSizeEx(s->reader, &bytes) || bytes.QuadPart < 0) {
        WinMtpStoreEndRead(s);
        return WIN_MTP_STORE_IO;
    }
    *size = (uint64_t)bytes.QuadPart;
    return WIN_MTP_STORE_OK;
}

bool WinMtpStoreRead(WIN_MTP_STORE *s, void *buffer, size_t length, uint64_t offset)
{
    if (!s->reader || length > MAXDWORD || offset > INT64_MAX) return false;
    LARGE_INTEGER position = {.QuadPart = (LONGLONG)offset};
    DWORD bytes = 0;
    return SetFilePointerEx(s->reader, position, NULL, FILE_BEGIN) &&
           ReadFile(s->reader, buffer, (DWORD)length, &bytes, NULL) && bytes == length;
}

void WinMtpStoreEndRead(WIN_MTP_STORE *s)
{
    closeHandle(&s->reader);
    s->readCookie = 0;
}

static void deleteOnClose(HANDLE file)
{
    FILE_DISPOSITION_INFO disposition = {.DeleteFile = TRUE};
    (void)SetFileInformationByHandle(file, FileDispositionInfo, &disposition, sizeof(disposition));
}

static WIN_MTP_STORE_RESULT newTemporary(HANDLE dir, bool directory, HANDLE *file)
{
    static const WCHAR hex[] = L"0123456789abcdef";
    const size_t prefix = sizeof(T70_MTP_TEMP_PREFIX) - 1;
    for (unsigned attempt = 0; attempt < 8; ++attempt) {
        BYTE random[16];
        uint16_t name[sizeof(T70_MTP_TEMP_PREFIX) - 1 + sizeof(random) * 2];
        if (BCryptGenRandom(NULL, random, sizeof(random), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0)
            return WIN_MTP_STORE_IO;
        for (size_t i = 0; i < prefix; ++i) name[i] = (uint16_t)T70_MTP_TEMP_PREFIX[i];
        for (size_t i = 0; i < sizeof(random); ++i) {
            name[prefix + i * 2] = hex[random[i] >> 4];
            name[prefix + i * 2 + 1] = hex[random[i] & 15];
        }
        ACCESS_MASK access = FILE_READ_ATTRIBUTES | DELETE;
        access |= directory ? FILE_LIST_DIRECTORY | FILE_TRAVERSE : GENERIC_WRITE;
        WIN_MTP_STORE_RESULT status = openRelative(dir, name, ARRAYSIZE(name),
            access, 0, FILE_CREATE, directory, file);
        if (status == WIN_MTP_STORE_OK) return status;
        if (status != WIN_MTP_STORE_DENIED) return status;
    }
    return WIN_MTP_STORE_DENIED;
}

WIN_MTP_STORE_RESULT WinMtpStoreBeginUpload(WIN_MTP_STORE *s, const WIN_MTP_OBJECT *object,
                                             uint32_t *handle)
{
    if (!s->writable) return WIN_MTP_STORE_DENIED;
    size_t length = nameLength(object->name);
    if (!T70MtpFileNameValid(object->name, length) ||
        (object->directory && object->size) || object->size > INT64_MAX)
        return WIN_MTP_STORE_INVALID;
    WinMtpStoreAbort(s);
    if (!reserveEntry(s)) return WIN_MTP_STORE_IO;

    WIN_MTP_STORE_RESULT status = openDirectory(s, object->parent, FILE_ADD_FILE | FILE_ADD_SUBDIRECTORY,
                                                  &s->pendingDirectory);
    if (status != WIN_MTP_STORE_OK) return status;
    HANDLE existing = NULL;
    status = openRelative(s->pendingDirectory, object->name, length, FILE_READ_ATTRIBUTES,
                          FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN, object->directory, &existing);
    closeHandle(&existing);
    if (status != WIN_MTP_STORE_NOT_FOUND) {
        closeHandle(&s->pendingDirectory);
        return status == WIN_MTP_STORE_OK ? WIN_MTP_STORE_DENIED : status;
    }
    WIN_MTP_OBJECT o = *object;
    o.handle = (uint32_t)s->count + 1;
    o.format = o.directory ? MTP_FORMAT_ASSOCIATION : MTP_FORMAT_UNDEFINED;
    status = newTemporary(s->pendingDirectory, o.directory, &s->pending);
    if (status != WIN_MTP_STORE_OK) {
        closeHandle(&s->pendingDirectory);
        return status;
    }
    /* Reserve the identifier at SendObjectInfo. The object becomes visible
     * only after the complete payload has been written and renamed. */
    ZeroMemory(&s->entries[s->count++], sizeof(ENTRY));
    s->uploadInfo = o;
    s->uploadHandle = o.handle;
    *handle = o.handle;
    return WIN_MTP_STORE_OK;
}

WIN_MTP_STORE_RESULT WinMtpStoreWrite(WIN_MTP_STORE *s, const void *buffer, size_t length, uint64_t offset)
{
    if (!s->pending || s->uploadInfo.directory || length > MAXDWORD || offset > s->uploaded ||
        length > s->uploadInfo.size - offset) return WIN_MTP_STORE_INVALID;
    DWORD done = 0;
    LARGE_INTEGER position = {.QuadPart = (LONGLONG)offset};
    if (!SetFilePointerEx(s->pending, position, NULL, FILE_BEGIN) ||
        !WriteFile(s->pending, buffer, (DWORD)length, &done, NULL)) return fileError(GetLastError());
    s->uploaded = max(s->uploaded, offset + done);
    return done == length ? WIN_MTP_STORE_OK : WIN_MTP_STORE_IO;
}

WIN_MTP_STORE_RESULT WinMtpStoreCommit(WIN_MTP_STORE *s)
{
    if (!s->pending || !s->uploadHandle || s->uploaded != s->uploadInfo.size)
        return WIN_MTP_STORE_INVALID;
    ENTRY e = {.object = s->uploadInfo, .seen = s->scan, .visible = true};
    if (!fileIdentity(s->pending, e.object.directory, &e.identity)) return WIN_MTP_STORE_IO;
    if (!e.object.directory && !FlushFileBuffers(s->pending)) return fileError(GetLastError());
    FILE_BASIC_INFO info;
    if (GetFileInformationByHandleEx(s->pending, FileBasicInfo, &info, sizeof(info))) {
        mtpTime(&info.CreationTime, e.object.created);
        mtpTime(&info.LastWriteTime, e.object.modified);
    }
    RELATIVE_RENAME rename = {0};
    rename.directory = s->pendingDirectory;
    rename.nameBytes = (ULONG)(nameLength(s->uploadInfo.name) * sizeof(WCHAR));
    memcpy(rename.name, s->uploadInfo.name, rename.nameBytes);
    IO_STATUS_BLOCK iosb;
    NTSTATUS status = NtSetInformationFile(s->pending, &iosb, &rename,
        (ULONG)(offsetof(RELATIVE_RENAME, name) + rename.nameBytes), NT_FILE_RENAME_INFORMATION);
    if (status < 0) return fileError(RtlNtStatusToDosError(status));
    s->entries[s->uploadHandle - 1] = e;
    closeHandle(&s->pending);
    WinMtpStoreAbort(s);
    return WIN_MTP_STORE_OK;
}

void WinMtpStoreAbort(WIN_MTP_STORE *s)
{
    if (s->pending) deleteOnClose(s->pending);
    closeHandle(&s->pending);
    closeHandle(&s->pendingDirectory);
    s->uploadHandle = 0;
    s->uploaded = 0;
    s->uploadCookie = 0;
}

WIN_MTP_STORE_RESULT WinMtpStoreDelete(WIN_MTP_STORE *s, uint32_t handle)
{
    if (!s->writable) return WIN_MTP_STORE_DENIED;
    const ENTRY *e = entry(s, handle);
    if (!e) return WIN_MTP_STORE_NOT_FOUND;
    HANDLE file = NULL;
    WIN_MTP_STORE_RESULT status = openObject(s, e, DELETE, 0, &file);
    if (status != WIN_MTP_STORE_OK) return status;
    FILE_DISPOSITION_INFO disposition = {.DeleteFile = TRUE};
    if (SetFileInformationByHandle(file, FileDispositionInfo, &disposition, sizeof(disposition)))
        s->entries[handle - 1].visible = false;
    else status = fileError(GetLastError());
    CloseHandle(file);
    return status;
}

static MTK_MTP_RESPONSE mtpResult(WIN_MTP_STORE_RESULT status)
{
    switch (status) {
    case WIN_MTP_STORE_OK: return MtkMtpRcOk;
    case WIN_MTP_STORE_INVALID: return MtkMtpRcInvalidDataset;
    case WIN_MTP_STORE_NOT_FOUND: return MtkMtpRcInvalidHandle;
    case WIN_MTP_STORE_DENIED: return MtkMtpRcAccessDenied;
    case WIN_MTP_STORE_FULL: return MtkMtpRcStoreFull;
    case WIN_MTP_STORE_CANCELLED: return MtkMtpRcTransactionCancelled;
    case WIN_MTP_STORE_IO: return MtkMtpRcGeneralError;
    }
    return MtkMtpRcGeneralError;
}

static uint64_t nextCookie(WIN_MTP_STORE *s)
{
    if (++s->serial == 0) ++s->serial;
    return s->serial;
}

static MTK_MTP_RESPONSE mtpStorage(void *context, MTK_MTP_STORAGE *storage)
{
    WIN_MTP_STORE *s = context;
    storage->ReadOnly = !WinMtpStoreWritable(s);
    storage->FreeObjects = UINT32_MAX;
    return WinMtpStoreStorage(s, &storage->Capacity, &storage->FreeBytes) ?
        MtkMtpRcOk : MtkMtpRcStoreNotAvailable;
}

static void mtpString(MTK_MTP_STRING *target, const uint16_t *text, size_t limit)
{
    size_t length = 0;
    while (length < limit && text[length]) ++length;
    target->Length = (uint16_t)length;
    memcpy(target->Text, text, length * sizeof(text[0]));
}

static MTK_MTP_RESPONSE mtpLookup(void *context, uint32_t handle, MTK_MTP_OBJECT *object)
{
    WIN_MTP_STORE *s = context;
    WIN_MTP_OBJECT info;
    if (!WinMtpStoreLookup(s, handle, &info)) return MtkMtpRcInvalidHandle;
    ZeroMemory(object, sizeof(*object));
    object->Handle = info.handle;
    object->Parent = info.parent;
    object->Size = info.size;
    object->Format = info.format;
    object->ReadOnly = info.readOnly;
    memcpy(object->PersistentId, &s->entries[handle - 1].identity.FileId, sizeof(object->PersistentId));
    mtpString(&object->Name, info.name, ARRAYSIZE(info.name) - 1);
    mtpString(&object->Created, info.created, ARRAYSIZE(info.created) - 1);
    mtpString(&object->Modified, info.modified, ARRAYSIZE(info.modified) - 1);
    return MtkMtpRcOk;
}

static bool matchesList(const ENTRY *e, uint32_t parent, uint16_t format)
{
    return e->visible && (!format || e->object.format == format) &&
           (!parent || e->object.parent == (parent == MTK_MTP_ROOT ? 0 : parent));
}

static MTK_MTP_RESPONSE mtpListOpen(void *context, uint32_t parent, uint16_t format,
                                     uint64_t *cookie, uint32_t *count)
{
    WIN_MTP_STORE *s = context;
    if (s->listCookie) return MtkMtpRcDeviceBusy;
    WIN_MTP_STORE_RESULT status = WinMtpStoreScan(s);
    if (status != WIN_MTP_STORE_OK) return mtpResult(status);
    if (parent && parent != MTK_MTP_ROOT) {
        const ENTRY *e = entry(s, parent);
        if (!e || !e->object.directory) return MtkMtpRcInvalidParent;
    }

    uint32_t total = 0;
    for (size_t i = 0; i < s->count; ++i)
        if (matchesList(&s->entries[i], parent, format)) ++total;
    if (total) {
        s->listing = HeapAlloc(GetProcessHeap(), 0, (size_t)total * sizeof(*s->listing));
        if (!s->listing) return MtkMtpRcGeneralError;
    }
    for (size_t i = 0, next = 0; i < s->count; ++i)
        if (matchesList(&s->entries[i], parent, format)) s->listing[next++] = s->entries[i].object.handle;
    s->listCount = total;
    s->listCookie = nextCookie(s);
    *cookie = s->listCookie;
    *count = total;
    return MtkMtpRcOk;
}

static MTK_MTP_RESPONSE mtpListAt(void *context, uint64_t cookie, uint32_t index,
                                   MTK_MTP_OBJECT *object)
{
    WIN_MTP_STORE *s = context;
    if (!cookie || cookie != s->listCookie || index >= s->listCount) return MtkMtpRcInvalidHandle;
    return mtpLookup(s, s->listing[index], object);
}

static void mtpListClose(void *context, uint64_t cookie)
{
    WIN_MTP_STORE *s = context;
    if (!cookie || cookie != s->listCookie) return;
    freeHeap(s->listing);
    s->listing = NULL;
    s->listCount = 0;
    s->listCookie = 0;
}

static MTK_MTP_RESPONSE mtpReadOpen(void *context, uint32_t handle, uint64_t *cookie, uint64_t *size)
{
    WIN_MTP_STORE *s = context;
    if (s->readCookie) return MtkMtpRcDeviceBusy;
    WIN_MTP_STORE_RESULT status = WinMtpStoreBeginRead(s, handle, size);
    if (status == WIN_MTP_STORE_OK) {
        s->readCookie = nextCookie(s);
        *cookie = s->readCookie;
    }
    return mtpResult(status);
}

static MTK_MTP_RESPONSE mtpReadAt(void *context, uint64_t cookie, uint64_t offset,
                                   uint8_t *data, size_t length)
{
    WIN_MTP_STORE *s = context;
    if (!cookie || cookie != s->readCookie) return MtkMtpRcInvalidHandle;
    return WinMtpStoreRead(s, data, length, offset) ? MtkMtpRcOk : MtkMtpRcIncompleteTransfer;
}

static void mtpReadClose(void *context, uint64_t cookie)
{
    WIN_MTP_STORE *s = context;
    if (cookie && cookie == s->readCookie) WinMtpStoreEndRead(s);
}

static MTK_MTP_RESPONSE mtpBeginUpload(void *context, const MTK_MTP_UPLOAD *upload,
                                       uint64_t *cookie, uint32_t *handle)
{
    WIN_MTP_STORE *s = context;
    if (!WinMtpStoreWritable(s)) return MtkMtpRcStoreReadOnly;
    if (s->uploadCookie) return MtkMtpRcDeviceBusy;
    if (!T70MtpFileNameValid(upload->Name.Text, upload->Name.Length)) return MtkMtpRcInvalidDataset;
    WIN_MTP_OBJECT object = {
        .parent = upload->Parent == MTK_MTP_ROOT ? 0 : upload->Parent,
        .size = upload->Size,
        .directory = upload->Format == MTK_MTP_FORMAT_FOLDER,
    };
    memcpy(object.name, upload->Name.Text, upload->Name.Length * sizeof(uint16_t));
    WIN_MTP_STORE_RESULT status = WinMtpStoreBeginUpload(s, &object, handle);
    if (status == WIN_MTP_STORE_OK) {
        s->uploadCookie = nextCookie(s);
        *cookie = s->uploadCookie;
    }
    if (status == WIN_MTP_STORE_NOT_FOUND) return MtkMtpRcInvalidParent;
    return mtpResult(status);
}

static MTK_MTP_RESPONSE mtpWriteUpload(void *context, uint64_t cookie, uint64_t offset,
                                       const uint8_t *data, size_t length)
{
    WIN_MTP_STORE *s = context;
    if (!cookie || cookie != s->uploadCookie) return MtkMtpRcNoValidObjectInfo;
    return mtpResult(WinMtpStoreWrite(s, data, length, offset));
}

static MTK_MTP_RESPONSE mtpCommitUpload(void *context, uint64_t cookie)
{
    WIN_MTP_STORE *s = context;
    if (!cookie || cookie != s->uploadCookie) return MtkMtpRcNoValidObjectInfo;
    return mtpResult(WinMtpStoreCommit(s));
}

static void mtpAbortUpload(void *context, uint64_t cookie)
{
    WIN_MTP_STORE *s = context;
    if (cookie && cookie == s->uploadCookie) WinMtpStoreAbort(s);
}

static MTK_MTP_RESPONSE mtpDelete(void *context, uint32_t handle)
{
    WIN_MTP_STORE *s = context;
    if (!WinMtpStoreWritable(s)) return MtkMtpRcStoreReadOnly;
    const ENTRY *e = entry(s, handle);
    if (e && e->object.readOnly) return MtkMtpRcObjectWriteProtected;
    return mtpResult(WinMtpStoreDelete(s, handle));
}

void WinMtpStoreCallbacks(WIN_MTP_STORE *s, MTK_MTP_STORE *callbacks)
{
    *callbacks = (MTK_MTP_STORE){
        .Context = s,
        .GetStorage = mtpStorage,
        .Lookup = mtpLookup,
        .ListOpen = mtpListOpen,
        .ListAt = mtpListAt,
        .ListClose = mtpListClose,
        .ReadOpen = mtpReadOpen,
        .ReadAt = mtpReadAt,
        .ReadClose = mtpReadClose,
        .BeginUpload = s->writable ? mtpBeginUpload : NULL,
        .WriteUpload = s->writable ? mtpWriteUpload : NULL,
        .CommitUpload = s->writable ? mtpCommitUpload : NULL,
        .AbortUpload = s->writable ? mtpAbortUpload : NULL,
        .Delete = s->writable ? mtpDelete : NULL,
    };
}
