// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * Naked AArch64 routines. clang accepts __attribute__((naked)) with inline
 * assembly for both aarch64-linux (ELF) and aarch64-pc-windows-msvc (COFF),
 * so the same code runs in the Linux host tests and in the Windows DLL.
 * None of these routines touch x18 (the TEB on Windows).
 */
#include "MnlAsm.h"

#define MNL_STR2(x) #x
#define MNL_STR(x) MNL_STR2(x)

/* Gated stubs: stub i loads i into w17 and branches to the gate, which
 * fetches MnlShimTargets[i], switches TPIDR_EL0 to the host value saved in
 * the guest TLS block, calls the shim and switches back. No import takes
 * stack arguments, so the 32-byte gate frame does not hide any. */
#define MNL_GATED(n) "movz w17, #(mnl_stub_index)\n\tb 9f\n\t.set mnl_stub_index, mnl_stub_index + 1\n\t"
#define MNL_DIRECT(n, s)
#define MNL_CALLBACK(n) MNL_GATED(n)

__attribute__((naked)) static void MnlStubTable(void)
{
    __asm__ volatile(
        ".set mnl_stub_index, 0\n\t"
#include "MnlShimList.h"
        "9:\n\t"
        "adrp x16, MnlShimTargets\n\t"
        "add x16, x16, :lo12:MnlShimTargets\n\t"
        "ldr x17, [x16, w17, uxtw #3]\n\t"
        "stp x29, x30, [sp, #-32]!\n\t"
        "mov x29, sp\n\t"
        "mrs x16, tpidr_el0\n\t"
        "str x16, [sp, #16]\n\t"
        "ldr x16, [x16, #" MNL_STR(MNL_TLS_HOST_OFFSET) "]\n\t"
        "msr tpidr_el0, x16\n\t"
        "blr x17\n\t"
        "ldr x16, [sp, #16]\n\t"
        "msr tpidr_el0, x16\n\t"
        "ldp x29, x30, [sp], #32\n\t"
        "ret\n\t");
}
#undef MNL_GATED
#undef MNL_DIRECT
#undef MNL_CALLBACK

const void *MnlStubAddress(uint32_t Index)
{
    return (const uint8_t *)(uintptr_t)&MnlStubTable + 8u * Index;
}

#define MNL_GUEST_CALL_BODY                                         \
    __asm__ volatile("stp x29, x30, [sp, #-32]!\n\t"                \
                     "mov x29, sp\n\t"                              \
                     "stp x19, x20, [sp, #16]\n\t"                  \
                     "mov x19, x0\n\t"                              \
                     "mrs x20, tpidr_el0\n\t"                       \
                     "str x20, [x19, #" MNL_STR(MNL_TLS_HOST_OFFSET) "]\n\t" \
                     "mov x16, x1\n\t"                              \
                     "mov x0, x2\n\t"                               \
                     "mov x1, x3\n\t"                               \
                     "mov x2, x4\n\t"                               \
                     "mov x3, x5\n\t"                               \
                     "mov x4, x6\n\t"                               \
                     "mov x5, x7\n\t"                               \
                     "msr tpidr_el0, x19\n\t"                       \
                     "blr x16\n\t"                                  \
                     "msr tpidr_el0, x20\n\t"                       \
                     "ldp x19, x20, [sp, #16]\n\t"                  \
                     "ldp x29, x30, [sp], #32\n\t"                  \
                     "ret\n\t")

__attribute__((naked)) uint64_t MnlGuestCall(uint64_t *Tls, const void *Fn, uint64_t A0, uint64_t A1,
                                             uint64_t A2, uint64_t A3, uint64_t A4, uint64_t A5)
{
    MNL_GUEST_CALL_BODY;
}

/* d0-d3 pass through untouched; integer arguments shift as above. */
__attribute__((naked)) uint64_t MnlGuestCallFp(uint64_t *Tls, const void *Fn, double D0, double D1,
                                               double D2, double D3, uint64_t A0, uint64_t A1,
                                               uint64_t A2, uint64_t A3, uint64_t A4, uint64_t A5)
{
    MNL_GUEST_CALL_BODY;
}

/* AAPCS64 variadic capture. Frame (256 bytes):
 *   [0]   x29, x30
 *   [16]  x0..x7   general register save area (GrTop = sp + 80)
 *   [80]  q0..q7   FP/SIMD register save area (VrTop = sp + 208)
 *   [208] MNL_VA_LIST { Stack = caller sp, GrTop, VrTop, GrOffs, VrOffs }
 *   [240] guest TPIDR_EL0
 * GrOffs skips the named general arguments; no named FP arguments. */
#define MNL_VARARG_THUNK(GrOffs, VaReg, Target)                      \
    __asm__ volatile("sub sp, sp, #256\n\t"                          \
                     "stp x29, x30, [sp]\n\t"                        \
                     "mov x29, sp\n\t"                               \
                     "stp x0, x1, [sp, #16]\n\t"                     \
                     "stp x2, x3, [sp, #32]\n\t"                     \
                     "stp x4, x5, [sp, #48]\n\t"                     \
                     "stp x6, x7, [sp, #64]\n\t"                     \
                     "stp q0, q1, [sp, #80]\n\t"                     \
                     "stp q2, q3, [sp, #112]\n\t"                    \
                     "stp q4, q5, [sp, #144]\n\t"                    \
                     "stp q6, q7, [sp, #176]\n\t"                    \
                     "add x9, sp, #256\n\t"                          \
                     "str x9, [sp, #208]\n\t"                        \
                     "add x9, sp, #80\n\t"                           \
                     "str x9, [sp, #216]\n\t"                        \
                     "add x9, sp, #208\n\t"                          \
                     "str x9, [sp, #224]\n\t"                        \
                     "mov w9, #" #GrOffs "\n\t"                      \
                     "str w9, [sp, #232]\n\t"                        \
                     "mov w9, #-128\n\t"                             \
                     "str w9, [sp, #236]\n\t"                        \
                     "mrs x16, tpidr_el0\n\t"                        \
                     "str x16, [sp, #240]\n\t"                       \
                     "ldr x17, [x16, #" MNL_STR(MNL_TLS_HOST_OFFSET) "]\n\t" \
                     "msr tpidr_el0, x17\n\t"                        \
                     "add " #VaReg ", sp, #208\n\t"                  \
                     "bl " #Target "\n\t"                            \
                     "ldr x16, [sp, #240]\n\t"                       \
                     "msr tpidr_el0, x16\n\t"                        \
                     "ldp x29, x30, [sp]\n\t"                        \
                     "add sp, sp, #256\n\t"                          \
                     "ret\n\t")

/* int printf(const char *Format, ...) -> MnlShimPrintfV(Format, Va) */
__attribute__((naked)) void MnlPrintfThunk(void)
{
    MNL_VARARG_THUNK(-56, x1, MnlShimPrintfV);
}

/* int sscanf(const char *Input, const char *Format, ...) ->
 * MnlShimSscanfV(Input, Format, Va) */
__attribute__((naked)) void MnlSscanfThunk(void)
{
    MNL_VARARG_THUNK(-48, x2, MnlShimSscanfV);
}

__attribute__((naked)) int MnlSetJmp(MNL_JMP_BUF Buffer)
{
    __asm__ volatile("stp x19, x20, [x0, #0]\n\t"
                     "stp x21, x22, [x0, #16]\n\t"
                     "stp x23, x24, [x0, #32]\n\t"
                     "stp x25, x26, [x0, #48]\n\t"
                     "stp x27, x28, [x0, #64]\n\t"
                     "stp x29, x30, [x0, #80]\n\t"
                     "mov x16, sp\n\t"
                     "str x16, [x0, #96]\n\t"
                     "stp d8, d9, [x0, #104]\n\t"
                     "stp d10, d11, [x0, #120]\n\t"
                     "stp d12, d13, [x0, #136]\n\t"
                     "stp d14, d15, [x0, #152]\n\t"
                     "mov w0, #0\n\t"
                     "ret\n\t");
}

__attribute__((naked)) void MnlLongJmp(MNL_JMP_BUF Buffer, int Value)
{
    __asm__ volatile("ldp x19, x20, [x0, #0]\n\t"
                     "ldp x21, x22, [x0, #16]\n\t"
                     "ldp x23, x24, [x0, #32]\n\t"
                     "ldp x25, x26, [x0, #48]\n\t"
                     "ldp x27, x28, [x0, #64]\n\t"
                     "ldp x29, x30, [x0, #80]\n\t"
                     "ldr x16, [x0, #96]\n\t"
                     "mov sp, x16\n\t"
                     "ldp d8, d9, [x0, #104]\n\t"
                     "ldp d10, d11, [x0, #120]\n\t"
                     "ldp d12, d13, [x0, #136]\n\t"
                     "ldp d14, d15, [x0, #152]\n\t"
                     "cmp w1, #0\n\t"
                     "csinc w0, w1, wzr, ne\n\t"
                     "ret\n\t");
}

uint64_t MnlReadTpidr(void)
{
    uint64_t Value;
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(Value));
    return Value;
}

void MnlWriteTpidr(uint64_t Value)
{
    __asm__ volatile("msr tpidr_el0, %0" : : "r"(Value) : "memory");
}
