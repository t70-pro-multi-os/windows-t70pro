/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once

#include <ntddk.h>
#include <wdf.h>
#include "RoleCore.h"

typedef struct {
  WDFDEVICE Device;
  PUCHAR Mac, Phy;
  ULONGLONG Pins[MtkUsbHubGpioCount];
  WDFIOTARGET PinTargets[MtkUsbHubGpioCount];
  MTK_USB_PHY_RESUME_SNAPSHOT Calibration;
  MTK_USB_PHY_HOST_TUNING HostTuning;
  MTK_USB_PHY_CORE PhyCore;
  ULONG ClockId;
} ROLE_BOARD;

NTSTATUS RoleBoardPrepare(ROLE_BOARD *Board, WDFCMRESLIST Raw, WDFCMRESLIST Translated);
void RoleBoardRelease(ROLE_BOARD *Board);
NTSTATUS RoleBoardPowerUp(ROLE_BOARD *Board);
NTSTATUS RoleBoardPowerDown(ROLE_BOARD *Board);
NTSTATUS RoleBoardReadPins(ROLE_BOARD *Board, MTK_MUSB_ROLE_EVIDENCE *Evidence);
NTSTATUS RoleBoardRoute(ROLE_BOARD *Board, MTK_MUSB_ROLE_ROUTE Route);
MTK_MUSB_PLATFORM_IO RoleBoardControllerIo(ROLE_BOARD *Board);
int RoleBoardDelay(void *Context, uint32_t Microseconds);
