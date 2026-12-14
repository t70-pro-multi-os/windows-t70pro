/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_SPM_RESULT_H
#define MTK_SPM_RESULT_H
/* Shared portable result vocabulary of the SoC power provider, the PMIC PRM
   client and the Mali GPU cores. Values are part of the cross-driver source
   contract: never renumber them. */
typedef enum {
    MaliOk=0, MaliInvalid, MaliUnsupported, MaliBusy, MaliTimeout,
    MaliFault, MaliOffline
} MALI_RESULT;
#endif
