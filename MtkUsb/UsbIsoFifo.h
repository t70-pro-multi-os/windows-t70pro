// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_USB_ISO_FIFO_H
#define MTK_USB_ISO_FIFO_H

#include <ntddk.h>
#include <Library/MusbHostCore.h>

typedef struct {
  ULONG Mask;
  USHORT FifoBytes;
  UCHAR Slot;
  BOOLEAN Input;
  BOOLEAN Dirty;
} USB_ISO_FIFO_LEASE;

BOOLEAN UsbIsoFifoPlan(ULONG FreeEndpointMask,USHORT IntervalBytes,BOOLEAN Input,
                      USB_ISO_FIFO_LEASE *Lease);
MUSB_STATUS UsbIsoFifoApply(const MUSB_HOST_IO *Io,USB_ISO_FIFO_LEASE *Lease);
MUSB_STATUS UsbIsoFifoRestore(const MUSB_HOST_IO *Io,USB_ISO_FIFO_LEASE *Lease);

#endif
