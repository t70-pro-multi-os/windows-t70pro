/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_SPM_HOST_H
#define MTK_SPM_HOST_H
#include "Spm.h"
/* WDM host of the SoC power provider on the ACPI\HANA679A root owner. It
   registers and publishes the CONN, MFG, CAM, VCODEC and MD1 power device
   interfaces on its PDO and answers their IRP_MN_QUERY_INTERFACE requests.
   Interface references pin the device object; a poisoned provider retains its
   storage without hanging REMOVE_DEVICE. */
DRIVER_INITIALIZE MtkSpmHostDriverEntry;
DRIVER_ADD_DEVICE MtkSpmHostAddDevice;
DRIVER_DISPATCH MtkSpmHostDispatch;
#endif
