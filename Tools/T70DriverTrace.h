// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef T70_DRIVER_TRACE_H
#define T70_DRIVER_TRACE_H

// Lifecycle only. Never add this trace to interrupts, dump callbacks or I/O
// loops. The compiler emits no trace calls in portable host test binaries.
#if defined(_WIN32) && defined(_M_ARM64) && defined(T70_TRACE_UMDF)
static __inline char *T70UmdfAppend(char *out, const char *end, const char *text)
{
    while (*text && out < end)
        *out++ = *text++;
    return out;
}

static __inline char *T70UmdfHex(char *out, const char *end, unsigned long value)
{
    static const char digits[] = "0123456789abcdef";
    for (unsigned shift = 32; shift != 0 && out < end; shift -= 4)
        *out++ = digits[(value >> (shift - 4)) & 15UL];
    return out;
}

static __inline long T70UmdfTrace(const char *driver, const char *function,
                                 const char *event, long status)
{
#ifdef T70_TRACE_FAILURES_ONLY
    if (((unsigned long)status & 0x80000000UL) == 0)
        return status;
#endif
    char line[192], *out = line;
    const char *end = line + sizeof(line) - 2;
    out = T70UmdfAppend(out, end, "[T70/");
    out = T70UmdfAppend(out, end, driver);
    out = T70UmdfAppend(out, end, "] ");
    out = T70UmdfAppend(out, end, function);
    out = T70UmdfAppend(out, end, " ");
    out = T70UmdfAppend(out, end, event);
    out = T70UmdfAppend(out, end, " value=0x");
    out = T70UmdfHex(out, end, (unsigned long)status);
    *out++ = '\n';
    *out = '\0';
    OutputDebugStringA(line);
    return status;
}
#ifdef T70_TRACE_FAILURES_ONLY
#define T70_TRACE_ENTRY() ((void)0)
#define T70_TRACE_POWER(state) ((void)0)
#define T70_TRACE_DONE() ((void)0)
#else
#define T70_TRACE_ENTRY() ((void)T70UmdfTrace(T70_TRACE_DRIVER, __func__, "enter", 0))
#define T70_TRACE_POWER(state) ((void)T70UmdfTrace(T70_TRACE_DRIVER, __func__, "power-enter", (long)(state)))
#define T70_TRACE_DONE() ((void)T70UmdfTrace(T70_TRACE_DRIVER, __func__, "done", 0))
#endif
#define T70_TRACE_RESULT(status) T70UmdfTrace(T70_TRACE_DRIVER, __func__, "exit", (long)(status))
#elif (defined(_WIN32) && defined(_M_ARM64)) || defined(T70_TRACE_UNIT_TEST)
#ifndef T70_TRACE_UNIT_TEST
#include <wdm.h>
#endif

static __inline void T70TraceLifecycle(const char *driver, const char *function,
                                      unsigned long line, const char *event,
                                      unsigned long state, unsigned long status, unsigned level)
{
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, level,
               "[T70/%s] %s:%lu %s state=%lu status=0x%08lx\n",
               driver, function, line, event, state, status);
}

#ifdef T70_TRACE_FAILURES_ONLY
/* Use NTSTATUS severity for modules with persistent success diagnostics.
 * The bit test also works when long is 64 bits in the host harness. */
#define T70_TRACE_STATUS_ENABLED(status) (((status) & 0x80000000UL) != 0)
#define T70_TRACE_STATUS_LEVEL(status) \
    (((status) & 0x40000000UL) ? DPFLTR_ERROR_LEVEL : DPFLTR_WARNING_LEVEL)
#define T70_TRACE_ENTRY() ((void)0)
#define T70_TRACE_POWER(state) ((void)0)
#define T70_TRACE_DONE() ((void)0)
#else
#define T70_TRACE_STATUS_ENABLED(status) 1
#define T70_TRACE_STATUS_LEVEL(status) DPFLTR_TRACE_LEVEL
#define T70_TRACE_ENTRY() \
    T70TraceLifecycle(T70_TRACE_DRIVER, __func__, __LINE__, "enter", 0, 0, DPFLTR_TRACE_LEVEL)
#define T70_TRACE_POWER(state) \
    T70TraceLifecycle(T70_TRACE_DRIVER, __func__, __LINE__, "power-enter", (unsigned long)(state), 0, DPFLTR_TRACE_LEVEL)
#define T70_TRACE_DONE() \
    T70TraceLifecycle(T70_TRACE_DRIVER, __func__, __LINE__, "done", 0, 0, DPFLTR_TRACE_LEVEL)
#endif

static __inline long T70TraceResult(const char *driver, const char *function,
                                    unsigned long line, long status)
{
    const unsigned long code = (unsigned long)status & 0xffffffffUL;
    if (T70_TRACE_STATUS_ENABLED(code))
        T70TraceLifecycle(driver, function, line, "exit", 0, code, T70_TRACE_STATUS_LEVEL(code));
    return status;
}

#define T70_TRACE_RESULT(status) \
    T70TraceResult(T70_TRACE_DRIVER, __func__, __LINE__, (long)(status))
#define T70_TRACE_STAGE(stage, status, substep) \
    do { \
        if (KeGetCurrentIrql() == PASSIVE_LEVEL) { \
            const unsigned long T70TraceStageStatus = (unsigned long)(status) & 0xffffffffUL; \
            if (T70_TRACE_STATUS_ENABLED(T70TraceStageStatus)) \
                DbgPrintEx(DPFLTR_IHVDRIVER_ID, T70_TRACE_STATUS_LEVEL(T70TraceStageStatus), \
                           "[T70/%s] %s:%lu stage=%lu status=0x%08lx substep=%lu\n", \
                           T70_TRACE_DRIVER, __func__, (unsigned long)__LINE__, \
                           (unsigned long)(stage), T70TraceStageStatus, (unsigned long)(substep)); \
        } \
    } while (0)
#else
#define T70_TRACE_ENTRY() ((void)0)
#define T70_TRACE_POWER(state) ((void)0)
#define T70_TRACE_RESULT(status) (status)
#define T70_TRACE_DONE() ((void)0)
#define T70_TRACE_STAGE(stage, status, substep) ((void)0)
#endif
#endif
