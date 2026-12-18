// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static unsigned irql, calls, evaluations;
static char line[256];
enum { PASSIVE_LEVEL = 0, DPFLTR_IHVDRIVER_ID = 77, DPFLTR_TRACE_LEVEL = 2 };
static unsigned KeGetCurrentIrql(void) { return irql; }
static void DbgPrintEx(unsigned component, unsigned level, const char *format, ...)
{
    assert(component == DPFLTR_IHVDRIVER_ID);
    assert(level == DPFLTR_TRACE_LEVEL);
    va_list args;
    va_start(args, format);
    vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    ++calls;
}
#define T70_TRACE_DRIVER "Test"
#define T70_TRACE_UNIT_TEST
#include "../Tools/T70DriverTrace.h"

static long failure(void)
{
    ++evaluations;
    return -1073741811L; // 0xc000000d
}
static long power_test(void)
{
    T70_TRACE_POWER(3);
    assert(strstr(line, "power-enter state=3 status=0x00000000"));
    return T70_TRACE_RESULT(failure());
}

int main(void)
{
    T70_TRACE_ENTRY();
    assert(calls == 1 && strstr(line, "[T70/Test] main:"));
    assert(power_test() == -1073741811L);
    assert(calls == 3 && evaluations == 1 && strstr(line, "exit state=0 status=0xc000000d"));
    T70_TRACE_STAGE(7, -1073741811L, 9);
    assert(calls == 4 && strstr(line, "stage=7 status=0xc000000d substep=9"));
    irql = 2;
    assert(T70_TRACE_RESULT(failure()) == -1073741811L);
    T70_TRACE_DONE();
    T70_TRACE_STAGE(++evaluations, 0, 0);
    assert(calls == 4 && evaluations == 2);
    irql = PASSIVE_LEVEL;
    T70_TRACE_DONE();
    assert(calls == 5 && strstr(line, " done "));
    puts("T70 driver trace: entry, power, result, modem stage, IRQL and single evaluation passed");
    return 0;
}
