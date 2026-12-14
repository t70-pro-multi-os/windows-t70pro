// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MNL_PLATFORM_H
#define MNL_PLATFORM_H
/*
 * Operating-system services used by the engine. MnlPlatformWin.c
 * implements them for a Windows ARM64 user-mode process, MnlPlatformPosix.c
 * for the Linux AArch64 host tests. Errors are negative bionic errno values
 * (or MNL_E_* where stated) so that shims can pass them to libmnl unchanged.
 */
#include <stddef.h>
#include <stdint.h>

#define MNL_OS_INFINITE 0xffffffffu

#define MNL_PROT_NONE 0
#define MNL_PROT_READ 1
#define MNL_PROT_WRITE 2
#define MNL_PROT_EXEC 4

size_t MnlOsPageSize(void);
/* Reserves and commits Size bytes of zeroed read-write memory. */
void *MnlOsReserve(size_t Size);
/* MNL_OK, MNL_E_EXEC when the process refuses executable memory, or
 * MNL_E_MEMORY. */
int MnlOsProtect(void *Address, size_t Size, int Protection);
void MnlOsRelease(void *Address, size_t Size);
void MnlOsFlushCode(const void *Address, size_t Size);

void *MnlOsAlloc(size_t Size);
void MnlOsFree(void *Pointer);

/* Futex-style wait: blocks while *Word == Expected, at most TimeoutMs.
 * Returns 0 (woken, changed or spurious) or MNL_E_TIMEOUT. */
int MnlOsWaitWord(volatile uint32_t *Word, uint32_t Expected, uint32_t TimeoutMs);
void MnlOsWakeWord(volatile uint32_t *Word, int All);

/* Locks and conditions built on MnlOsWaitWord (MnlSync.c). A zero-filled
 * object is ready to use and needs no cleanup. A lock may be released by
 * another thread than the one that took it (bionic normal mutexes allow it). */
typedef struct {
    volatile uint32_t Word;
    uint32_t Reserved;
} MNL_OS_LOCK;
typedef struct {
    volatile uint32_t Sequence;
    uint32_t Reserved;
} MNL_OS_COND;

void MnlOsLock(MNL_OS_LOCK *Lock);
int MnlOsTryLock(MNL_OS_LOCK *Lock); /* 1 when acquired */
void MnlOsUnlock(MNL_OS_LOCK *Lock);
/* Releases Lock while waiting; returns 0 when woken (possibly spuriously)
 * or MNL_E_TIMEOUT. Lock is held again on return. */
int MnlOsCondWait(MNL_OS_COND *Cond, MNL_OS_LOCK *Lock, uint32_t TimeoutMs);
/* Same, but returns 0 only if the sequence moved past Seen (a signal or
 * broadcast happened after Seen was read), MNL_E_TIMEOUT otherwise. */
int MnlOsCondWaitSeen(MNL_OS_COND *Cond, MNL_OS_LOCK *Lock, uint32_t Seen, uint32_t TimeoutMs);
void MnlOsCondSignal(MNL_OS_COND *Cond);
void MnlOsCondBroadcast(MNL_OS_COND *Cond);

typedef struct MNL_OS_THREAD MNL_OS_THREAD;
int MnlOsThreadStart(MNL_OS_THREAD **Thread, void (*Entry)(void *), void *Argument, size_t StackSize);
/* MNL_OK once the thread has finished, MNL_E_TIMEOUT otherwise. */
int MnlOsThreadWait(MNL_OS_THREAD *Thread, uint32_t TimeoutMs);
/* Frees the handle; a running thread continues detached. */
void MnlOsThreadClose(MNL_OS_THREAD *Thread);
void *MnlOsTlsGet(void);
void MnlOsTlsSet(void *Value);
void MnlOsYield(void);

uint64_t MnlOsMonotonicNs(void);
int64_t MnlOsRealtimeNs(void); /* since 1970-01-01T00:00:00Z */

#define MNL_OS_READ 0x1
#define MNL_OS_WRITE 0x2
#define MNL_OS_CREATE 0x4
#define MNL_OS_TRUNCATE 0x8
#define MNL_OS_APPEND 0x10
#define MNL_OS_EXCLUSIVE 0x20

typedef struct MNL_OS_FILE MNL_OS_FILE;
typedef struct MNL_OS_DIR MNL_OS_DIR;
typedef struct {
    int IsDirectory;
    uint64_t Size;
    int64_t ModifiedSec;
    int64_t ModifiedNsec;
} MNL_OS_STAT;

/* Paths are host paths in UTF-8. */
int MnlOsFileOpen(const char *Path, int Mode, MNL_OS_FILE **File);
int64_t MnlOsFileRead(MNL_OS_FILE *File, void *Buffer, size_t Size);
int64_t MnlOsFileWrite(MNL_OS_FILE *File, const void *Buffer, size_t Size);
int64_t MnlOsFileSeek(MNL_OS_FILE *File, int64_t Offset, int Whence); /* 0 set, 1 cur, 2 end */
int MnlOsFileFlush(MNL_OS_FILE *File);
void MnlOsFileClose(MNL_OS_FILE *File);
int MnlOsStat(const char *Path, MNL_OS_STAT *Stat);
int MnlOsMkdir(const char *Path);
int MnlOsRemove(const char *Path); /* file or empty directory */
int MnlOsRename(const char *From, const char *To);
int MnlOsDirOpen(const char *Path, MNL_OS_DIR **Dir);
/* 1 with an entry, 0 at the end, or -errno. */
int MnlOsDirNext(MNL_OS_DIR *Dir, char *Name, size_t NameSize, int *IsDirectory);
void MnlOsDirClose(MNL_OS_DIR *Dir);
char MnlOsPathSeparator(void);

/* Checks that a value written to TPIDR_EL0 survives blocking waits and
 * context switches on this thread. MNL_OK or MNL_E_EXEC. */
int MnlOsCheckThreadRegister(void);

#endif
