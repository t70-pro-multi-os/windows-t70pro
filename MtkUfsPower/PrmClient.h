/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_UFS_POWER_PRM_CLIENT_H_
#define MTK_UFS_POWER_PRM_CLIENT_H_

#include <ntddk.h>
#include <Library/MtkUfsPower.h>

/* Serialize each UFS handler call against the shared PRM module. */
NTSTATUS MtkUfsPrmInvoke(MTK_UFS_POWER_REQUEST *Request);

/* Passive, best effort; only releases known retained ownership. */
VOID MtkUfsPrmCleanup(VOID);

#endif
