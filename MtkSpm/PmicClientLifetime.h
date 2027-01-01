/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_PMIC_CLIENT_LIFETIME_H
#define MTK_PMIC_CLIENT_LIFETIME_H
#include <ntddk.h>
#ifdef __cplusplus
extern "C" {
#endif
/* One pair per consumer device, at PASSIVE_LEVEL. A failed subscription
 * leaves discovery available through the ordinary PMIC call path. */
VOID MtkPmicClientAttach(PDRIVER_OBJECT Driver);
VOID MtkPmicClientDetach(VOID);
#ifdef __cplusplus
}
#endif
#endif
