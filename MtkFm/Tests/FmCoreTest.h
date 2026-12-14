/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_FM_CORE_TEST_H
#define MTK_FM_CORE_TEST_H
/* Runs the protocol core tests; returns 0 or the failing line of FmCoreTest.c. */
unsigned FmCoreTestRun(void);
extern unsigned FmCoreTestAssertions;
#endif
