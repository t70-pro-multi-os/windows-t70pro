// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_USB_ISO_SOF_H
#define MTK_USB_ISO_SOF_H

#include <ntddk.h>

#define USB_ISO_SOF_FRAME_MASK 0x7ffU
#define USB_ISO_SOF_PERIOD_US 125U
#define USB_ISO_SOF_PER_FRAME 8U
// Allow observation jitter, while rejecting a pair of coalesced SOFs.
// These limits apply to the host timestamps, not the USB wire tolerance.
#define USB_ISO_SOF_JITTER_US 25U
#define USB_ISO_SOF_FRESH_US (USB_ISO_SOF_PERIOD_US - USB_ISO_SOF_JITTER_US)

typedef struct {
    ULONGLONG LastUs;
    ULONGLONG BoundaryUs;
    USHORT RawFrame;
    UCHAR Observed;          // Zero until a boundary, otherwise 1 through 8.
    BOOLEAN Seen;
    BOOLEAN Locked;
} USB_ISO_SOF_CLOCK;

// Serialize Observe, Phase, and Reset with the same caller lock. Reset on
// SOF disable, bus epoch loss, or a known interrupt/observation overrun.
static inline void UsbIsoSofReset(USB_ISO_SOF_CLOCK *Clock)
{
    const USB_ISO_SOF_CLOCK Zero = {0};
    *Clock = Zero;
}

static inline BOOLEAN UsbIsoSofWithin(ULONGLONG Elapsed, ULONG Expected)
{
    return Elapsed >= Expected - USB_ISO_SOF_JITTER_US &&
           Elapsed <= Expected + USB_ISO_SOF_JITTER_US;
}

// Call once per acknowledged high-speed SOF with its raw frame and timestamp.
// A raw-frame step anchors phase zero. Lock requires eight SOFs in that frame
// and a credible closing boundary. A normal 2047-to-0 step obeys the same rules.
static inline void UsbIsoSofObserve(USB_ISO_SOF_CLOCK *Clock, USHORT Raw11, ULONGLONG NowUs)
{
    if (Raw11 > USB_ISO_SOF_FRAME_MASK || (Clock->Seen && NowUs <= Clock->LastUs)) {
        UsbIsoSofReset(Clock);
        return;
    }

    const USHORT NextFrame = (USHORT)((Clock->RawFrame + 1U) & USB_ISO_SOF_FRAME_MASK);
    if (!Clock->Seen || !UsbIsoSofWithin(NowUs - Clock->LastUs, USB_ISO_SOF_PERIOD_US) ||
        (Raw11 != Clock->RawFrame && Raw11 != NextFrame)) {
        Clock->Observed = 0;
        Clock->Locked = FALSE;
    } else if (Raw11 != Clock->RawFrame) {
        Clock->Locked = Clock->Observed == USB_ISO_SOF_PER_FRAME &&
            UsbIsoSofWithin(NowUs - Clock->BoundaryUs, USB_ISO_SOF_PER_FRAME * USB_ISO_SOF_PERIOD_US);
        Clock->BoundaryUs = NowUs;
        Clock->Observed = 1;
    } else if (Clock->Observed) {
        if (Clock->Observed < USB_ISO_SOF_PER_FRAME &&
            UsbIsoSofWithin(NowUs - Clock->BoundaryUs, Clock->Observed * USB_ISO_SOF_PERIOD_US)) {
            ++Clock->Observed;
        } else {
            Clock->Observed = 0;
            Clock->Locked = FALSE;
        }
    }

    Clock->Seen = TRUE;
    Clock->RawFrame = Raw11;
    Clock->LastUs = NowUs;
}

// Return the last observed phase only while fresh. Never derive a later phase
// from elapsed time. On failure leave the caller's phase unchanged.
static inline BOOLEAN UsbIsoSofPhase(const USB_ISO_SOF_CLOCK *Clock, USHORT Raw11,
                                     ULONGLONG NowUs, UCHAR *Phase)
{
    if (!Phase || !Clock->Locked || Raw11 != Clock->RawFrame ||
        NowUs < Clock->LastUs || NowUs - Clock->LastUs >= USB_ISO_SOF_FRESH_US)
        return FALSE;

    *Phase = (UCHAR)(Clock->Observed - 1U);
    return TRUE;
}

#endif
