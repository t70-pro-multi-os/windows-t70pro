// SPDX-License-Identifier: BSD-2-Clause-Patent
/* Windows ARM64 user-mode implementation of MnlPlatform.h. */
#include <windows.h>

#include "MnlPlatform.h"
#include "../MnlHost.h"

#define E_PERM 1
#define E_NOENT 2
#define E_IO 5
#define E_BADF 9
#define E_NOMEM 12
#define E_ACCES 13
#define E_EXIST 17
#define E_NOTDIR 20
#define E_ISDIR 21
#define E_INVAL 22
#define E_NOSPC 28
#define E_NAMETOOLONG 36
#define E_NOTEMPTY 39

static int ErrnoFromWin32(DWORD Error)
{
    switch (Error) {
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
    case ERROR_INVALID_DRIVE:
    case ERROR_BAD_NETPATH:
        return -E_NOENT;
    case ERROR_ACCESS_DENIED:
    case ERROR_SHARING_VIOLATION:
    case ERROR_LOCK_VIOLATION:
        return -E_ACCES;
    case ERROR_FILE_EXISTS:
    case ERROR_ALREADY_EXISTS:
        return -E_EXIST;
    case ERROR_DIRECTORY:
        return -E_NOTDIR;
    case ERROR_DIR_NOT_EMPTY:
        return -E_NOTEMPTY;
    case ERROR_DISK_FULL:
    case ERROR_HANDLE_DISK_FULL:
        return -E_NOSPC;
    case ERROR_NOT_ENOUGH_MEMORY:
    case ERROR_OUTOFMEMORY:
        return -E_NOMEM;
    case ERROR_FILENAME_EXCED_RANGE:
        return -E_NAMETOOLONG;
    case ERROR_INVALID_HANDLE:
        return -E_BADF;
    case ERROR_INVALID_PARAMETER:
    case ERROR_INVALID_NAME:
        return -E_INVAL;
    case ERROR_PRIVILEGE_NOT_HELD:
        return -E_PERM;
    default:
        return -E_IO;
    }
}

size_t MnlOsPageSize(void)
{
    SYSTEM_INFO Info;
    GetSystemInfo(&Info);
    return Info.dwPageSize;
}

void *MnlOsReserve(size_t Size)
{
    return VirtualAlloc(NULL, Size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
}

int MnlOsProtect(void *Address, size_t Size, int Protection)
{
    DWORD New, Old;
    switch (Protection) {
    case MNL_PROT_NONE:
        New = PAGE_NOACCESS;
        break;
    case MNL_PROT_READ:
        New = PAGE_READONLY;
        break;
    case MNL_PROT_READ | MNL_PROT_WRITE:
        New = PAGE_READWRITE;
        break;
    case MNL_PROT_READ | MNL_PROT_EXEC:
    case MNL_PROT_EXEC:
        New = PAGE_EXECUTE_READ;
        break;
    default:
        return MNL_E_IMAGE;
    }
    if (VirtualProtect(Address, Size, New, &Old)) return MNL_OK;
    /* dynamic-code policy or a similar mitigation refuses executable pages */
    return (Protection & MNL_PROT_EXEC) ? MNL_E_EXEC : MNL_E_MEMORY;
}

void MnlOsRelease(void *Address, size_t Size)
{
    (void)Size;
    if (Address) VirtualFree(Address, 0, MEM_RELEASE);
}

void MnlOsFlushCode(const void *Address, size_t Size)
{
    FlushInstructionCache(GetCurrentProcess(), Address, Size);
}

void *MnlOsAlloc(size_t Size)
{
    return HeapAlloc(GetProcessHeap(), 0, Size ? Size : 1);
}

void MnlOsFree(void *Pointer)
{
    if (Pointer) HeapFree(GetProcessHeap(), 0, Pointer);
}

int MnlOsWaitWord(volatile uint32_t *Word, uint32_t Expected, uint32_t TimeoutMs)
{
    if (!WaitOnAddress(Word, &Expected, sizeof(Expected), TimeoutMs == MNL_OS_INFINITE ? INFINITE : TimeoutMs) &&
        GetLastError() == ERROR_TIMEOUT) {
        return MNL_E_TIMEOUT;
    }
    return 0;
}

void MnlOsWakeWord(volatile uint32_t *Word, int All)
{
    if (All) WakeByAddressAll((PVOID)Word);
    else WakeByAddressSingle((PVOID)Word);
}

struct MNL_OS_THREAD {
    HANDLE Handle;
    void (*Entry)(void *);
    void *Argument;
    volatile LONG Refs; /* the creator's handle and the running thread */
};

static void ThreadRelease(MNL_OS_THREAD *T)
{
    if (InterlockedDecrement(&T->Refs) == 0) {
        MnlOsFree(T);
    }
}

static DWORD WINAPI ThreadMain(LPVOID Arg)
{
    MNL_OS_THREAD *T = Arg;
    void (*Entry)(void *) = T->Entry;
    void *Argument = T->Argument;
    ThreadRelease(T);
    Entry(Argument);
    return 0;
}

int MnlOsThreadStart(MNL_OS_THREAD **Thread, void (*Entry)(void *), void *Argument, size_t StackSize)
{
    MNL_OS_THREAD *T = MnlOsAlloc(sizeof(*T));
    if (!T) return MNL_E_MEMORY;
    T->Entry = Entry;
    T->Argument = Argument;
    T->Refs = 2;
    /* Without STACK_SIZE_PARAM_IS_A_RESERVATION the whole stack is committed
     * up front: bionic code allocates large frames without probing the guard
     * page, so it needs a stack that is already mapped. */
    T->Handle = CreateThread(NULL, StackSize, ThreadMain, T, 0, NULL);
    if (!T->Handle) {
        MnlOsFree(T);
        return MNL_E_MEMORY;
    }
    *Thread = T;
    return MNL_OK;
}

int MnlOsThreadWait(MNL_OS_THREAD *T, uint32_t TimeoutMs)
{
    DWORD R = WaitForSingleObject(T->Handle, TimeoutMs == MNL_OS_INFINITE ? INFINITE : TimeoutMs);
    return R == 0 /* WAIT_OBJECT_0 */ ? MNL_OK : MNL_E_TIMEOUT;
}

void MnlOsThreadClose(MNL_OS_THREAD *T)
{
    if (!T) return;
    CloseHandle(T->Handle);
    ThreadRelease(T);
}

static INIT_ONCE TlsOnce = INIT_ONCE_STATIC_INIT;
static DWORD TlsIndex = TLS_OUT_OF_INDEXES;

static BOOL CALLBACK TlsInit(PINIT_ONCE Once, PVOID Parameter, PVOID *Context)
{
    (void)Once, (void)Parameter, (void)Context;
    TlsIndex = TlsAlloc();
    return TlsIndex != TLS_OUT_OF_INDEXES;
}

void *MnlOsTlsGet(void)
{
    if (!InitOnceExecuteOnce(&TlsOnce, TlsInit, NULL, NULL)) return NULL;
    return TlsGetValue(TlsIndex);
}

void MnlOsTlsSet(void *Value)
{
    if (InitOnceExecuteOnce(&TlsOnce, TlsInit, NULL, NULL)) TlsSetValue(TlsIndex, Value);
}

void MnlOsYield(void)
{
    SwitchToThread();
}

uint64_t MnlOsMonotonicNs(void)
{
    LARGE_INTEGER Counter, Frequency;
    QueryPerformanceCounter(&Counter);
    QueryPerformanceFrequency(&Frequency);
    uint64_t C = (uint64_t)Counter.QuadPart, F = (uint64_t)Frequency.QuadPart;
    return C / F * 1000000000ull + C % F * 1000000000ull / F;
}

int64_t MnlOsRealtimeNs(void)
{
    FILETIME Ft;
    GetSystemTimePreciseAsFileTime(&Ft);
    uint64_t T = (uint64_t)Ft.dwHighDateTime << 32 | Ft.dwLowDateTime;
    return ((int64_t)T - 116444736000000000ll) * 100;
}

/* UTF-8 path to a heap UTF-16 string with the \\?\ prefix for absolute
 * drive paths, so that long paths work. */
static WCHAR *WidePath(const char *Path)
{
    int N = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, Path, -1, NULL, 0);
    if (N <= 0) return NULL;
    int Prefix = (Path[0] && Path[1] == ':' && (Path[2] == '\\' || Path[2] == '/')) ? 4 : 0;
    WCHAR *W = MnlOsAlloc(((size_t)N + (size_t)Prefix) * sizeof(WCHAR));
    if (!W) return NULL;
    if (Prefix) {
        W[0] = L'\\', W[1] = L'\\', W[2] = L'?', W[3] = L'\\';
    }
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, Path, -1, W + Prefix, N);
    for (WCHAR *P = W + Prefix; *P; P++) {
        if (*P == L'/') *P = L'\\';
    }
    return W;
}

struct MNL_OS_FILE {
    HANDLE Handle;
    int Append;
};

int MnlOsFileOpen(const char *Path, int Mode, MNL_OS_FILE **File)
{
    WCHAR *W = WidePath(Path);
    if (!W) return -E_INVAL;
    DWORD Access = (Mode & MNL_OS_READ ? GENERIC_READ : 0) | (Mode & MNL_OS_WRITE ? GENERIC_WRITE : 0);
    DWORD Disposition;
    if (Mode & MNL_OS_CREATE) {
        Disposition = (Mode & MNL_OS_EXCLUSIVE) ? CREATE_NEW : (Mode & MNL_OS_TRUNCATE) ? CREATE_ALWAYS : OPEN_ALWAYS;
    } else {
        Disposition = (Mode & MNL_OS_TRUNCATE) ? TRUNCATE_EXISTING : OPEN_EXISTING;
    }
    HANDLE H = CreateFileW(W, Access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, Disposition,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    DWORD Error = GetLastError();
    MnlOsFree(W);
    if (H == INVALID_HANDLE_VALUE) return ErrnoFromWin32(Error);
    MNL_OS_FILE *F = MnlOsAlloc(sizeof(*F));
    if (!F) {
        CloseHandle(H);
        return -E_NOMEM;
    }
    F->Handle = H;
    F->Append = (Mode & MNL_OS_APPEND) != 0;
    *File = F;
    return MNL_OK;
}

int64_t MnlOsFileRead(MNL_OS_FILE *File, void *Buffer, size_t Size)
{
    DWORD Done = 0;
    if (Size > 0x40000000) Size = 0x40000000;
    if (!ReadFile(File->Handle, Buffer, (DWORD)Size, &Done, NULL)) {
        DWORD E = GetLastError();
        return E == ERROR_HANDLE_EOF ? 0 : ErrnoFromWin32(E);
    }
    return Done;
}

int64_t MnlOsFileWrite(MNL_OS_FILE *File, const void *Buffer, size_t Size)
{
    DWORD Done = 0;
    if (Size > 0x40000000) Size = 0x40000000;
    if (File->Append) {
        LARGE_INTEGER Zero = {0};
        SetFilePointerEx(File->Handle, Zero, NULL, FILE_END);
    }
    if (!WriteFile(File->Handle, Buffer, (DWORD)Size, &Done, NULL)) return ErrnoFromWin32(GetLastError());
    return Done;
}

int64_t MnlOsFileSeek(MNL_OS_FILE *File, int64_t Offset, int Whence)
{
    LARGE_INTEGER Move, New;
    Move.QuadPart = Offset;
    if (!SetFilePointerEx(File->Handle, Move, &New, Whence == 0 ? FILE_BEGIN : Whence == 1 ? FILE_CURRENT : FILE_END)) {
        return ErrnoFromWin32(GetLastError());
    }
    return New.QuadPart;
}

int MnlOsFileFlush(MNL_OS_FILE *File)
{
    return FlushFileBuffers(File->Handle) ? 0 : ErrnoFromWin32(GetLastError());
}

void MnlOsFileClose(MNL_OS_FILE *File)
{
    if (File) {
        CloseHandle(File->Handle);
        MnlOsFree(File);
    }
}

int MnlOsStat(const char *Path, MNL_OS_STAT *Stat)
{
    WIN32_FILE_ATTRIBUTE_DATA A;
    WCHAR *W = WidePath(Path);
    if (!W) return -E_INVAL;
    BOOL Ok = GetFileAttributesExW(W, GetFileExInfoStandard, &A);
    DWORD Error = GetLastError();
    MnlOsFree(W);
    if (!Ok) return ErrnoFromWin32(Error);
    Stat->IsDirectory = (A.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    Stat->Size = (uint64_t)A.nFileSizeHigh << 32 | A.nFileSizeLow;
    int64_t T = (int64_t)((uint64_t)A.ftLastWriteTime.dwHighDateTime << 32 | A.ftLastWriteTime.dwLowDateTime) -
                116444736000000000ll;
    Stat->ModifiedSec = T / 10000000;
    Stat->ModifiedNsec = T % 10000000 * 100;
    return 0;
}

int MnlOsMkdir(const char *Path)
{
    WCHAR *W = WidePath(Path);
    if (!W) return -E_INVAL;
    BOOL Ok = CreateDirectoryW(W, NULL);
    DWORD Error = GetLastError();
    MnlOsFree(W);
    return Ok ? 0 : ErrnoFromWin32(Error);
}

int MnlOsRemove(const char *Path)
{
    WCHAR *W = WidePath(Path);
    if (!W) return -E_INVAL;
    BOOL Ok = DeleteFileW(W);
    DWORD Error = GetLastError();
    if (!Ok && (Error == ERROR_ACCESS_DENIED || Error == ERROR_DIRECTORY)) {
        DWORD Attributes = GetFileAttributesW(W);
        if (Attributes != INVALID_FILE_ATTRIBUTES && (Attributes & FILE_ATTRIBUTE_DIRECTORY)) {
            Ok = RemoveDirectoryW(W);
            Error = GetLastError();
        }
    }
    MnlOsFree(W);
    return Ok ? 0 : ErrnoFromWin32(Error);
}

int MnlOsRename(const char *From, const char *To)
{
    WCHAR *A = WidePath(From), *B = WidePath(To);
    BOOL Ok = A && B && MoveFileExW(A, B, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    DWORD Error = GetLastError();
    MnlOsFree(A);
    MnlOsFree(B);
    if (!A || !B) return -E_INVAL;
    return Ok ? 0 : ErrnoFromWin32(Error);
}

struct MNL_OS_DIR {
    HANDLE Find;
    WIN32_FIND_DATAW Data;
    int Pending;
};

int MnlOsDirOpen(const char *Path, MNL_OS_DIR **Dir)
{
    size_t N = 0;
    while (Path[N]) N++;
    char *Pattern = MnlOsAlloc(N + 3);
    if (!Pattern) return -E_NOMEM;
    for (size_t I = 0; I < N; I++) Pattern[I] = Path[I];
    Pattern[N] = '\\', Pattern[N + 1] = '*', Pattern[N + 2] = 0;
    WCHAR *W = WidePath(Pattern);
    MnlOsFree(Pattern);
    if (!W) return -E_INVAL;
    MNL_OS_DIR *D = MnlOsAlloc(sizeof(*D));
    if (!D) {
        MnlOsFree(W);
        return -E_NOMEM;
    }
    D->Find = FindFirstFileW(W, &D->Data);
    DWORD Error = GetLastError();
    MnlOsFree(W);
    if (D->Find == INVALID_HANDLE_VALUE) {
        MnlOsFree(D);
        return ErrnoFromWin32(Error);
    }
    D->Pending = 1;
    *Dir = D;
    return 0;
}

int MnlOsDirNext(MNL_OS_DIR *Dir, char *Name, size_t NameSize, int *IsDirectory)
{
    if (!Dir->Pending) {
        if (!FindNextFileW(Dir->Find, &Dir->Data)) {
            DWORD E = GetLastError();
            return E == ERROR_NO_MORE_FILES ? 0 : ErrnoFromWin32(E);
        }
    }
    Dir->Pending = 0;
    int N = WideCharToMultiByte(CP_UTF8, 0, Dir->Data.cFileName, -1, Name, (int)NameSize, NULL, NULL);
    if (N <= 0) Name[0] = 0;
    *IsDirectory = (Dir->Data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    return 1;
}

void MnlOsDirClose(MNL_OS_DIR *Dir)
{
    if (Dir) {
        FindClose(Dir->Find);
        MnlOsFree(Dir);
    }
}

char MnlOsPathSeparator(void)
{
    return '\\';
}

int MnlOsCheckThreadRegister(void)
{
    uint64_t Saved, Probe = (uint64_t)(uintptr_t)&Saved ^ 0x5a5a5a5a5a5a0000ull, Seen = 0;
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(Saved));
    for (int I = 0; I < 3 && Seen == 0; I++) {
        __asm__ volatile("msr tpidr_el0, %0" : : "r"(Probe) : "memory");
        Sleep(2); /* blocks, so another thread runs on this core */
        uint64_t Now;
        __asm__ volatile("mrs %0, tpidr_el0" : "=r"(Now));
        __asm__ volatile("msr tpidr_el0, %0" : : "r"(Saved) : "memory");
        if (Now != Probe) Seen = 1;
    }
    return Seen ? MNL_E_EXEC : MNL_OK;
}
