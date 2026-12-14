// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MNL_ASM_H
#define MNL_ASM_H
/*
 * Machine-level glue between AAPCS64 guest code (libmnl) and the host.
 *
 * libmnl reads its stack-protector value from [TPIDR_EL0 + 0x28] (bionic
 * TLS slot 5) in most functions. The host owns TPIDR_EL0 otherwise (glibc
 * TLS on Linux; reserved by Windows), so the register points at the
 * engine thread's MNL_TLS block only while guest code runs:
 *   - MnlGuestCall* save the host value in the block, switch to the block,
 *     call the guest function and restore the host value;
 *   - every gated import stub switches back to the host value around the
 *     shim and returns to the guest with the block restored.
 */
#include <stdint.h>

#define MNL_TLS_SLOTS 16
#define MNL_TLS_SLOT_STACK_GUARD 5   /* bionic TLS_SLOT_STACK_GUARD */
#define MNL_TLS_SLOT_HOST 12         /* host TPIDR_EL0 while the guest runs */
#define MNL_TLS_SLOT_THREAD 13       /* owning MNL_THREAD */
#define MNL_TLS_HOST_OFFSET 0x60     /* MNL_TLS_SLOT_HOST * 8, used by the asm */

/* Register context for MnlSetJmp/MnlLongJmp: x19-x30, sp, d8-d15. Fits in
 * the 32-word bionic jmp_buf. */
typedef uint64_t MNL_JMP_BUF[22];

__attribute__((returns_twice)) int MnlSetJmp(MNL_JMP_BUF Buffer);
__attribute__((noreturn)) void MnlLongJmp(MNL_JMP_BUF Buffer, int Value);

/* Calls Fn(A0..A5) as guest code on the calling thread with TPIDR_EL0 at Tls. */
uint64_t MnlGuestCall(uint64_t *Tls, const void *Fn, uint64_t A0, uint64_t A1, uint64_t A2,
                      uint64_t A3, uint64_t A4, uint64_t A5);
/* Same, with four double arguments in d0-d3 ahead of the integer ones. */
uint64_t MnlGuestCallFp(uint64_t *Tls, const void *Fn, double D0, double D1, double D2, double D3,
                        uint64_t A0, uint64_t A1, uint64_t A2, uint64_t A3, uint64_t A4, uint64_t A5);

/* Gated stub i is at MnlStubAddress(i); it calls MnlShimTargets[i]. The
 * stubs cover the MNL_GATED imports and then the MNL_CALLBACK entries of
 * MnlShimList.h, which the host hands to libmnl as function pointers. */
const void *MnlStubAddress(uint32_t Index);
extern const void *const MnlShimTargets[];

/* Variadic entry points bound directly (AAPCS64 caller). */
void MnlPrintfThunk(void);
void MnlSscanfThunk(void);

uint64_t MnlReadTpidr(void);
void MnlWriteTpidr(uint64_t Value);

#endif
