/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Run on ARM64 Windows against a disposable subdirectory of argument 1. */
#include <windows.h>
#include <shellapi.h>
#include "WinStore.h"

#define REQUIRE(condition) do { if (!(condition)) { status = __LINE__; goto done; } } while (0)

static bool joinPath(WCHAR *out, size_t capacity, const WCHAR *directory, const WCHAR *leaf)
{
    size_t a = wcslen(directory), b = wcslen(leaf);
    if (!a || a + b + 2 > capacity) return false;
    memcpy(out, directory, a * sizeof(WCHAR));
    if (out[a - 1] != '\\') out[a++] = '\\';
    memcpy(out + a, leaf, (b + 1) * sizeof(WCHAR));
    return true;
}

typedef struct {
    MTK_MTP_OBJECT object;
    MTK_MTP_UPLOAD upload;
} SMOKE_OBJECTS;

static DWORD exercise(const WCHAR *parent)
{
    static const WCHAR hex[] = L"0123456789abcdef";
    WCHAR leaf[] = L"t70-mtp-smoke-0000000000000000";
    ULONGLONG suffix = GetTickCount64() ^ ((ULONGLONG)GetCurrentProcessId() << 32);
    for (size_t i = 0; i < 16; ++i) leaf[ARRAYSIZE(leaf) - 2 - i] = hex[(suffix >> (4 * i)) & 15];
    WCHAR folder[MAX_PATH], seed[MAX_PATH], incoming[MAX_PATH];
    DWORD status = 0;
    if (!joinPath(folder, ARRAYSIZE(folder), parent, leaf) ||
        !joinPath(seed, ARRAYSIZE(seed), folder, L"seed.txt") ||
        !joinPath(incoming, ARRAYSIZE(incoming), folder, L"incoming.txt"))
        return ERROR_BAD_PATHNAME;
    if (!CreateDirectoryW(folder, NULL)) return GetLastError();

    WIN_MTP_STORE *store = NULL;
    bool createdSeed = false, committed = false;
    HANDLE file = INVALID_HANDLE_VALUE;
    SMOKE_OBJECTS *objects = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*objects));
    REQUIRE(objects != NULL);
    file = CreateFileW(seed, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    REQUIRE(file != INVALID_HANDLE_VALUE);
    createdSeed = true;
    DWORD bytes = 0;
    REQUIRE(WriteFile(file, "seed", 4, &bytes, NULL) && bytes == 4);
    CloseHandle(file);
    file = INVALID_HANDLE_VALUE;

    REQUIRE(WinMtpStoreOpen(folder, true, NULL, &store) == WIN_MTP_STORE_OK);
    MTK_MTP_STORE callbacks;
    WinMtpStoreCallbacks(store, &callbacks);
    uint64_t list = 0;
    uint32_t count = 0;
    REQUIRE(callbacks.ListOpen(store, MTK_MTP_ROOT, 0, &list, &count) == MtkMtpRcOk && count == 1);
    REQUIRE(callbacks.ListAt(store, list, 0, &objects->object) == MtkMtpRcOk &&
            objects->object.Size == 4);
    callbacks.ListClose(store, list);

    uint64_t reader = 0, size = 0;
    BYTE read[4];
    REQUIRE(callbacks.ReadOpen(store, objects->object.Handle, &reader, &size) == MtkMtpRcOk && size == 4);
    REQUIRE(callbacks.ReadAt(store, reader, 0, read, sizeof(read)) == MtkMtpRcOk && !memcmp(read, "seed", 4));
    callbacks.ReadClose(store, reader);

    const WCHAR name[] = L"incoming.txt";
    MTK_MTP_UPLOAD *upload = &objects->upload;
    upload->Parent = MTK_MTP_ROOT;
    upload->Format = MTK_MTP_FORMAT_FILE;
    upload->Size = 4;
    upload->Name.Length = ARRAYSIZE(name) - 1;
    memcpy(upload->Name.Text, name, upload->Name.Length * sizeof(WCHAR));
    uint64_t cookie = 0;
    uint32_t handle = 0;
    REQUIRE(callbacks.BeginUpload(store, upload, &cookie, &handle) == MtkMtpRcOk);
    REQUIRE(callbacks.WriteUpload(store, cookie, 0, (const BYTE *)"data", 2) == MtkMtpRcOk);
    REQUIRE(GetFileAttributesW(incoming) == INVALID_FILE_ATTRIBUTES);
    REQUIRE(callbacks.CommitUpload(store, cookie) != MtkMtpRcOk);
    callbacks.AbortUpload(store, cookie);
    REQUIRE(GetFileAttributesW(incoming) == INVALID_FILE_ATTRIBUTES);
    REQUIRE(callbacks.BeginUpload(store, upload, &cookie, &handle) == MtkMtpRcOk);
    REQUIRE(callbacks.WriteUpload(store, cookie, 0, (const BYTE *)"da", 2) == MtkMtpRcOk);
    REQUIRE(callbacks.WriteUpload(store, cookie, 2, (const BYTE *)"ta", 2) == MtkMtpRcOk);
    REQUIRE(callbacks.CommitUpload(store, cookie) == MtkMtpRcOk);
    committed = true;
    REQUIRE(callbacks.Lookup(store, handle, &objects->object) == MtkMtpRcOk && objects->object.Size == 4);
    file = CreateFileW(incoming, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    REQUIRE(file != INVALID_HANDLE_VALUE);
    REQUIRE(ReadFile(file, read, sizeof(read), &bytes, NULL) && bytes == 4 && !memcmp(read, "data", 4));
    CloseHandle(file);
    file = INVALID_HANDLE_VALUE;
    REQUIRE(callbacks.Delete(store, handle) == MtkMtpRcOk);
    committed = false;
    REQUIRE(GetFileAttributesW(incoming) == INVALID_FILE_ATTRIBUTES);

done:
    if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    if (store) WinMtpStoreClose(store);
    if (objects) HeapFree(GetProcessHeap(), 0, objects);
    if (committed) DeleteFileW(incoming);
    if (createdSeed) DeleteFileW(seed);
    BOOL removed = RemoveDirectoryW(folder);
    if (!status && !removed) status = GetLastError();
    return status;
}

extern void __security_init_cookie(void);

__declspec(safebuffers) void WINAPI MtpSmokeEntry(void)
{
    __security_init_cookie();
    int argc = 0;
    WCHAR **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    DWORD status = argv && argc == 2 ? exercise(argv[1]) : ERROR_INVALID_PARAMETER;
    if (argv) LocalFree(argv);
    if (!status) {
        static const char success[] = "Native Windows MTP storage smoke passed.\r\n";
        DWORD wrote;
        WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), success, sizeof(success) - 1, &wrote, NULL);
    }
    ExitProcess(status);
}
