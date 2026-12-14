// SPDX-License-Identifier: BSD-2-Clause-Patent
/* Linux implementation of MnlPlatform.h, used by the host tests. */
#define _GNU_SOURCE
#include "MnlPlatform.h"
#include "../MnlHost.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

size_t MnlOsPageSize(void)
{
    return (size_t)sysconf(_SC_PAGESIZE);
}

void *MnlOsReserve(size_t Size)
{
    void *P = mmap(NULL, Size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return P == MAP_FAILED ? NULL : P;
}

int MnlOsProtect(void *Address, size_t Size, int Protection)
{
    int P = (Protection & MNL_PROT_READ ? PROT_READ : 0) | (Protection & MNL_PROT_WRITE ? PROT_WRITE : 0) |
            (Protection & MNL_PROT_EXEC ? PROT_EXEC : 0);
    if (mprotect(Address, Size, P) == 0) return MNL_OK;
    return (Protection & MNL_PROT_EXEC) ? MNL_E_EXEC : MNL_E_MEMORY;
}

void MnlOsRelease(void *Address, size_t Size)
{
    if (Address) munmap(Address, Size);
}

void MnlOsFlushCode(const void *Address, size_t Size)
{
    __builtin___clear_cache((char *)Address, (char *)Address + Size);
}

void *MnlOsAlloc(size_t Size) { return malloc(Size); }
void MnlOsFree(void *Pointer) { free(Pointer); }

static long Futex(volatile void *Word, int Op, uint32_t Value, const struct timespec *Timeout)
{
    return syscall(SYS_futex, Word, Op | FUTEX_PRIVATE_FLAG, Value, Timeout, NULL, 0);
}

int MnlOsWaitWord(volatile uint32_t *Word, uint32_t Expected, uint32_t TimeoutMs)
{
    struct timespec T, *Tp = NULL;
    if (TimeoutMs != MNL_OS_INFINITE) {
        T.tv_sec = TimeoutMs / 1000;
        T.tv_nsec = (long)(TimeoutMs % 1000) * 1000000L;
        Tp = &T;
    }
    if (Futex(Word, FUTEX_WAIT, Expected, Tp) && errno == ETIMEDOUT) return MNL_E_TIMEOUT;
    return 0;
}

void MnlOsWakeWord(volatile uint32_t *Word, int All)
{
    Futex(Word, FUTEX_WAKE, All ? INT_MAX : 1, NULL);
}

struct MNL_OS_THREAD {
    pthread_t Thread;
    void (*Entry)(void *);
    void *Argument;
    MNL_OS_LOCK Lock;
    MNL_OS_COND Done;
    int Finished;
    int Refs;
};

static void ThreadRelease(MNL_OS_THREAD *T)
{
    MnlOsLock(&T->Lock);
    int Left = --T->Refs;
    MnlOsUnlock(&T->Lock);
    if (!Left) free(T);
}

static void *ThreadMain(void *Arg)
{
    MNL_OS_THREAD *T = Arg;
    T->Entry(T->Argument);
    MnlOsLock(&T->Lock);
    T->Finished = 1;
    MnlOsCondBroadcast(&T->Done);
    MnlOsUnlock(&T->Lock);
    ThreadRelease(T);
    return NULL;
}

int MnlOsThreadStart(MNL_OS_THREAD **Thread, void (*Entry)(void *), void *Argument, size_t StackSize)
{
    MNL_OS_THREAD *T = calloc(1, sizeof(*T));
    pthread_attr_t A;
    if (!T) return MNL_E_MEMORY;
    T->Entry = Entry;
    T->Argument = Argument;
    T->Refs = 2;
    pthread_attr_init(&A);
    if (StackSize) pthread_attr_setstacksize(&A, StackSize < (size_t)PTHREAD_STACK_MIN ? (size_t)PTHREAD_STACK_MIN : StackSize);
    int R = pthread_create(&T->Thread, &A, ThreadMain, T);
    pthread_attr_destroy(&A);
    if (R) {
        free(T);
        return MNL_E_MEMORY;
    }
    *Thread = T;
    return MNL_OK;
}

int MnlOsThreadWait(MNL_OS_THREAD *T, uint32_t TimeoutMs)
{
    uint64_t Deadline = MnlOsMonotonicNs() + (uint64_t)TimeoutMs * 1000000ull;
    MnlOsLock(&T->Lock);
    while (!T->Finished) {
        uint64_t Now = MnlOsMonotonicNs();
        if (TimeoutMs != MNL_OS_INFINITE && Now >= Deadline) break;
        uint32_t Left = TimeoutMs == MNL_OS_INFINITE ? MNL_OS_INFINITE : (uint32_t)((Deadline - Now + 999999) / 1000000);
        MnlOsCondWait(&T->Done, &T->Lock, Left);
    }
    int Finished = T->Finished;
    MnlOsUnlock(&T->Lock);
    return Finished ? MNL_OK : MNL_E_TIMEOUT;
}

void MnlOsThreadClose(MNL_OS_THREAD *T)
{
    if (!T) return;
    MnlOsLock(&T->Lock);
    int Finished = T->Finished;
    MnlOsUnlock(&T->Lock);
    if (Finished) pthread_join(T->Thread, NULL);
    else pthread_detach(T->Thread);
    ThreadRelease(T);
}

static pthread_key_t TlsKey;
static pthread_once_t TlsOnce = PTHREAD_ONCE_INIT;
static void TlsInit(void) { pthread_key_create(&TlsKey, NULL); }

void *MnlOsTlsGet(void)
{
    pthread_once(&TlsOnce, TlsInit);
    return pthread_getspecific(TlsKey);
}

void MnlOsTlsSet(void *Value)
{
    pthread_once(&TlsOnce, TlsInit);
    pthread_setspecific(TlsKey, Value);
}

void MnlOsYield(void) { sched_yield(); }

uint64_t MnlOsMonotonicNs(void)
{
    struct timespec T;
    clock_gettime(CLOCK_MONOTONIC, &T);
    return (uint64_t)T.tv_sec * 1000000000ull + (uint64_t)T.tv_nsec;
}

int64_t MnlOsRealtimeNs(void)
{
    struct timespec T;
    clock_gettime(CLOCK_REALTIME, &T);
    return (int64_t)T.tv_sec * 1000000000ll + T.tv_nsec;
}

struct MNL_OS_FILE {
    int Fd;
};

int MnlOsFileOpen(const char *Path, int Mode, MNL_OS_FILE **File)
{
    int Flags = O_CLOEXEC;
    if ((Mode & MNL_OS_READ) && (Mode & MNL_OS_WRITE)) Flags |= O_RDWR;
    else if (Mode & MNL_OS_WRITE) Flags |= O_WRONLY;
    else Flags |= O_RDONLY;
    if (Mode & MNL_OS_CREATE) Flags |= O_CREAT;
    if (Mode & MNL_OS_TRUNCATE) Flags |= O_TRUNC;
    if (Mode & MNL_OS_APPEND) Flags |= O_APPEND;
    if (Mode & MNL_OS_EXCLUSIVE) Flags |= O_EXCL;
    int Fd = open(Path, Flags, 0660);
    if (Fd < 0) return -errno;
    MNL_OS_FILE *F = malloc(sizeof(*F));
    if (!F) {
        close(Fd);
        return -ENOMEM;
    }
    F->Fd = Fd;
    *File = F;
    return MNL_OK;
}

int64_t MnlOsFileRead(MNL_OS_FILE *File, void *Buffer, size_t Size)
{
    ssize_t R = read(File->Fd, Buffer, Size);
    return R < 0 ? -errno : R;
}

int64_t MnlOsFileWrite(MNL_OS_FILE *File, const void *Buffer, size_t Size)
{
    ssize_t R = write(File->Fd, Buffer, Size);
    return R < 0 ? -errno : R;
}

int64_t MnlOsFileSeek(MNL_OS_FILE *File, int64_t Offset, int Whence)
{
    off_t R = lseek(File->Fd, Offset, Whence == 0 ? SEEK_SET : Whence == 1 ? SEEK_CUR : SEEK_END);
    return R < 0 ? -errno : R;
}

int MnlOsFileFlush(MNL_OS_FILE *File)
{
    return fsync(File->Fd) ? -errno : 0;
}

void MnlOsFileClose(MNL_OS_FILE *File)
{
    if (File) {
        close(File->Fd);
        free(File);
    }
}

int MnlOsStat(const char *Path, MNL_OS_STAT *Stat)
{
    struct stat S;
    if (stat(Path, &S)) return -errno;
    Stat->IsDirectory = S_ISDIR(S.st_mode);
    Stat->Size = (uint64_t)S.st_size;
    Stat->ModifiedSec = S.st_mtim.tv_sec;
    Stat->ModifiedNsec = S.st_mtim.tv_nsec;
    return 0;
}

int MnlOsMkdir(const char *Path) { return mkdir(Path, 0770) ? -errno : 0; }

int MnlOsRemove(const char *Path)
{
    if (unlink(Path) == 0) return 0;
    if (errno == EISDIR || errno == EPERM) return rmdir(Path) ? -errno : 0;
    return -errno;
}

int MnlOsRename(const char *From, const char *To) { return rename(From, To) ? -errno : 0; }

struct MNL_OS_DIR {
    DIR *D;
};

int MnlOsDirOpen(const char *Path, MNL_OS_DIR **Dir)
{
    DIR *D = opendir(Path);
    if (!D) return -errno;
    MNL_OS_DIR *R = malloc(sizeof(*R));
    if (!R) {
        closedir(D);
        return -ENOMEM;
    }
    R->D = D;
    *Dir = R;
    return 0;
}

int MnlOsDirNext(MNL_OS_DIR *Dir, char *Name, size_t NameSize, int *IsDirectory)
{
    errno = 0;
    struct dirent *E = readdir(Dir->D);
    if (!E) return errno ? -errno : 0;
    size_t N = strlen(E->d_name);
    if (N >= NameSize) N = NameSize - 1;
    memcpy(Name, E->d_name, N);
    Name[N] = 0;
    *IsDirectory = E->d_type == DT_DIR;
    return 1;
}

void MnlOsDirClose(MNL_OS_DIR *Dir)
{
    if (Dir) {
        closedir(Dir->D);
        free(Dir);
    }
}

char MnlOsPathSeparator(void) { return '/'; }

int MnlOsCheckThreadRegister(void)
{
    /* Linux keeps TPIDR_EL0 per thread; the C library depends on it. */
    return MNL_OK;
}
