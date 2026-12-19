/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <stddef.h>
/* No CRT: volatile loops keep these definitions from lowering into themselves. */
void *memset(void *P, int V, size_t N) {
    volatile unsigned char *D=P;
    while(N--) *D++=(unsigned char)V;
    return P;
}
void *memcpy(void *P, const void *Q, size_t N) {
    volatile unsigned char *D=P;
    const volatile unsigned char *S=Q;
    while(N--) *D++=*S++;
    return P;
}
int memcmp(const void *P, const void *Q, size_t N) {
    const volatile unsigned char *A=P,*B=Q;
    while(N--) {
        int Difference=(int)*A++-(int)*B++;
        if(Difference)return Difference;
    }
    return 0;
}
/* Runtime.c, Miniport.c and Host.c trace their lifecycle through
 * T70DriverTrace.h, which calls DbgPrintEx imported from ntoskrnl. These
 * images link no kernel library: the import slot points at a sink. */
static unsigned long TestDbgPrintEx(unsigned long Component, unsigned long Level, const char *Format, ...) {
    (void)Component; (void)Level; (void)Format;
    return 0;
}
unsigned long (*__imp_DbgPrintEx)(unsigned long, unsigned long, const char *, ...) = TestDbgPrintEx;
