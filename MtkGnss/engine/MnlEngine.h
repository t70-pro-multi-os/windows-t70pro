// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MNL_ENGINE_H
#define MNL_ENGINE_H
/*
 * Internal state of the MNL host: engine threads, bionic emulation tables
 * and the mnld-equivalent driver. Layout constants below are the LP64
 * bionic ABI that libmnl was compiled against.
 */
#include <stddef.h>
#include <stdint.h>

#include "../MnlHost.h"
#include "MnlAsm.h"
#include "MnlElf.h"
#include "MnlFormat.h"
#include "MnlPlatform.h"

/* bionic errno values (asm-generic) */
#define BN_EPERM 1
#define BN_ENOENT 2
#define BN_ESRCH 3
#define BN_EINTR 4
#define BN_EIO 5
#define BN_EBADF 9
#define BN_EAGAIN 11
#define BN_ENOMEM 12
#define BN_EACCES 13
#define BN_EFAULT 14
#define BN_EBUSY 16
#define BN_EEXIST 17
#define BN_ENOTDIR 20
#define BN_EISDIR 21
#define BN_EINVAL 22
#define BN_EMFILE 24
#define BN_ENOTTY 25
#define BN_ENOSPC 28
#define BN_ESPIPE 29
#define BN_EROFS 30
#define BN_ERANGE 34
#define BN_EDEADLK 35
#define BN_ENAMETOOLONG 36
#define BN_ENOSYS 38
#define BN_ENOTEMPTY 39
#define BN_ENOTSOCK 88
#define BN_EOPNOTSUPP 95
#define BN_EAFNOSUPPORT 97
#define BN_ETIMEDOUT 110
/* stock stpgps WMT_STATUS results while the chip resets */
#define BN_WMT_RESETTING 888
#define BN_WMT_RESET_DONE 889

/* bionic open flags (arm64) */
#define BN_O_ACCMODE 3
#define BN_O_RDONLY 0
#define BN_O_WRONLY 1
#define BN_O_RDWR 2
#define BN_O_CREAT 0100
#define BN_O_EXCL 0200
#define BN_O_NOCTTY 0400
#define BN_O_TRUNC 01000
#define BN_O_APPEND 02000
#define BN_O_NONBLOCK 04000
#define BN_O_DIRECTORY 040000
#define BN_O_TMPFILE 020000000

#define BN_SIG_DFL 0
#define BN_SIG_IGN 1
#define BN_SIG_ERR ((uint64_t)-1)
#define BN_SA_SIGINFO 4
#define BN_SA_RESTART 0x10000000
#define BN_SIGKILL 9
#define BN_SIGSTOP 19
#define BN_NSIG 64
#define BN_SIGRTMIN 35 /* value returned by __libc_current_sigrtmin */

#define BN_CLOCK_REALTIME 0
#define BN_CLOCK_MONOTONIC 1
#define BN_CLOCK_MONOTONIC_RAW 4
#define BN_CLOCK_REALTIME_COARSE 5
#define BN_CLOCK_MONOTONIC_COARSE 6
#define BN_CLOCK_BOOTTIME 7
#define BN_SIGEV_SIGNAL 0
#define BN_SIGEV_NONE 1
#define BN_SIGEV_THREAD 2
#define BN_TIMER_ABSTIME 1

/* Guest-visible structure sizes and offsets (LP64 bionic). */
#define BN_MUTEX_SIZE 40
#define BN_COND_SIZE 48
#define BN_TM_SIZE 56      /* 9 ints, long tm_gmtoff at 40, char *tm_zone at 48 */
#define BN_STAT_SIZE 128   /* asm-generic struct stat */
#define BN_DIRENT_SIZE 280 /* d_ino, d_off, d_reclen at 16, d_type at 18, d_name at 19 */
#define BN_SIGACTION_SIZE 32 /* sa_flags, handler at 8, sa_mask at 16, sa_restorer at 24 */
#define BN_SIGEVENT_SIZE 64 /* value, signo at 8, notify at 12, function at 16, attributes at 24 */
#define BN_SIGINFO_SIZE 128

#define MNL_MAX_THREADS 40
#define MNL_MAX_TIMERS 16
#define MNL_MAX_FDS 32
#define MNL_FD_BASE 16         /* first guest file descriptor number */
#define MNL_STACK_SIZE (1u << 20) /* bionic default thread stack */
#define MNL_WAIT_SLICE_MS 100u /* longest uninterruptible slice of a blocking call */
#define MNL_DSP_READ_MAX 2048u /* stock GPS_read copies at most this much */
#define MNL_PATH_MAX 512

typedef struct MNL_THREAD MNL_THREAD;
typedef struct MNL_TIMER MNL_TIMER;

enum {
    MNL_THREAD_FREE = 0,
    MNL_THREAD_STARTING,
    MNL_THREAD_RUNNING,
    MNL_THREAD_FINISHED,
};

enum {
    MNL_KIND_GUEST = 1, /* created by libmnl through pthread_create */
    MNL_KIND_TIMER,     /* SIGEV_THREAD helper of one timer */
    MNL_KIND_CONTROL,   /* the mnld-equivalent driver thread */
    MNL_KIND_ADOPTED,   /* a host thread entered for a direct call (tests) */
};

/* Reasons passed in MNL_EVENT_ASSERT.Detail (MnlHost.h). */
#define MNL_REASON_ABORT MNL_ASSERT_ABORT
#define MNL_REASON_EXIT MNL_ASSERT_EXIT
#define MNL_REASON_STACK_GUARD MNL_ASSERT_STACK_GUARD
#define MNL_REASON_FORTIFY MNL_ASSERT_FORTIFY
#define MNL_REASON_HEAP MNL_ASSERT_HEAP

struct MNL_THREAD {
    uint64_t Tls[MNL_TLS_SLOTS]; /* first: TPIDR_EL0 while guest code runs */
    struct MNL_HOST *Host;
    uint32_t Index;
    uint32_t Kind;
    uint64_t Handle;               /* guest pthread_t */
    volatile uint32_t State;       /* MNL_THREAD_* */
    volatile uint32_t Finished;    /* word joiners wait on */
    volatile uint32_t Wake;        /* bumped to end a blocking wait early */
    volatile uint64_t Pending;     /* signal bit (signo - 1) */
    volatile uint32_t *volatile WaitWord; /* condition sequence being waited on */
    uint64_t Blocked;              /* sigprocmask */
    uint32_t Detached;
    uint32_t Joined;               /* 1 claimed by a joiner, 2 joined */
    const void *Entry;
    uint64_t Argument;
    uint64_t Retval;
    MNL_OS_THREAD *Os;
    MNL_JMP_BUF Exit;
    uint32_t ExitArmed;
    int32_t Errno;
    char *StrtokSave;
    uint8_t TmBuffer[BN_TM_SIZE];
    char Text[80];                 /* ctime, inet_ntoa, strerror results */
    MNL_TIMER *Timer;              /* MNL_KIND_TIMER */
};

typedef struct {
    uint64_t Handler;
    uint32_t Flags;
    uint64_t Mask;
} MNL_SIGNAL_ACTION;

struct MNL_TIMER {
    uint32_t InUse;
    uint32_t Index;
    uint32_t Generation;
    uint32_t Deleted;
    uint64_t Function;
    uint64_t Value;
    int32_t Clock;
    volatile uint32_t Word;   /* bumped on every settime and on delete */
    uint32_t Armed;
    uint64_t DeadlineNs;      /* monotonic */
    uint64_t IntervalNs;
    MNL_THREAD *Thread;
};

enum { MNL_FD_FREE = 0, MNL_FD_DSP, MNL_FD_FILE };

typedef struct {
    uint32_t Kind;
    uint32_t Function;        /* MNL_FD_DSP: MTK_RADIO_FUNCTION_* */
    uint32_t Dsp;             /* 0 L1, 1 L5 */
    int32_t Flags;            /* bionic open flags */
    MNL_OS_FILE *File;
} MNL_FD;

typedef struct MNL_FILE MNL_FILE;
typedef struct MNL_DIR MNL_DIR;

/* Allocation header; keeps 16-byte alignment of the payload. */
typedef struct MNL_BLOCK {
    struct MNL_BLOCK *Prev, *Next;
    uint64_t Size;
    uint64_t Magic;
} MNL_BLOCK;

struct MNL_HOST {
    uint64_t Magic;
    MNL_HOST_CONFIG Config;
    char *DataDirectory;
    char *ConfigDirectory;
    MNL_HOST_LOWER Lower;
    MNL_HOST_OUTPUT Output;
    MNL_IMAGE Image;
    uint64_t Canary;

    MNL_OS_LOCK Lock;              /* threads, timers, fds, files, signals */
    MNL_THREAD Threads[MNL_MAX_THREADS];
    uint32_t Generation;
    MNL_SIGNAL_ACTION Signals[BN_NSIG + 1];
    MNL_TIMER Timers[MNL_MAX_TIMERS];
    MNL_FD Fds[MNL_MAX_FDS];
    MNL_FILE *Files;
    MNL_DIR *Dirs;

    MNL_OS_LOCK HeapLock;
    MNL_BLOCK Heap;                /* list head */
    uint64_t HeapBytes;

    MNL_OS_LOCK RandLock;
    uint32_t RandState[31];
    uint32_t RandFront, RandRear;

    volatile uint32_t Terminating; /* every guest thread leaves at its next shim */
    volatile uint32_t Faulted;     /* libmnl aborted; only stop and destroy are possible */
    volatile uint32_t ResetState;  /* 0, BN_WMT_RESETTING or BN_WMT_RESET_DONE */
    volatile uint32_t ThreadsAlive;

    /* diagnostics */
    volatile uint32_t Stage;
    volatile int32_t LastError;
    uint32_t BootAttempts;
    volatile uint64_t BytesWritten[2];
    volatile uint64_t BytesRead[2];
    volatile uint64_t NmeaSentences;
    char LastAbort[64];

    uint32_t MaxWrite;             /* from MNL_HOST_LOWER.Query */
    uint8_t RadioInfo[72];         /* MTK_RADIO_INFO */

    struct MNL_DRIVER *Driver;     /* MnlHost.c */
};

#define MNL_LEFT_RETURNED 0
#define MNL_LEFT_EXIT 1
#define MNL_LEFT_ABORT 2
#define MNL_LEFT_TERMINATED 3

/* MnlShimThread.c */
MNL_THREAD *MnlCurrentThread(void);
MNL_THREAD *MnlThreadAllocate(MNL_HOST *Host, uint32_t Kind);
int MnlThreadLaunch(MNL_THREAD *Thread);
/* Prepares the calling host thread to run guest code (tests, simple calls). */
MNL_THREAD *MnlThreadAdopt(MNL_HOST *Host);
void MnlThreadUnadopt(MNL_THREAD *Thread);
uint64_t MnlCallGuest(MNL_THREAD *Thread, const void *Function, uint64_t A0, uint64_t A1, uint64_t A2,
                      uint64_t A3, uint64_t A4, uint64_t A5);
/* Waits like MnlOsWaitWord but returns 1 as soon as a signal is pending or
 * the host terminates, and keeps the wait no longer than one slice. */
int MnlWaitInterruptible(MNL_THREAD *Thread, volatile uint32_t *Word, uint32_t Expected, uint32_t TimeoutMs);
/* A signal is pending and not blocked, or the host terminates. */
int MnlSignalReady(MNL_THREAD *Thread);
/* Runs pending signal handlers; returns 1 when every handler asked for a
 * restart (SA_RESTART), 0 when the interrupted call should fail with EINTR.
 * Does not return when a handler leaves the thread. */
int MnlDeliverSignals(MNL_THREAD *Thread);
/* Leaves the thread when the host terminates. */
void MnlCheckTerminate(MNL_THREAD *Thread);
__attribute__((noreturn)) void MnlEngineAbort(MNL_THREAD *Thread, uint32_t Reason, const char *Text);
void MnlTimersShutdown(MNL_HOST *Host);
int MnlThreadsWait(MNL_HOST *Host, uint64_t DeadlineNs);
void MnlThreadsRelease(MNL_HOST *Host);
/* Calls guest code with an exit context: returns 0 when it returned (value
 * in *Result), 1 after pthread_exit, 2 after abort, 3 after termination. */
int MnlInvokeGuest(MNL_THREAD *Thread, const void *Function, uint64_t *Result, uint64_t A0, uint64_t A1,
                   uint64_t A2, uint64_t A3);

/* MnlShimIo.c */
int MnlFdCreateDsp(MNL_HOST *Host, uint32_t Function, uint32_t Dsp);
void MnlFdClose(MNL_HOST *Host, int Fd);
void MnlIoRelease(MNL_HOST *Host);
int MnlMapPath(MNL_HOST *Host, const char *GuestPath, char *Out, size_t OutSize, int *ReadOnly);

/* MnlShimLibc.c */
void MnlHeapRelease(MNL_HOST *Host);
void MnlRandSeed(MNL_HOST *Host, uint32_t Seed);
size_t MnlStrLen(const char *S);
void MnlCopy(void *Dst, const void *Src, size_t Size);
void MnlFill(void *Dst, int Value, size_t Size);
int MnlStrCmp(const char *A, const char *B);
size_t MnlStrCopy(char *Dst, size_t Size, const char *Src); /* bounded, always terminated */

/* MnlHost.c */
void MnlEmitLog(MNL_HOST *Host, const char *Text, size_t Length);
void MnlEmitEvent(MNL_HOST *Host, uint32_t Code, uint32_t Detail);
void MnlNoteReset(MNL_HOST *Host, uint32_t State);
/* Lower calls made by shims (count bytes, map errors). */
long MnlLowerWrite(MNL_HOST *Host, uint32_t Dsp, uint32_t Function, const void *Data, uint32_t Length);
long MnlLowerRead(MNL_HOST *Host, uint32_t Dsp, uint32_t Function, void *Data, uint32_t Length, uint32_t TimeoutMs);

#endif
