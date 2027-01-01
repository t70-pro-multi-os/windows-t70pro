// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef T70_DELAY_H
#define T70_DELAY_H

/*
 * Short hardware waits at PASSIVE_LEVEL or APC_LEVEL.
 *
 * KeDelayExecutionThread and a wait timeout end on a clock tick, 15.6 ms by
 * default: a 100 us settling time or a 1 ms register poll then takes up to a
 * whole tick, every time. T70DelayThread takes the same arguments and waits on
 * a high-resolution timer (Windows 8.1, "High-Resolution Timers"). It never
 * returns before the interval has passed, so it also holds minimum times.
 * For waits of seconds use KeDelayExecutionThread: they gain nothing here.
 *
 * Tests that replace KeDelayExecutionThread, and host builds, keep seeing the
 * plain calls; T70_DELAY_TEST_PRECISE runs the code below on a test's own timer
 * (MtkSpm/PrmSessionTest.c). Include this after the WDK headers.
 */
#if !defined(T70_DELAY_TEST_PRECISE) && \
    (!defined(_WIN32) || defined(KeDelayExecutionThread) || defined(T70_DELAY_TEST_PLAIN))
#define T70DelayThread KeDelayExecutionThread
#define T70WaitEvent(Event, Interval) \
    ((VOID)KeWaitForSingleObject((Event), Executive, KernelMode, FALSE, (Interval)))
#else
#define T70_DELAY_STALL_100NS 500LL /* KeStallExecutionProcessor: at most 50 us */

static EXT_CALLBACK T70DelayExpired;
static VOID T70DelayExpired(PEX_TIMER Timer, PVOID Context)
{
    UNREFERENCED_PARAMETER(Timer);
    (VOID)KeSetEvent((PKEVENT)Context, IO_NO_INCREMENT, FALSE);
}

static __inline NTSTATUS T70DelayThread(KPROCESSOR_MODE Mode, BOOLEAN Alertable, PLARGE_INTEGER Interval)
{
    ULONGLONG Counter, End;
    LONGLONG Left = -Interval->QuadPart;
    PEX_TIMER Timer = NULL;
    KEVENT Done;

    /* Absolute times and alertable waits keep their documented meaning. */
    if (Left <= 0 || Alertable || Mode != KernelMode)
        return KeDelayExecutionThread(Mode, Alertable, Interval);
    End = KeQueryInterruptTimePrecise(&Counter) + (ULONGLONG)Left;
    while (Left > 0) {
        if (Left <= T70_DELAY_STALL_100NS) {
            KeStallExecutionProcessor((ULONG)((Left + 9) / 10));
        } else {
            if (Timer == NULL) {
                KeInitializeEvent(&Done, SynchronizationEvent, FALSE);
                Timer = ExAllocateTimer(T70DelayExpired, &Done, EX_TIMER_HIGH_RESOLUTION);
                if (Timer == NULL)
                    return KeDelayExecutionThread(Mode, Alertable, Interval);
            }
            (VOID)ExSetTimer(Timer, -Left, 0, NULL);
            (VOID)KeWaitForSingleObject(&Done, Executive, KernelMode, FALSE, NULL);
        }
        Left = (LONGLONG)(End - KeQueryInterruptTimePrecise(&Counter));
    }
    /* Waits for a callback that is still running: Done is on this stack. */
    if (Timer != NULL)
        (VOID)ExDeleteTimer(Timer, TRUE, TRUE, NULL);
    return STATUS_SUCCESS;
}

/* Waits for a synchronization event or a relative interval. The end of the
 * interval sets the event too: for callers that look again either way. */
static __inline VOID T70WaitEvent(PKEVENT Event, PLARGE_INTEGER Interval)
{
    PEX_TIMER Timer = ExAllocateTimer(T70DelayExpired, Event, EX_TIMER_HIGH_RESOLUTION);

    if (Timer != NULL) (VOID)ExSetTimer(Timer, Interval->QuadPart, 0, NULL);
    (VOID)KeWaitForSingleObject(Event, Executive, KernelMode, FALSE, Timer != NULL ? NULL : Interval);
    if (Timer != NULL) (VOID)ExDeleteTimer(Timer, TRUE, TRUE, NULL);
}
#endif
#endif
