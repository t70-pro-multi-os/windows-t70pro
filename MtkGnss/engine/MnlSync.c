// SPDX-License-Identifier: BSD-2-Clause-Patent
/* Locks and condition variables over MnlOsWaitWord/MnlOsWakeWord: the same
 * algorithm on Linux (futex) and Windows (WaitOnAddress). */
#include "MnlPlatform.h"
#include "../MnlHost.h"

void MnlOsLock(MNL_OS_LOCK *Lock)
{
    uint32_t C = 0;
    if (__atomic_compare_exchange_n(&Lock->Word, &C, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
    if (C != 2) C = __atomic_exchange_n(&Lock->Word, 2, __ATOMIC_ACQUIRE);
    while (C != 0) {
        MnlOsWaitWord(&Lock->Word, 2, MNL_OS_INFINITE);
        C = __atomic_exchange_n(&Lock->Word, 2, __ATOMIC_ACQUIRE);
    }
}

int MnlOsTryLock(MNL_OS_LOCK *Lock)
{
    uint32_t C = 0;
    return __atomic_compare_exchange_n(&Lock->Word, &C, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

void MnlOsUnlock(MNL_OS_LOCK *Lock)
{
    if (__atomic_exchange_n(&Lock->Word, 0, __ATOMIC_RELEASE) == 2) MnlOsWakeWord(&Lock->Word, 0);
}

int MnlOsCondWaitSeen(MNL_OS_COND *Cond, MNL_OS_LOCK *Lock, uint32_t Seen, uint32_t TimeoutMs)
{
    MnlOsUnlock(Lock);
    MnlOsWaitWord(&Cond->Sequence, Seen, TimeoutMs);
    /* contended mode: a waiter may still sleep on the lock */
    uint32_t C = __atomic_exchange_n(&Lock->Word, 2, __ATOMIC_ACQUIRE);
    while (C != 0) {
        MnlOsWaitWord(&Lock->Word, 2, MNL_OS_INFINITE);
        C = __atomic_exchange_n(&Lock->Word, 2, __ATOMIC_ACQUIRE);
    }
    return __atomic_load_n(&Cond->Sequence, __ATOMIC_ACQUIRE) != Seen ? 0 : MNL_E_TIMEOUT;
}

int MnlOsCondWait(MNL_OS_COND *Cond, MNL_OS_LOCK *Lock, uint32_t TimeoutMs)
{
    uint32_t Seen = __atomic_load_n(&Cond->Sequence, __ATOMIC_ACQUIRE);
    return MnlOsCondWaitSeen(Cond, Lock, Seen, TimeoutMs);
}

void MnlOsCondSignal(MNL_OS_COND *Cond)
{
    __atomic_fetch_add(&Cond->Sequence, 1, __ATOMIC_RELEASE);
    MnlOsWakeWord(&Cond->Sequence, 0);
}

void MnlOsCondBroadcast(MNL_OS_COND *Cond)
{
    __atomic_fetch_add(&Cond->Sequence, 1, __ATOMIC_RELEASE);
    MnlOsWakeWord(&Cond->Sequence, 1);
}
