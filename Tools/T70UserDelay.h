// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef T70_USER_DELAY_H
#define T70_USER_DELAY_H

/* UMDF: Sleep(1) lasts up to a clock tick, 15.6 ms by default. The
 * high-resolution waitable timer (Windows 10 1803) keeps it near 1 ms.
 * Tests that replace Sleep keep seeing the plain call. */
#if !defined(_WIN32) || defined(Sleep)
#define T70UserDelayMs(Milliseconds) Sleep(Milliseconds)
#else
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
static __inline VOID T70UserDelayMs(DWORD Milliseconds)
{
    LARGE_INTEGER Due;
    HANDLE Timer;
    BOOL Waited = FALSE;

    if (Milliseconds == 0) {
        Sleep(0);
        return;
    }
    Timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                   SYNCHRONIZE | TIMER_MODIFY_STATE);
    if (Timer != NULL) {
        Due.QuadPart = -(LONGLONG)Milliseconds * 10000;
        Waited = SetWaitableTimer(Timer, &Due, 0, NULL, NULL, FALSE) &&
                 WaitForSingleObject(Timer, INFINITE) == WAIT_OBJECT_0;
        CloseHandle(Timer);
    }
    if (!Waited) Sleep(Milliseconds);
}
#endif
#endif
