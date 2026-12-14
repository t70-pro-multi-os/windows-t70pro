// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * bionic threads, mutexes, condition variables, signals, POSIX timers and
 * sleeps for libmnl, on top of MnlPlatform.h.
 *
 * Signals are never real host signals. pthread_kill marks the signal
 * pending on the target engine thread and wakes it; the target runs the
 * installed handler at its next interruptible point (condition waits,
 * sleeps, DSP reads, joins) and the interrupted call then fails with EINTR
 * or resumes when the handler was installed with SA_RESTART. That is what
 * libmnl relies on: SIGUSR1 ends the blocking call of a thread whose exit
 * flag is set, and SIGRTMIN runs a handler that calls pthread_exit.
 */
#include "MnlEngine.h"

#define THREAD_TAG 0x4d4e540000000000ull
#define TIMER_TAG 0x4d4e520000000000ull

MNL_THREAD *MnlCurrentThread(void)
{
    return MnlOsTlsGet();
}

static uint64_t Bit(int Signal)
{
    return 1ull << (Signal - 1);
}

static MNL_THREAD *FindThread(MNL_HOST *Host, uint64_t Handle)
{
    if ((Handle & 0xffffff0000000000ull) != THREAD_TAG) return NULL;
    uint32_t Index = (uint32_t)(Handle & 0xff);
    if (Index >= MNL_MAX_THREADS) return NULL;
    MNL_THREAD *T = &Host->Threads[Index];
    if (T->Handle != Handle || T->State == MNL_THREAD_FREE) return NULL;
    return T;
}

/* Frees finished threads nobody will join. Host->Lock held. */
static void ReapLocked(MNL_HOST *Host)
{
    for (int I = 0; I < MNL_MAX_THREADS; I++) {
        MNL_THREAD *T = &Host->Threads[I];
        if (T->State == MNL_THREAD_FINISHED && (T->Detached || T->Joined == 2) && T->Os &&
            MnlOsThreadWait(T->Os, 0) == MNL_OK) {
            MnlOsThreadClose(T->Os);
            T->Os = NULL;
            T->State = MNL_THREAD_FREE;
        }
    }
}

MNL_THREAD *MnlThreadAllocate(MNL_HOST *Host, uint32_t Kind)
{
    MNL_THREAD *Found = NULL;
    MnlOsLock(&Host->Lock);
    ReapLocked(Host);
    for (int I = 0; I < MNL_MAX_THREADS; I++) {
        MNL_THREAD *T = &Host->Threads[I];
        if (T->State == MNL_THREAD_FREE && !T->Os) {
            MnlFill(T, 0, sizeof(*T));
            T->Host = Host;
            T->Index = (uint32_t)I;
            T->Kind = Kind;
            Host->Generation = (Host->Generation + 1) & 0xffffff;
            T->Handle = THREAD_TAG | (uint64_t)Host->Generation << 8 | (uint64_t)I;
            T->Tls[MNL_TLS_SLOT_STACK_GUARD] = Host->Canary;
            T->Tls[MNL_TLS_SLOT_THREAD] = (uint64_t)(uintptr_t)T;
            T->State = MNL_THREAD_STARTING;
            Found = T;
            break;
        }
    }
    MnlOsUnlock(&Host->Lock);
    return Found;
}

static void TimerMain(MNL_THREAD *T);

static void ThreadMain(void *Argument)
{
    MNL_THREAD *T = Argument;
    MNL_HOST *Host = T->Host;
    MnlOsTlsSet(T);
    T->State = MNL_THREAD_RUNNING;
    if (T->Kind == MNL_KIND_GUEST) {
        uint64_t Result = 0;
        int Left = MnlInvokeGuest(T, T->Entry, &Result, T->Argument, 0, 0, 0);
        if (Left == MNL_LEFT_RETURNED) T->Retval = Result;
    } else if (T->Kind == MNL_KIND_TIMER) {
        TimerMain(T);
    } else {
        ((void (*)(MNL_THREAD *))(uintptr_t)T->Entry)(T);
    }
    MnlOsTlsSet(NULL);
    MnlOsLock(&Host->Lock);
    T->State = MNL_THREAD_FINISHED;
    __atomic_store_n(&T->Finished, 1, __ATOMIC_RELEASE);
    MnlOsUnlock(&Host->Lock);
    MnlOsWakeWord(&T->Finished, 1);
    /* last access to the host by this thread */
    __atomic_fetch_sub(&Host->ThreadsAlive, 1, __ATOMIC_ACQ_REL);
    MnlOsWakeWord(&Host->ThreadsAlive, 1);
}

int MnlThreadLaunch(MNL_THREAD *T)
{
    MNL_HOST *Host = T->Host;
    __atomic_fetch_add(&Host->ThreadsAlive, 1, __ATOMIC_ACQ_REL);
    if (MnlOsThreadStart(&T->Os, ThreadMain, T, MNL_STACK_SIZE) != MNL_OK) {
        __atomic_fetch_sub(&Host->ThreadsAlive, 1, __ATOMIC_ACQ_REL);
        MnlOsLock(&Host->Lock);
        T->Os = NULL;
        T->State = MNL_THREAD_FREE;
        MnlOsUnlock(&Host->Lock);
        return MNL_E_MEMORY;
    }
    return MNL_OK;
}

MNL_THREAD *MnlThreadAdopt(MNL_HOST *Host)
{
    MNL_THREAD *T = MnlThreadAllocate(Host, MNL_KIND_ADOPTED);
    if (!T) return NULL;
    T->State = MNL_THREAD_RUNNING;
    MnlOsTlsSet(T);
    return T;
}

void MnlThreadUnadopt(MNL_THREAD *T)
{
    MNL_HOST *Host = T->Host;
    MnlOsTlsSet(NULL);
    MnlOsLock(&Host->Lock);
    T->State = MNL_THREAD_FREE;
    MnlOsUnlock(&Host->Lock);
}

uint64_t MnlCallGuest(MNL_THREAD *T, const void *Function, uint64_t A0, uint64_t A1, uint64_t A2, uint64_t A3,
                      uint64_t A4, uint64_t A5)
{
    return MnlGuestCall(T->Tls, Function, A0, A1, A2, A3, A4, A5);
}

int MnlInvokeGuest(MNL_THREAD *T, const void *Function, uint64_t *Result, uint64_t A0, uint64_t A1, uint64_t A2,
                   uint64_t A3)
{
    MNL_JMP_BUF Saved;
    uint32_t SavedArmed = T->ExitArmed;
    MnlCopy(Saved, T->Exit, sizeof(Saved));
    volatile int Left = MnlSetJmp(T->Exit);
    if (Left == 0) {
        T->ExitArmed = 1;
        *Result = MnlGuestCall(T->Tls, Function, A0, A1, A2, A3, 0, 0);
    }
    MnlCopy(T->Exit, Saved, sizeof(Saved));
    T->ExitArmed = SavedArmed;
    return Left;
}

static void Leave(MNL_THREAD *T, int How)
{
    if (T && T->ExitArmed) MnlLongJmp(T->Exit, How);
    /* guest code only runs inside MnlInvokeGuest; nothing to unwind to */
    for (;;) MnlOsWaitWord(&T->Wake, T->Wake, MNL_OS_INFINITE);
}

void MnlEngineAbort(MNL_THREAD *T, uint32_t Reason, const char *Text)
{
    MNL_HOST *Host = T->Host;
    if (!__atomic_exchange_n(&Host->Faulted, 1, __ATOMIC_ACQ_REL)) {
        MnlStrCopy(Host->LastAbort, sizeof(Host->LastAbort), Text);
        Host->LastError = MNL_E_ENGINE;
    }
    MnlEmitLog(Host, Text, MnlStrLen(Text));
    MnlEmitEvent(Host, MNL_EVENT_ASSERT, Reason);
    Leave(T, MNL_LEFT_ABORT);
    for (;;) {
    }
}

void MnlCheckTerminate(MNL_THREAD *T)
{
    if (T && T->ExitArmed && __atomic_load_n(&T->Host->Terminating, __ATOMIC_ACQUIRE)) {
        T->Retval = 0;
        Leave(T, MNL_LEFT_TERMINATED);
    }
}

int MnlSignalReady(MNL_THREAD *T)
{
    return (__atomic_load_n(&T->Pending, __ATOMIC_SEQ_CST) & ~T->Blocked) != 0 ||
           __atomic_load_n(&T->Host->Terminating, __ATOMIC_ACQUIRE);
}

/* Wakes T out of any interruptible wait. */
static void Poke(MNL_THREAD *T)
{
    __atomic_fetch_add(&T->Wake, 1, __ATOMIC_SEQ_CST);
    MnlOsWakeWord(&T->Wake, 1);
    volatile uint32_t *W = __atomic_load_n(&T->WaitWord, __ATOMIC_SEQ_CST);
    if (W) {
        __atomic_fetch_add(W, 1, __ATOMIC_SEQ_CST);
        MnlOsWakeWord(W, 1);
    }
}

int MnlWaitInterruptible(MNL_THREAD *T, volatile uint32_t *Word, uint32_t Expected, uint32_t TimeoutMs)
{
    if (TimeoutMs > MNL_WAIT_SLICE_MS) TimeoutMs = MNL_WAIT_SLICE_MS;
    if (!T) return MnlOsWaitWord(Word, Expected, TimeoutMs);
    if (MnlSignalReady(T)) return 1;
    MnlOsWaitWord(Word, Expected, TimeoutMs);
    return MnlSignalReady(T) ? 1 : 0;
}

/* Sleeps on the thread's own wake word; 1 when a signal or termination
 * cut it short. */
static int Nap(MNL_THREAD *T, uint32_t TimeoutMs)
{
    uint32_t W = __atomic_load_n(&T->Wake, __ATOMIC_SEQ_CST);
    return MnlWaitInterruptible(T, &T->Wake, W, TimeoutMs);
}

int MnlDeliverSignals(MNL_THREAD *T)
{
    MNL_HOST *Host = T->Host;
    int Restart = 1;
    MnlCheckTerminate(T);
    for (;;) {
        uint64_t P = __atomic_load_n(&T->Pending, __ATOMIC_SEQ_CST) & ~T->Blocked;
        if (!P) break;
        int Signal = __builtin_ctzll(P) + 1;
        __atomic_fetch_and(&T->Pending, ~Bit(Signal), __ATOMIC_SEQ_CST);
        MnlOsLock(&Host->Lock);
        MNL_SIGNAL_ACTION A = Host->Signals[Signal];
        MnlOsUnlock(&Host->Lock);
        if (A.Handler == BN_SIG_IGN) continue;
        if (A.Handler == BN_SIG_DFL) {
            /* would end the process; here it only interrupts the call */
            Restart = 0;
            continue;
        }
        if (!(A.Flags & BN_SA_RESTART)) Restart = 0;
        uint8_t Info[BN_SIGINFO_SIZE];
        MnlFill(Info, 0, sizeof(Info));
        *(int32_t *)Info = Signal;
        *(int32_t *)(Info + 8) = -6; /* SI_TKILL */
        uint64_t OldBlocked = T->Blocked;
        T->Blocked |= A.Mask | Bit(Signal);
        MnlCallGuest(T, (const void *)(uintptr_t)A.Handler, (uint64_t)Signal, (uint64_t)(uintptr_t)Info, 0, 0, 0,
                     0);
        T->Blocked = OldBlocked;
    }
    return Restart;
}

/* ------------------------------------------------------------- pthread */

int MnlShim_pthread_create(uint64_t *Out, const uint8_t *Attr, const void *Start, uint64_t Argument)
{
    MNL_THREAD *Self = MnlCurrentThread();
    MnlCheckTerminate(Self);
    MNL_THREAD *T = MnlThreadAllocate(Self->Host, MNL_KIND_GUEST);
    if (!T) return BN_EAGAIN;
    T->Entry = Start;
    T->Argument = Argument;
    if (Attr && (*(const uint32_t *)Attr & 1)) T->Detached = 1; /* PTHREAD_ATTR_FLAG_DETACHED */
    /* bionic stores the handle before the new thread runs */
    *Out = T->Handle;
    return MnlThreadLaunch(T) == MNL_OK ? 0 : BN_EAGAIN;
}

int MnlShim_pthread_join(uint64_t Handle, uint64_t *Retval)
{
    MNL_THREAD *Self = MnlCurrentThread();
    MNL_HOST *Host = Self->Host;
    MnlOsLock(&Host->Lock);
    MNL_THREAD *T = FindThread(Host, Handle);
    int Error = !T ? BN_ESRCH : T == Self ? BN_EDEADLK : (T->Detached || T->Joined) ? BN_EINVAL : 0;
    if (!Error) T->Joined = 1; /* claimed by this joiner */
    MnlOsUnlock(&Host->Lock);
    if (Error) return Error;
    while (!__atomic_load_n(&T->Finished, __ATOMIC_ACQUIRE)) {
        if (MnlWaitInterruptible(Self, &T->Finished, 0, MNL_WAIT_SLICE_MS)) {
            MnlDeliverSignals(Self); /* join itself is not interruptible */
        }
    }
    if (Retval) *Retval = T->Retval;
    MnlOsLock(&Host->Lock);
    T->Joined = 2;
    ReapLocked(Host);
    MnlOsUnlock(&Host->Lock);
    return 0;
}

__attribute__((noreturn)) void MnlShim_pthread_exit(uint64_t Retval)
{
    MNL_THREAD *T = MnlCurrentThread();
    T->Retval = Retval;
    Leave(T, MNL_LEFT_EXIT);
    for (;;) {
    }
}

uint64_t MnlShim_pthread_self(void)
{
    MNL_THREAD *T = MnlCurrentThread();
    return T ? T->Handle : 0;
}

int MnlShim_pthread_equal(uint64_t A, uint64_t B)
{
    return A == B;
}

int MnlShim_pthread_kill(uint64_t Handle, int Signal)
{
    MNL_THREAD *Self = MnlCurrentThread();
    MNL_HOST *Host = Self->Host;
    if (Signal < 0 || Signal > BN_NSIG) return BN_EINVAL;
    MnlOsLock(&Host->Lock);
    MNL_THREAD *T = FindThread(Host, Handle);
    int Error = (!T || T->State == MNL_THREAD_FINISHED) ? BN_ESRCH : 0;
    if (!Error && Signal && Host->Signals[Signal].Handler != BN_SIG_IGN) {
        __atomic_fetch_or(&T->Pending, Bit(Signal), __ATOMIC_SEQ_CST);
        Poke(T);
    }
    MnlOsUnlock(&Host->Lock);
    return Error;
}

int MnlShim_pthread_getschedparam(uint64_t Handle, int32_t *Policy, int32_t *Param)
{
    MNL_THREAD *Self = MnlCurrentThread();
    if (!FindThread(Self->Host, Handle)) return BN_ESRCH;
    if (Policy) *Policy = 0; /* SCHED_OTHER */
    if (Param) *Param = 0;
    return 0;
}

int MnlShim_pthread_setschedparam(uint64_t Handle, int Policy, const int32_t *Param)
{
    MNL_THREAD *Self = MnlCurrentThread();
    (void)Param;
    if (!FindThread(Self->Host, Handle)) return BN_ESRCH;
    if (Policy < 0 || Policy > 2) return BN_EINVAL;
    return 0; /* the host keeps its own scheduling */
}

int MnlShim_sched_get_priority_max(int Policy)
{
    if (Policy == 1 || Policy == 2) return 99;
    if (Policy == 0 || Policy == 3 || Policy == 5) return 0;
    MnlCurrentThread()->Errno = BN_EINVAL;
    return -1;
}

int MnlShim_sched_get_priority_min(int Policy)
{
    if (Policy == 1 || Policy == 2) return 1;
    if (Policy == 0 || Policy == 3 || Policy == 5) return 0;
    MnlCurrentThread()->Errno = BN_EINVAL;
    return -1;
}

/* ------------------------------------------------------- mutex and cond */

int MnlShim_pthread_mutex_init(void *Mutex, const void *Attr)
{
    (void)Attr;
    MnlFill(Mutex, 0, BN_MUTEX_SIZE);
    return 0;
}

int MnlShim_pthread_mutex_destroy(void *Mutex)
{
    (void)Mutex;
    return 0;
}

static void LockGuest(MNL_THREAD *T, MNL_OS_LOCK *L)
{
    if (MnlOsTryLock(L)) return;
    uint32_t C = __atomic_exchange_n(&L->Word, 2, __ATOMIC_ACQUIRE);
    while (C != 0) {
        MnlOsWaitWord(&L->Word, 2, MNL_WAIT_SLICE_MS);
        MnlCheckTerminate(T);
        C = __atomic_exchange_n(&L->Word, 2, __ATOMIC_ACQUIRE);
    }
}

int MnlShim_pthread_mutex_lock(void *Mutex)
{
    LockGuest(MnlCurrentThread(), Mutex);
    return 0;
}

int MnlShim_pthread_mutex_unlock(void *Mutex)
{
    MnlOsUnlock(Mutex);
    return 0;
}

int MnlShim_pthread_cond_init(void *Cond, const void *Attr)
{
    (void)Attr;
    MnlFill(Cond, 0, BN_COND_SIZE);
    return 0;
}

int MnlShim_pthread_cond_destroy(void *Cond)
{
    (void)Cond;
    return 0;
}

int MnlShim_pthread_cond_signal(void *Cond)
{
    MnlOsCondSignal(Cond);
    return 0;
}

static int CondWait(MNL_OS_COND *Cond, MNL_OS_LOCK *Mutex, const int64_t *Abstime)
{
    MNL_THREAD *T = MnlCurrentThread();
    int64_t Deadline = 0;
    int Result = 0, Signalled = 0;
    if (Abstime) {
        if (Abstime[1] < 0 || Abstime[1] >= 1000000000) return BN_EINVAL;
        Deadline = Abstime[0] * 1000000000ll + Abstime[1];
    }
    uint32_t Seen = __atomic_load_n(&Cond->Sequence, __ATOMIC_SEQ_CST);
    __atomic_store_n(&T->WaitWord, &Cond->Sequence, __ATOMIC_SEQ_CST);
    MnlOsUnlock(Mutex);
    for (;;) {
        if (MnlSignalReady(T)) {
            Signalled = 1;
            break;
        }
        uint32_t Slice = MNL_WAIT_SLICE_MS;
        if (Abstime) {
            int64_t Now = MnlOsRealtimeNs();
            if (Now >= Deadline) {
                Result = BN_ETIMEDOUT;
                break;
            }
            int64_t Left = (Deadline - Now + 999999) / 1000000;
            if (Left < Slice) Slice = (uint32_t)Left;
        }
        MnlOsWaitWord(&Cond->Sequence, Seen, Slice);
        if (__atomic_load_n(&Cond->Sequence, __ATOMIC_SEQ_CST) != Seen) break;
    }
    __atomic_store_n(&T->WaitWord, NULL, __ATOMIC_SEQ_CST);
    if (Signalled) {
        /* handlers run with the mutex released, as they would inside the
         * futex wait; a wake caused by a signal is a spurious wakeup */
        MnlDeliverSignals(T);
    }
    LockGuest(T, Mutex);
    return Result;
}

int MnlShim_pthread_cond_wait(void *Cond, void *Mutex)
{
    return CondWait(Cond, Mutex, NULL);
}

int MnlShim_pthread_cond_timedwait(void *Cond, void *Mutex, const int64_t *Abstime)
{
    if (!Abstime) return BN_EINVAL;
    return CondWait(Cond, Mutex, Abstime);
}

/* --------------------------------------------------------------- signals */

static int SetErrno(int Error)
{
    MnlCurrentThread()->Errno = Error;
    return -1;
}

int MnlShim_sigemptyset(uint64_t *Set)
{
    if (!Set) return SetErrno(BN_EINVAL);
    *Set = 0;
    return 0;
}

int MnlShim_sigaddset(uint64_t *Set, int Signal)
{
    if (!Set || Signal < 1 || Signal > BN_NSIG) return SetErrno(BN_EINVAL);
    *Set |= Bit(Signal);
    return 0;
}

int MnlShim_sigprocmask(int How, const uint64_t *Set, uint64_t *Old)
{
    MNL_THREAD *T = MnlCurrentThread();
    if (Old) *Old = T->Blocked;
    if (!Set) return 0;
    uint64_t S = *Set & ~(Bit(BN_SIGKILL) | Bit(BN_SIGSTOP));
    if (How == 0) T->Blocked |= S;          /* SIG_BLOCK */
    else if (How == 1) T->Blocked &= ~S;    /* SIG_UNBLOCK */
    else if (How == 2) T->Blocked = S;      /* SIG_SETMASK */
    else return SetErrno(BN_EINVAL);
    return 0;
}

int MnlShim_sigaction(int Signal, const uint8_t *Act, uint8_t *Old)
{
    MNL_THREAD *T = MnlCurrentThread();
    MNL_HOST *Host = T->Host;
    if (Signal < 1 || Signal > BN_NSIG) return SetErrno(BN_EINVAL);
    if (Act && (Signal == BN_SIGKILL || Signal == BN_SIGSTOP)) return SetErrno(BN_EINVAL);
    MnlOsLock(&Host->Lock);
    MNL_SIGNAL_ACTION Previous = Host->Signals[Signal];
    if (Act) {
        Host->Signals[Signal].Flags = *(const uint32_t *)Act;
        Host->Signals[Signal].Handler = *(const uint64_t *)(Act + 8);
        Host->Signals[Signal].Mask = *(const uint64_t *)(Act + 16);
    }
    MnlOsUnlock(&Host->Lock);
    if (Old) {
        MnlFill(Old, 0, BN_SIGACTION_SIZE);
        *(uint32_t *)Old = Previous.Flags;
        *(uint64_t *)(Old + 8) = Previous.Handler;
        *(uint64_t *)(Old + 16) = Previous.Mask;
    }
    return 0;
}

uint64_t MnlShim_signal(int Signal, uint64_t Handler)
{
    uint8_t Act[BN_SIGACTION_SIZE], Old[BN_SIGACTION_SIZE];
    MnlFill(Act, 0, sizeof(Act));
    *(uint32_t *)Act = BN_SA_RESTART;
    *(uint64_t *)(Act + 8) = Handler;
    if (MnlShim_sigaction(Signal, Act, Old)) return BN_SIG_ERR;
    return *(uint64_t *)(Old + 8);
}

int MnlShim___libc_current_sigrtmin(void)
{
    return BN_SIGRTMIN;
}

/* ---------------------------------------------------------------- sleeps */

static int SleepNs(uint64_t Ns)
{
    MNL_THREAD *T = MnlCurrentThread();
    uint64_t Deadline = MnlOsMonotonicNs() + Ns;
    if (Ns == 0) {
        MnlOsYield();
        return 0;
    }
    for (;;) {
        uint64_t Now = MnlOsMonotonicNs();
        if (Now >= Deadline) return 0;
        uint64_t Left = (Deadline - Now + 999999) / 1000000;
        if (Nap(T, Left > MNL_WAIT_SLICE_MS ? MNL_WAIT_SLICE_MS : (uint32_t)Left)) {
            MnlDeliverSignals(T);
            return 1; /* nanosleep is never restarted */
        }
    }
}

int MnlShim_usleep(uint64_t Microseconds)
{
    if (SleepNs(Microseconds * 1000ull)) return SetErrno(BN_EINTR);
    return 0;
}

uint32_t MnlShim_sleep(uint32_t Seconds)
{
    uint64_t Start = MnlOsMonotonicNs();
    if (SleepNs((uint64_t)Seconds * 1000000000ull)) {
        uint64_t Spent = (MnlOsMonotonicNs() - Start) / 1000000000ull;
        return Spent >= Seconds ? 0 : Seconds - (uint32_t)Spent;
    }
    return 0;
}

/* ---------------------------------------------------------------- timers */

static MNL_TIMER *FindTimer(MNL_HOST *Host, uint64_t Id)
{
    if ((Id & 0xffffff0000000000ull) != TIMER_TAG) return NULL;
    uint32_t Index = (uint32_t)(Id & 0xff);
    if (Index >= MNL_MAX_TIMERS) return NULL;
    MNL_TIMER *Tm = &Host->Timers[Index];
    if (!Tm->InUse || Tm->Deleted || Tm->Generation != (uint32_t)((Id >> 8) & 0xffffff)) return NULL;
    return Tm;
}

static void TimerMain(MNL_THREAD *T)
{
    MNL_HOST *Host = T->Host;
    MNL_TIMER *Tm = T->Timer;
    for (;;) {
        MnlOsLock(&Host->Lock);
        if (Tm->Deleted || __atomic_load_n(&Host->Terminating, __ATOMIC_ACQUIRE)) {
            MnlOsUnlock(&Host->Lock);
            break;
        }
        uint32_t Word = Tm->Word;
        uint32_t Wait = MNL_WAIT_SLICE_MS;
        if (Tm->Armed) {
            uint64_t Now = MnlOsMonotonicNs();
            if (Now >= Tm->DeadlineNs) {
                if (Tm->IntervalNs) {
                    Tm->DeadlineNs += Tm->IntervalNs;
                    if (Tm->DeadlineNs <= Now) Tm->DeadlineNs = Now + Tm->IntervalNs;
                } else {
                    Tm->Armed = 0;
                }
                uint64_t Function = Tm->Function, Value = Tm->Value;
                MnlOsUnlock(&Host->Lock);
                uint64_t Ignored;
                MnlInvokeGuest(T, (const void *)(uintptr_t)Function, &Ignored, Value, 0, 0, 0);
                continue;
            }
            uint64_t Left = (Tm->DeadlineNs - Now + 999999) / 1000000;
            if (Left < Wait) Wait = (uint32_t)Left;
        }
        MnlOsUnlock(&Host->Lock);
        MnlOsWaitWord(&Tm->Word, Word, Wait);
    }
    MnlOsLock(&Host->Lock);
    Tm->InUse = 0;
    Tm->Thread = NULL;
    MnlOsUnlock(&Host->Lock);
}

int MnlShim_timer_create(int Clock, const uint8_t *Event, uint64_t *Id)
{
    MNL_THREAD *Self = MnlCurrentThread();
    MNL_HOST *Host = Self->Host;
    if (Clock != BN_CLOCK_REALTIME && Clock != BN_CLOCK_MONOTONIC && Clock != BN_CLOCK_BOOTTIME &&
        Clock != BN_CLOCK_MONOTONIC_RAW && Clock != BN_CLOCK_REALTIME_COARSE && Clock != BN_CLOCK_MONOTONIC_COARSE) {
        return SetErrno(BN_EINVAL);
    }
    /* only SIGEV_THREAD timers exist in libmnl */
    if (!Event || *(const int32_t *)(Event + 12) != BN_SIGEV_THREAD) return SetErrno(BN_EOPNOTSUPP);
    MNL_TIMER *Tm = NULL;
    MnlOsLock(&Host->Lock);
    for (int I = 0; I < MNL_MAX_TIMERS; I++) {
        if (!Host->Timers[I].InUse) {
            Tm = &Host->Timers[I];
            uint32_t Generation = (Tm->Generation + 1) & 0xffffff;
            MnlFill(Tm, 0, sizeof(*Tm));
            Tm->InUse = 1;
            Tm->Index = (uint32_t)I;
            Tm->Generation = Generation;
            break;
        }
    }
    MnlOsUnlock(&Host->Lock);
    if (!Tm) return SetErrno(BN_EAGAIN);
    Tm->Value = *(const uint64_t *)Event;
    Tm->Function = *(const uint64_t *)(Event + 16);
    Tm->Clock = Clock;
    MNL_THREAD *T = MnlThreadAllocate(Host, MNL_KIND_TIMER);
    if (!T) {
        Tm->InUse = 0;
        return SetErrno(BN_EAGAIN);
    }
    T->Timer = Tm;
    T->Detached = 1;
    Tm->Thread = T;
    if (MnlThreadLaunch(T) != MNL_OK) {
        Tm->InUse = 0;
        return SetErrno(BN_EAGAIN);
    }
    *Id = TIMER_TAG | (uint64_t)Tm->Generation << 8 | Tm->Index;
    return 0;
}

static uint64_t SpecNs(const int64_t *Spec)
{
    return (uint64_t)Spec[0] * 1000000000ull + (uint64_t)Spec[1];
}

int MnlShim_timer_settime(uint64_t Id, int Flags, const int64_t *New, int64_t *Old)
{
    MNL_HOST *Host = MnlCurrentThread()->Host;
    if (!New) return SetErrno(BN_EINVAL);
    for (int I = 0; I < 4; I += 2) {
        if (New[I] < 0 || New[I + 1] < 0 || New[I + 1] >= 1000000000) return SetErrno(BN_EINVAL);
    }
    MnlOsLock(&Host->Lock);
    MNL_TIMER *Tm = FindTimer(Host, Id);
    if (!Tm) {
        MnlOsUnlock(&Host->Lock);
        return SetErrno(BN_EINVAL);
    }
    uint64_t Now = MnlOsMonotonicNs();
    if (Old) {
        uint64_t Left = Tm->Armed && Tm->DeadlineNs > Now ? Tm->DeadlineNs - Now : 0;
        Old[0] = (int64_t)(Tm->IntervalNs / 1000000000ull);
        Old[1] = (int64_t)(Tm->IntervalNs % 1000000000ull);
        Old[2] = (int64_t)(Left / 1000000000ull);
        Old[3] = (int64_t)(Left % 1000000000ull);
    }
    uint64_t Value = SpecNs(New + 2);
    Tm->IntervalNs = SpecNs(New);
    if (!Value) {
        Tm->Armed = 0;
    } else {
        if (Flags & BN_TIMER_ABSTIME) {
            int64_t Base = (Tm->Clock == BN_CLOCK_REALTIME || Tm->Clock == BN_CLOCK_REALTIME_COARSE)
                               ? MnlOsRealtimeNs()
                               : (int64_t)Now;
            Tm->DeadlineNs = (int64_t)Value > Base ? Now + (Value - (uint64_t)Base) : Now;
        } else {
            Tm->DeadlineNs = Now + Value;
        }
        Tm->Armed = 1;
    }
    __atomic_fetch_add(&Tm->Word, 1, __ATOMIC_SEQ_CST);
    MnlOsUnlock(&Host->Lock);
    MnlOsWakeWord(&Tm->Word, 1);
    return 0;
}

int MnlShim_timer_delete(uint64_t Id)
{
    MNL_HOST *Host = MnlCurrentThread()->Host;
    MnlOsLock(&Host->Lock);
    MNL_TIMER *Tm = FindTimer(Host, Id);
    if (Tm) {
        Tm->Deleted = 1;
        Tm->Armed = 0;
        __atomic_fetch_add(&Tm->Word, 1, __ATOMIC_SEQ_CST);
    }
    MnlOsUnlock(&Host->Lock);
    if (!Tm) return SetErrno(BN_EINVAL);
    /* like bionic, a callback that is running is not waited for */
    MnlOsWakeWord(&Tm->Word, 1);
    return 0;
}

/* -------------------------------------------------------------- shutdown */

void MnlTimersShutdown(MNL_HOST *Host)
{
    MnlOsLock(&Host->Lock);
    for (int I = 0; I < MNL_MAX_TIMERS; I++) {
        MNL_TIMER *Tm = &Host->Timers[I];
        if (Tm->InUse) {
            Tm->Deleted = 1;
            __atomic_fetch_add(&Tm->Word, 1, __ATOMIC_SEQ_CST);
            MnlOsWakeWord(&Tm->Word, 1);
        }
    }
    for (int I = 0; I < MNL_MAX_THREADS; I++) {
        MNL_THREAD *T = &Host->Threads[I];
        if (T->State == MNL_THREAD_RUNNING || T->State == MNL_THREAD_STARTING) Poke(T);
    }
    MnlOsUnlock(&Host->Lock);
}

int MnlThreadsWait(MNL_HOST *Host, uint64_t DeadlineNs)
{
    for (;;) {
        uint32_t Alive = __atomic_load_n(&Host->ThreadsAlive, __ATOMIC_ACQUIRE);
        if (!Alive) break;
        uint64_t Now = MnlOsMonotonicNs();
        if (Now >= DeadlineNs) return MNL_E_TIMEOUT;
        uint64_t Left = (DeadlineNs - Now + 999999) / 1000000;
        MnlOsWaitWord(&Host->ThreadsAlive, Alive, Left > 50 ? 50 : (uint32_t)Left);
    }
    /* every thread has left its host code; wait for the OS threads to end */
    for (int I = 0; I < MNL_MAX_THREADS; I++) {
        MNL_THREAD *T = &Host->Threads[I];
        if (T->Os) {
            uint64_t Now = MnlOsMonotonicNs();
            uint32_t Left = Now >= DeadlineNs ? 0 : (uint32_t)((DeadlineNs - Now) / 1000000);
            if (MnlOsThreadWait(T->Os, Left) != MNL_OK) return MNL_E_TIMEOUT;
        }
    }
    return MNL_OK;
}

void MnlThreadsRelease(MNL_HOST *Host)
{
    for (int I = 0; I < MNL_MAX_THREADS; I++) {
        MNL_THREAD *T = &Host->Threads[I];
        if (T->Os) {
            MnlOsThreadClose(T->Os);
            T->Os = NULL;
        }
        T->State = MNL_THREAD_FREE;
    }
}
