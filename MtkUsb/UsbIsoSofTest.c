// SPDX-License-Identifier: BSD-2-Clause-Patent
// Standalone TestMain for the pinned WDK ARM64 harness.
#include <ntifs.h>
#include "UsbIsoSof.h"

#define CHECK(Condition) do { if (!(Condition)) return __LINE__; } while (0)

static BOOLEAN HasPhase(const USB_ISO_SOF_CLOCK *Clock, USHORT Raw, ULONGLONG Us,
                        UCHAR Expected)
{
    UCHAR Actual = 0xff;
    return UsbIsoSofPhase(Clock, Raw, Us, &Actual) && Actual == Expected;
}

static BOOLEAN NoPhase(const USB_ISO_SOF_CLOCK *Clock, USHORT Raw, ULONGLONG Us)
{
    UCHAR Actual = 0xff;
    return !UsbIsoSofPhase(Clock, Raw, Us, &Actual) && Actual == 0xff;
}

// Seed the last observation of First, observe all eight SOFs of the next
// frame, then close it. Return the frame whose phase zero is now locked.
static USHORT LockAt(USB_ISO_SOF_CLOCK *Clock, USHORT First, ULONGLONG Us)
{
    const USHORT Anchor = (USHORT)((First + 1U) & USB_ISO_SOF_FRAME_MASK);
    const USHORT Finish = (USHORT)((First + 2U) & USB_ISO_SOF_FRAME_MASK);
    UsbIsoSofReset(Clock);
    UsbIsoSofObserve(Clock, First, Us);
    for (ULONG Index = 1; Index <= 8; ++Index)
        UsbIsoSofObserve(Clock, Anchor, Us + Index * 125U);
    UsbIsoSofObserve(Clock, Finish, Us + 1125U);
    return Finish;
}

static int TestAcquireAndFreshness(void)
{
    USB_ISO_SOF_CLOCK Clock = {0};
    UsbIsoSofObserve(&Clock, 40, 0);
    UsbIsoSofObserve(&Clock, 41, 125);
    CHECK(NoPhase(&Clock, 41, 125));

    // Inclusive timing limits for individual edges, with no frame drift.
    UsbIsoSofObserve(&Clock, 41, 225);
    for (ULONG Index = 2; Index < 8; ++Index) {
        const ULONGLONG Us = 125U + Index * 125U;
        UsbIsoSofObserve(&Clock, 41, Us);
        CHECK(NoPhase(&Clock, 41, Us));
    }
    UsbIsoSofObserve(&Clock, 42, 1125);
    CHECK(HasPhase(&Clock, 42, 1125, 0));
    CHECK(HasPhase(&Clock, 42, 1224, 0));
    CHECK(NoPhase(&Clock, 42, 1225));
    CHECK(NoPhase(&Clock, 42, 1250)); // No interpolation to phase one.
    CHECK(NoPhase(&Clock, 41, 1125));
    CHECK(NoPhase(&Clock, 43, 1125));
    CHECK(NoPhase(&Clock, 42, 1124));
    CHECK(!UsbIsoSofPhase(&Clock, 42, 1125, NULL));

    for (UCHAR Phase = 1; Phase < 8; ++Phase) {
        const ULONGLONG Us = 1125U + Phase * 125U;
        UsbIsoSofObserve(&Clock, 42, Us);
        CHECK(HasPhase(&Clock, 42, Us, Phase));
    }
    UsbIsoSofObserve(&Clock, 43, 2125);
    CHECK(HasPhase(&Clock, 43, 2125, 0));
    UsbIsoSofReset(&Clock);
    CHECK(NoPhase(&Clock, 43, 2125));
    return 0;
}

static int TestMissingDuplicateAndDisordered(void)
{
    USB_ISO_SOF_CLOCK Clock;
    USHORT Raw = LockAt(&Clock, 40, 1000);
    CHECK(HasPhase(&Clock, Raw, 2125, 0));
    UsbIsoSofObserve(&Clock, Raw, 2375); // A 250-us coalesced pair.
    CHECK(NoPhase(&Clock, Raw, 2375));

    // The next good boundary anchors acquisition, not an immediately usable phase.
    UsbIsoSofObserve(&Clock, 43, 2500);
    CHECK(NoPhase(&Clock, 43, 2500));
    for (ULONG Index = 1; Index < 8; ++Index)
        UsbIsoSofObserve(&Clock, 43, 2500U + Index * 125U);
    UsbIsoSofObserve(&Clock, 44, 3500);
    CHECK(HasPhase(&Clock, 44, 3500, 0));
    UsbIsoSofObserve(&Clock, 44, 3500); // Duplicate timestamp.
    CHECK(NoPhase(&Clock, 44, 3500));

    Raw = LockAt(&Clock, 40, 1000);
    UsbIsoSofObserve(&Clock, Raw, 2126); // Duplicate observation one us later.
    CHECK(NoPhase(&Clock, Raw, 2126));
    Raw = LockAt(&Clock, 40, 1000);
    UsbIsoSofObserve(&Clock, Raw - 1U, 2250); // Reordered frame number.
    CHECK(NoPhase(&Clock, Raw - 1U, 2250));
    Raw = LockAt(&Clock, 40, 1000);
    UsbIsoSofObserve(&Clock, Raw + 2U, 2250); // Skipped frame number.
    CHECK(NoPhase(&Clock, Raw + 2U, 2250));
    Raw = LockAt(&Clock, 40, 1000);
    UsbIsoSofObserve(&Clock, Raw + 1U, 2250); // Transition before phase seven.
    CHECK(NoPhase(&Clock, Raw + 1U, 2250));

    Raw = LockAt(&Clock, 40, 1000);
    for (ULONG Index = 1; Index <= 8; ++Index)
        UsbIsoSofObserve(&Clock, Raw, 2125U + Index * 125U);
    CHECK(NoPhase(&Clock, Raw, 3125)); // Ninth SOF with the same frame number.
    return 0;
}

static int TestCadence(void)
{
    USB_ISO_SOF_CLOCK Clock = {0};
    for (USHORT Frame = 0; Frame < 20; ++Frame) {
        const ULONGLONG Us = Frame * 1000U;
        UsbIsoSofObserve(&Clock, Frame, Us);
        CHECK(NoPhase(&Clock, Frame, Us)); // Full-speed or 1-ms-only observation.
    }
    UsbIsoSofReset(&Clock);
    for (ULONG Index = 0; Index < 24; ++Index) {
        UsbIsoSofObserve(&Clock, 20, Index * 125U);
        CHECK(NoPhase(&Clock, 20, Index * 125U)); // No observed frame transition.
    }

    USHORT Raw = LockAt(&Clock, 40, 1000);
    UsbIsoSofObserve(&Clock, Raw, 2270);
    CHECK(HasPhase(&Clock, Raw, 2270, 1));
    UsbIsoSofObserve(&Clock, Raw, 2415); // Each edge is plausible, but drift is not.
    CHECK(NoPhase(&Clock, Raw, 2415));

    Raw = LockAt(&Clock, 40, 1000);
    for (ULONG Index = 1; Index < 8; ++Index)
        UsbIsoSofObserve(&Clock, Raw, 2125U + Index * 125U + 5U);
    CHECK(HasPhase(&Clock, Raw, 3005, 7));
    UsbIsoSofObserve(&Clock, Raw + 1U, 3151); // Credible last gap, out-of-range full frame.
    CHECK(NoPhase(&Clock, Raw + 1U, 3151));
    return 0;
}

static int TestWrapAndEpochLoss(void)
{
    USB_ISO_SOF_CLOCK Clock;
    USHORT Raw = LockAt(&Clock, 2045, 0);
    CHECK(Raw == 2047 && HasPhase(&Clock, Raw, 1125, 0));
    for (ULONG Index = 1; Index < 8; ++Index)
        UsbIsoSofObserve(&Clock, Raw, 1125U + Index * 125U);
    UsbIsoSofObserve(&Clock, 0, 2125);
    CHECK(HasPhase(&Clock, 0, 2125, 0));

    Raw = LockAt(&Clock, 2046, 0);
    CHECK(Raw == 0 && HasPhase(&Clock, 0, 1125, 0));
    Raw = LockAt(&Clock, 2045, 0);
    UsbIsoSofObserve(&Clock, 1, 1250);
    CHECK(NoPhase(&Clock, 1, 1250)); // Skipped wrap boundary.

    Raw = LockAt(&Clock, 40, 0);
    UsbIsoSofObserve(&Clock, 0x800, 1250);
    CHECK(NoPhase(&Clock, Raw, 1250));
    Raw = LockAt(&Clock, 40, 0);
    UsbIsoSofObserve(&Clock, Raw, 1000);
    CHECK(NoPhase(&Clock, Raw, 1250)); // Backward timestamp loses lock.

    const ULONGLONG Base = ~0ULL - 1500ULL;
    Raw = LockAt(&Clock, 40, Base);
    CHECK(HasPhase(&Clock, Raw, Base + 1125U, 0));
    CHECK(NoPhase(&Clock, Raw, ~0ULL));
    CHECK(NoPhase(&Clock, Raw, 5));
    UsbIsoSofObserve(&Clock, Raw, 5);
    CHECK(NoPhase(&Clock, Raw, 5)); // Time counter wrapped.
    Raw = LockAt(&Clock, 40, 1000);
    CHECK(HasPhase(&Clock, Raw, 2125, 0));
    return 0;
}

int TestMain(void)
{
    int Line = TestAcquireAndFreshness();
    if (Line) return Line;
    Line = TestMissingDuplicateAndDisordered();
    if (Line) return Line;
    Line = TestCadence();
    if (Line) return Line;
    return TestWrapAndEpochLoss();
}
