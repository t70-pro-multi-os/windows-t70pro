// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <stddef.h>
#define WIN32_NO_STATUS
#include <windows.h>
#undef WIN32_NO_STATUS
#include <ntstatus.h>
#include <intrin.h>
#undef RtlMoveMemory
#undef RtlFillMemory
/* The existing SDK has no vcruntime import library. Use OS routines for the
 * compiler-generated copies/fills; keep the DLL independent of a private CRT. */
__declspec(dllimport) void __stdcall RtlMoveMemory(void *,const void *,size_t);
__declspec(dllimport) void __stdcall RtlFillMemory(void *,size_t,unsigned char);
void *memcpy(void *To,const void *From,size_t Bytes) {
  RtlMoveMemory(To,From,Bytes);
  return To;
}
void *memset(void *To,int Value,size_t Bytes) {
  RtlFillMemory(To,Bytes,(unsigned char)Value);
  return To;
}

/* CNTVCT_EL0 is the same counter used by sensorhub/timesync.c. ARM64
 * permits the read in user mode when enabled by the OS (CNTKCTL_EL1).
 * SEH handles platforms where EL0 access raises an instruction exception. */
NTSTATUS MtkSnsReadCounter(ULONGLONG *Counter)
{
    __try {
        __isb(_ARM64_BARRIER_SY);
        *Counter = (ULONGLONG)_ReadStatusReg(ARM64_CNTVCT);
    } __except (GetExceptionCode() == EXCEPTION_ILLEGAL_INSTRUCTION ||
                GetExceptionCode() == EXCEPTION_PRIV_INSTRUCTION
                    ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return STATUS_NOT_SUPPORTED;
    }
    return STATUS_SUCCESS;
}
