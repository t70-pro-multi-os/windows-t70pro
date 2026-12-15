/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "ButtonsCore.c"

static uint32_t mChecks;
static uint32_t mFailureLine;

#define CHECK(Expression) do { \
  ++mChecks; \
  if (!(Expression) && mFailureLine == 0) mFailureLine = (uint32_t)__LINE__; \
} while (0)

/*
 * Model of the inbox msgpiowin32 report builder for BTN0 as described in
 * ACPI (no GpioInt, no _DSM): each accepted write toggles the button when the
 * report is built. Power is press-only: every power write is one System
 * Power Down report and the state returns to 0 at once. A volume write
 * reports the toggled key only (consumer report 2, its bit set when down).
 */
typedef struct {
  uint8_t State[5];
  uint32_t PowerReports;
  uint32_t Downs[5];
  uint32_t Ups[5];
  uint32_t Writes;
  uint8_t Log[64];
} INBOX;

static void InboxWrite(INBOX *Inbox, uint8_t Button) {
  CHECK(Button < 5);
  if (Inbox->Writes < sizeof(Inbox->Log)) Inbox->Log[Inbox->Writes] = Button;
  ++Inbox->Writes;
  if (Button >= 5) return;
  if (Button == MtkButtonPower) {
    ++Inbox->PowerReports;
    Inbox->State[0] = 0;
    return;
  }
  Inbox->State[Button] ^= 1U;
  if (Inbox->State[Button]) ++Inbox->Downs[Button];
  else ++Inbox->Ups[Button];
}

static MTK_BUTTON_KPD_SAMPLE Kpd(uint8_t Pressed) {
  MTK_BUTTON_KPD_SAMPLE Sample;
  Sample.Mem[0] = 0xffffU;
  Sample.Mem[1] = 0xffffU;
  Sample.Mem[2] = 0xffffU;
  Sample.Mem[3] = 0xffffU;
  Sample.Mem[4] = 0x00ffU;
  if (Pressed & MTK_BUTTON_STATE_VOLUME_UP) Sample.Mem[0] &= (uint16_t)~0x0001U;
  if (Pressed & MTK_BUTTON_STATE_VOLUME_DOWN) Sample.Mem[0] &= (uint16_t)~0x0002U;
  return Sample;
}

static uint16_t Top(uint8_t PowerDown) {
  return PowerDown ? (uint16_t)0xfffdU : (uint16_t)0xffffU;
}

static void Volume(MTK_BUTTONS_CORE *Core, uint8_t Pressed, uint32_t Now) {
  MTK_BUTTON_KPD_SAMPLE Sample = Kpd(Pressed);
  CHECK(MtkButtonsCoreSampleVolume(Core, &Sample, Now) == MtkButtonsCoreSuccess);
}

static void Power(MTK_BUTTONS_CORE *Core, uint8_t Down, uint8_t Events,
                  uint8_t Trusted, uint32_t Now) {
  CHECK(MtkButtonsCoreSamplePower(Core, Top(Down), Events, Trusted, Now) ==
        MtkButtonsCoreSuccess);
}

/* Deliver every queued write; returns the number delivered. */
static uint32_t Pump(MTK_BUTTONS_CORE *Core, INBOX *Inbox, uint32_t Now) {
  MTK_BUTTON_ACTION Action;
  uint32_t Count = 0;
  while (MtkButtonsCorePeek(Core, Now, &Action) == MtkButtonsCoreSuccess) {
    CHECK(Action.Button < 5 && Action.Pressed <= 1);
    CHECK(Action.Button != MtkButtonPower || Action.Pressed == 1);
    InboxWrite(Inbox, Action.Button);
    CHECK(MtkButtonsCoreComplete(Core, &Action, 1) == MtkButtonsCoreSuccess);
    if (++Count > 64) break;
  }
  return Count;
}

static void Start(MTK_BUTTONS_CORE *Core, INBOX *Inbox, uint8_t Held, uint32_t Now) {
  memset(Inbox, 0, sizeof(*Inbox));
  CHECK(MtkButtonsCoreInitialize(Core) == MtkButtonsCoreSuccess);
  Volume(Core, (uint8_t)(Held & MTK_BUTTON_STATE_VOLUME), Now);
  Power(Core, (uint8_t)((Held & MTK_BUTTON_STATE_POWER) != 0), 0, 0, Now);
  CHECK(Pump(Core, Inbox, Now) == 0);
}

static void TestDecodeEveryKeyAndPolarity(void) {
  MTK_BUTTON_KPD_SAMPLE Sample;
  uint8_t Pressed = 0xff;
  uint32_t Bit;

  Sample = Kpd(0);
  CHECK(MtkButtonsCoreDecodeKpd(&Sample, &Pressed) == 1 && Pressed == 0);
  Sample = Kpd(MTK_BUTTON_STATE_VOLUME_UP);
  CHECK(Sample.Mem[0] == 0xfffeU);
  CHECK(MtkButtonsCoreDecodeKpd(&Sample, &Pressed) == 1 &&
        Pressed == MTK_BUTTON_STATE_VOLUME_UP);
  Sample = Kpd(MTK_BUTTON_STATE_VOLUME_DOWN);
  CHECK(Sample.Mem[0] == 0xfffdU);
  CHECK(MtkButtonsCoreDecodeKpd(&Sample, &Pressed) == 1 &&
        Pressed == MTK_BUTTON_STATE_VOLUME_DOWN);
  Sample = Kpd(MTK_BUTTON_STATE_VOLUME);
  CHECK(MtkButtonsCoreDecodeKpd(&Sample, &Pressed) == 1 &&
        Pressed == MTK_BUTTON_STATE_VOLUME);
  /* Unmapped matrix bits (stock hw-init-map entries 2..71 are zero) never
     produce a key. */
  for (Bit = 2; Bit < 16; ++Bit) {
    Sample = Kpd(0);
    Sample.Mem[0] &= (uint16_t)~(1U << Bit);
    CHECK(MtkButtonsCoreDecodeKpd(&Sample, &Pressed) == 1 && Pressed == 0);
  }
  Sample = Kpd(0);
  Sample.Mem[1] = 0;
  Sample.Mem[2] = 0;
  Sample.Mem[3] = 0;
  Sample.Mem[4] = 0;
  CHECK(MtkButtonsCoreDecodeKpd(&Sample, &Pressed) == 1 && Pressed == 0);
  /* All status words low, as an unclocked block reads: not a key state. */
  memset(&Sample, 0, sizeof(Sample));
  Pressed = 0x5a;
  CHECK(MtkButtonsCoreDecodeKpd(&Sample, &Pressed) == 0 && Pressed == 0x5a);
  Sample.Mem[4] = 0xff00U; /* MEM5 holds 8 status bits only */
  CHECK(MtkButtonsCoreDecodeKpd(&Sample, &Pressed) == 0);
  Sample.Mem[4] = 0x0001U;
  CHECK(MtkButtonsCoreDecodeKpd(&Sample, &Pressed) == 1 &&
        Pressed == MTK_BUTTON_STATE_VOLUME);
  CHECK(MtkButtonsCoreDecodeKpd(0, &Pressed) == 0);
  CHECK(MtkButtonsCoreDecodeKpd(&Sample, 0) == 0);
  /* PMIC TOPSTATUS bit 1 is active-low; other bits are ignored. */
  {
    MTK_BUTTONS_CORE Core;
    INBOX Inbox;
    Start(&Core, &Inbox, 0, 0);
    CHECK(MtkButtonsCoreSamplePower(&Core, 0xfffdU, 0, 0, 10) == MtkButtonsCoreSuccess);
    CHECK(Core.PowerPhysical == 1);
    CHECK(MtkButtonsCoreSamplePower(&Core, 0x0002U, 0, 0, 20) == MtkButtonsCoreSuccess);
    CHECK(Core.PowerPhysical == 0);
    CHECK(MtkButtonsCoreSamplePower(&Core, 0x0000U, 0, 0, 30) == MtkButtonsCoreSuccess);
    CHECK(Core.PowerPhysical == 1);
    CHECK(Pump(&Core, &Inbox, 30) == 2 && Inbox.PowerReports == 2);
  }
}

static void TestVolumePressReleaseEachKey(void) {
  MTK_BUTTONS_CORE Core;
  INBOX Inbox;
  Start(&Core, &Inbox, 0, 0);

  Volume(&Core, MTK_BUTTON_STATE_VOLUME_UP, 20);
  CHECK(Core.Count == 1 && Core.Queue[0].Button == MtkButtonVolumeUp &&
        Core.Queue[0].Pressed == 1);
  CHECK(Pump(&Core, &Inbox, 20) == 1 && Inbox.State[MtkButtonVolumeUp] == 1);
  Volume(&Core, MTK_BUTTON_STATE_VOLUME_UP, 40); /* held: nothing new */
  CHECK(Pump(&Core, &Inbox, 40) == 0);
  Volume(&Core, 0, 60);
  CHECK(Pump(&Core, &Inbox, 60) == 1 && Inbox.State[MtkButtonVolumeUp] == 0);
  CHECK(Inbox.Downs[MtkButtonVolumeUp] == 1 && Inbox.Ups[MtkButtonVolumeUp] == 1);

  Volume(&Core, MTK_BUTTON_STATE_VOLUME_DOWN, 80);
  CHECK(Pump(&Core, &Inbox, 80) == 1 && Inbox.State[MtkButtonVolumeDown] == 1);
  Volume(&Core, 0, 100);
  CHECK(Pump(&Core, &Inbox, 100) == 1 && Inbox.State[MtkButtonVolumeDown] == 0);
  CHECK(Inbox.Downs[MtkButtonVolumeDown] == 1 && Inbox.Ups[MtkButtonVolumeDown] == 1);
  CHECK(Inbox.PowerReports == 0 && Inbox.Writes == 4);
  CHECK(Core.Presses[MTK_BUTTON_KEY_VOLUME_UP] == 1 &&
        Core.Releases[MTK_BUTTON_KEY_VOLUME_UP] == 1 &&
        Core.Presses[MTK_BUTTON_KEY_VOLUME_DOWN] == 1 &&
        Core.Releases[MTK_BUTTON_KEY_VOLUME_DOWN] == 1);
  CHECK(Core.Delivered[MTK_BUTTON_KEY_VOLUME_UP] == 2 &&
        Core.Delivered[MTK_BUTTON_KEY_VOLUME_DOWN] == 2);
  CHECK(Core.VolumeDelivered == 0 && Core.VolumeWanted == 0);
}

static void TestSimultaneousOrdering(void) {
  MTK_BUTTONS_CORE Core;
  INBOX Inbox;
  Start(&Core, &Inbox, 0, 0);

  Volume(&Core, MTK_BUTTON_STATE_VOLUME, 20);
  CHECK(Core.Count == 2 && Core.Queue[0].Button == MtkButtonVolumeUp &&
        Core.Queue[1].Button == MtkButtonVolumeDown &&
        Core.Queue[0].Pressed == 1 && Core.Queue[1].Pressed == 1);
  CHECK(Pump(&Core, &Inbox, 20) == 2);
  /* Up released while down is held, then down released and up pressed in
     the same sample: releases always go first. */
  Volume(&Core, MTK_BUTTON_STATE_VOLUME_DOWN, 40);
  CHECK(Pump(&Core, &Inbox, 40) == 1 && Inbox.Log[2] == MtkButtonVolumeUp);
  Volume(&Core, MTK_BUTTON_STATE_VOLUME_UP, 60);
  CHECK(Core.Count == 2 && Core.Queue[0].Button == MtkButtonVolumeDown &&
        Core.Queue[0].Pressed == 0 && Core.Queue[1].Button == MtkButtonVolumeUp &&
        Core.Queue[1].Pressed == 1);
  CHECK(Pump(&Core, &Inbox, 60) == 2);
  Volume(&Core, 0, 80);
  CHECK(Pump(&Core, &Inbox, 80) == 1);
  CHECK(Inbox.State[MtkButtonVolumeUp] == 0 && Inbox.State[MtkButtonVolumeDown] == 0);
  /* Both released at once: volume down first. */
  Volume(&Core, MTK_BUTTON_STATE_VOLUME, 100);
  CHECK(Pump(&Core, &Inbox, 100) == 2);
  Volume(&Core, 0, 120);
  CHECK(Core.Count == 2 && Core.Queue[0].Button == MtkButtonVolumeDown &&
        Core.Queue[1].Button == MtkButtonVolumeUp &&
        Core.Queue[0].Pressed == 0 && Core.Queue[1].Pressed == 0);
  CHECK(Pump(&Core, &Inbox, 120) == 2);
  CHECK(Inbox.State[MtkButtonVolumeUp] == 0 && Inbox.State[MtkButtonVolumeDown] == 0);
  /* Power and volume in the same sample period stay independent. */
  Power(&Core, 1, 0, 0, 140);
  Volume(&Core, MTK_BUTTON_STATE_VOLUME_UP, 140);
  CHECK(Pump(&Core, &Inbox, 140) == 2 && Inbox.PowerReports == 1 &&
        Inbox.State[MtkButtonVolumeUp] == 1);
}

static void TestPowerIsOneWritePerPress(void) {
  MTK_BUTTONS_CORE Core;
  INBOX Inbox;
  uint32_t Now;
  Start(&Core, &Inbox, 0, 0);

  Power(&Core, 1, 0, 0, 20);
  CHECK(Core.Count == 1 && Core.Queue[0].Button == MtkButtonPower &&
        Core.Queue[0].Pressed == 1);
  CHECK(Pump(&Core, &Inbox, 20) == 1 && Inbox.PowerReports == 1);
  /* Held for 3 s: no repeat. Released: no write (press-only inbox mode). */
  for (Now = 40; Now < 3000; Now += 20) Power(&Core, 1, 0, 0, Now);
  CHECK(Pump(&Core, &Inbox, Now) == 0);
  Power(&Core, 0, 0, 0, Now);
  CHECK(Core.Count == 0 && Pump(&Core, &Inbox, Now) == 0);
  CHECK(Inbox.PowerReports == 1 && Inbox.State[0] == 0);
  /* Second press: one more report, never two per press. */
  Power(&Core, 1, 0, 0, Now + 20);
  Power(&Core, 0, 0, 0, Now + 40);
  CHECK(Pump(&Core, &Inbox, Now + 40) == 1 && Inbox.PowerReports == 2);
  CHECK(Core.Presses[MTK_BUTTON_KEY_POWER] == 2 &&
        Core.Releases[MTK_BUTTON_KEY_POWER] == 2 &&
        Core.Delivered[MTK_BUTTON_KEY_POWER] == 2);
}

static void TestPowerCapturedTap(void) {
  MTK_BUTTONS_CORE Core;
  INBOX Inbox;
  Start(&Core, &Inbox, 0, 0);

  /* Untrusted events never create presses. */
  Power(&Core, 0, MTK_BUTTON_POWER_EVENT_MASK, 0, 20);
  CHECK(Core.Count == 0 && Core.PowerTaps == 0);
  /* Up before and now, press captured since the last clear: one tap. */
  Power(&Core, 0, MTK_BUTTON_POWER_EVENT_MASK, 1, 40);
  CHECK(Core.Count == 1 && Core.PowerTaps == 1);
  Power(&Core, 0, MTK_BUTTON_POWER_EVENT_PRESSED, 1, 60);
  CHECK(Core.Count == 2 && Core.PowerTaps == 2);
  CHECK(Pump(&Core, &Inbox, 60) == 2 && Inbox.PowerReports == 2);
  /* A release capture alone is not a press. */
  Power(&Core, 0, MTK_BUTTON_POWER_EVENT_RELEASED, 1, 80);
  CHECK(Core.Count == 0);
  /* A level edge counts once even if its capture is also present. */
  Power(&Core, 1, MTK_BUTTON_POWER_EVENT_PRESSED, 1, 100);
  CHECK(Core.Count == 1);
  Power(&Core, 1, MTK_BUTTON_POWER_EVENT_PRESSED, 1, 120);
  Power(&Core, 0, MTK_BUTTON_POWER_EVENT_MASK, 1, 140);
  CHECK(Core.Count == 1 && Pump(&Core, &Inbox, 140) == 1 && Inbox.PowerReports == 3);
  CHECK(MtkButtonsCoreSamplePower(&Core, 0xffffU, 0x02U, 1, 160) == MtkButtonsCoreInvalid);
  CHECK(MtkButtonsCoreSamplePower(&Core, 0xffffU, 0x01U, 2, 160) == MtkButtonsCoreInvalid);
  CHECK(MtkButtonsCoreSamplePower(0, 0xffffU, 0, 0, 160) == MtkButtonsCoreInvalid);
}

static void TestHeldAtStartIsIgnoredUntilReleased(void) {
  MTK_BUTTONS_CORE Core;
  INBOX Inbox;
  Start(&Core, &Inbox, MTK_BUTTON_STATE_POWER | MTK_BUTTON_STATE_VOLUME_DOWN, 0);
  CHECK(Core.VolumeSuppressed == MTK_BUTTON_STATE_VOLUME_DOWN && Core.PowerSuppressed == 1);
  CHECK(Core.SuppressedAtBaseline == 2);

  Volume(&Core, MTK_BUTTON_STATE_VOLUME_DOWN, 20);
  Power(&Core, 1, MTK_BUTTON_POWER_EVENT_PRESSED, 1, 20);
  CHECK(Pump(&Core, &Inbox, 20) == 0);
  /* Releasing an ignored key writes nothing. */
  Volume(&Core, 0, 40);
  Power(&Core, 0, 0, 1, 40);
  CHECK(Pump(&Core, &Inbox, 40) == 0 && Inbox.Writes == 0);
  CHECK(Core.VolumeSuppressed == 0 && Core.PowerSuppressed == 0);
  /* A fresh press then works. */
  Volume(&Core, MTK_BUTTON_STATE_VOLUME_DOWN, 60);
  Power(&Core, 1, 0, 1, 60);
  CHECK(Pump(&Core, &Inbox, 60) == 2 && Inbox.PowerReports == 1 &&
        Inbox.State[MtkButtonVolumeDown] == 1);
  /* Another key pressed while one is ignored is not affected. */
  Start(&Core, &Inbox, MTK_BUTTON_STATE_VOLUME_UP, 1000);
  Volume(&Core, MTK_BUTTON_STATE_VOLUME, 1020);
  CHECK(Pump(&Core, &Inbox, 1020) == 1 && Inbox.State[MtkButtonVolumeDown] == 1 &&
        Inbox.State[MtkButtonVolumeUp] == 0);
}

static void TestFailedWriteIsRetriedInOrder(void) {
  MTK_BUTTONS_CORE Core;
  INBOX Inbox;
  MTK_BUTTON_ACTION Action, Again;
  Start(&Core, &Inbox, 0, 0);

  Volume(&Core, MTK_BUTTON_STATE_VOLUME_UP, 20);
  Volume(&Core, 0, 40);
  Power(&Core, 1, 0, 0, 40);
  CHECK(Core.Count == 3);
  CHECK(MtkButtonsCorePeek(&Core, 60, &Action) == MtkButtonsCoreSuccess);
  CHECK(MtkButtonsCoreComplete(&Core, &Action, 0) == MtkButtonsCoreSuccess);
  CHECK(Core.Count == 3 && Core.VolumeDelivered == 0);
  CHECK(MtkButtonsCorePeek(&Core, 500, &Again) == MtkButtonsCoreSuccess);
  CHECK(memcmp(&Action, &Again, sizeof(Action)) == 0);
  CHECK(Pump(&Core, &Inbox, 500) == 3);
  CHECK(Inbox.Log[0] == MtkButtonVolumeUp && Inbox.Log[1] == MtkButtonVolumeUp &&
        Inbox.Log[2] == MtkButtonPower);
  CHECK(Inbox.State[MtkButtonVolumeUp] == 0 && Inbox.PowerReports == 1);

  /* Completion must match the head and arguments must be valid. */
  Power(&Core, 0, 0, 0, 600);
  Volume(&Core, MTK_BUTTON_STATE_VOLUME_DOWN, 600);
  CHECK(MtkButtonsCorePeek(&Core, 600, &Action) == MtkButtonsCoreSuccess);
  Again = Action;
  Again.Pressed ^= 1U;
  CHECK(MtkButtonsCoreComplete(&Core, &Again, 1) == MtkButtonsCoreInvalid);
  Again = Action;
  Again.QueuedMs += 1;
  CHECK(MtkButtonsCoreComplete(&Core, &Again, 1) == MtkButtonsCoreInvalid);
  CHECK(MtkButtonsCoreComplete(&Core, &Action, 2) == MtkButtonsCoreInvalid);
  CHECK(MtkButtonsCoreComplete(0, &Action, 1) == MtkButtonsCoreInvalid);
  CHECK(MtkButtonsCoreComplete(&Core, 0, 1) == MtkButtonsCoreInvalid);
  CHECK(MtkButtonsCorePeek(&Core, 600, 0) == MtkButtonsCoreInvalid);
  CHECK(Core.Count == 1 && Pump(&Core, &Inbox, 600) == 1);
  CHECK(MtkButtonsCoreComplete(&Core, &Action, 1) == MtkButtonsCoreNotReady);
  CHECK(MtkButtonsCorePeek(&Core, 600, &Action) == MtkButtonsCoreNotReady);
}

static void TestStaleWritesAreDroppedAndResynced(void) {
  MTK_BUTTONS_CORE Core;
  INBOX Inbox;
  MTK_BUTTON_ACTION Action;
  Start(&Core, &Inbox, 0, 0);

  /* Target missing: a power press and a volume tap wait, then age out. */
  Power(&Core, 1, 0, 0, 20);
  Volume(&Core, MTK_BUTTON_STATE_VOLUME_UP, 20);
  Volume(&Core, 0, 60);
  Volume(&Core, MTK_BUTTON_STATE_VOLUME_DOWN, 80);
  CHECK(Core.Count == 4);
  CHECK(MtkButtonsCorePeek(&Core, 20 + MTK_BUTTON_ACTION_MAX_AGE_MS, &Action) ==
        MtkButtonsCoreSuccess && Action.Button == MtkButtonPower);
  CHECK(MtkButtonsCorePeek(&Core, 21 + MTK_BUTTON_ACTION_MAX_AGE_MS, &Action) ==
        MtkButtonsCoreSuccess);
  /* Power press dropped; every queued volume write dropped together; the
     still-held volume down is then pressed by the resynchronization. */
  CHECK(Core.StaleDropped == 4 && Core.Resyncs == 1);
  CHECK(Action.Button == MtkButtonVolumeDown && Action.Pressed == 1 && Action.Resync == 1);
  CHECK(Pump(&Core, &Inbox, 2000) == 1);
  CHECK(Inbox.PowerReports == 0 && Inbox.State[MtkButtonVolumeDown] == 1 &&
        Inbox.State[MtkButtonVolumeUp] == 0);
  Volume(&Core, 0, 2020);
  CHECK(Pump(&Core, &Inbox, 2020) == 1 && Inbox.State[MtkButtonVolumeDown] == 0);

  /* Release write ages out while the inbox reports the key down: the
     resynchronization releases it. */
  Volume(&Core, MTK_BUTTON_STATE_VOLUME_UP, 3000);
  CHECK(Pump(&Core, &Inbox, 3000) == 1);
  Volume(&Core, 0, 3020);
  CHECK(MtkButtonsCorePeek(&Core, 3020, &Action) == MtkButtonsCoreSuccess);
  CHECK(MtkButtonsCoreComplete(&Core, &Action, 0) == MtkButtonsCoreSuccess);
  CHECK(MtkButtonsCorePeek(&Core, 3020 + MTK_BUTTON_ACTION_MAX_AGE_MS + 1, &Action) ==
        MtkButtonsCoreSuccess && Action.Resync == 1 && Action.Pressed == 0);
  CHECK(Pump(&Core, &Inbox, 6000) == 1 && Inbox.State[MtkButtonVolumeUp] == 0);
  CHECK(Core.ResyncPending == 0 && Core.VolumeDelivered == 0);

  /* Time wraps: ages are computed modulo 2^32. */
  Start(&Core, &Inbox, 0, 0xfffffff0U);
  Power(&Core, 1, 0, 0, 0xfffffff0U);
  CHECK(MtkButtonsCorePeek(&Core, 0x00000100U, &Action) == MtkButtonsCoreSuccess);
  CHECK(MtkButtonsCorePeek(&Core, 0xfffffff0U + MTK_BUTTON_ACTION_MAX_AGE_MS + 1U,
                           &Action) == MtkButtonsCoreNotReady);
}

static void TestOverflowKeepsPairsAndConverges(void) {
  MTK_BUTTONS_CORE Core;
  INBOX Inbox;
  uint32_t Cycle, Now = 20;
  Start(&Core, &Inbox, 0, 0);

  /* Chatter with nothing delivered: more toggles than the queue holds. */
  for (Cycle = 0; Cycle < MTK_BUTTON_QUEUE_CAPACITY; ++Cycle) {
    Volume(&Core, MTK_BUTTON_STATE_VOLUME_UP, Now);
    Now += 1;
    Volume(&Core, 0, Now);
    Now += 1;
  }
  Volume(&Core, MTK_BUTTON_STATE_VOLUME, Now);
  CHECK(Core.Count == MTK_BUTTON_QUEUE_CAPACITY);
  CHECK(Core.QueueOverflows >= 1 && Core.ResyncPending == 1);
  /* Power presses past capacity are dropped and counted. */
  {
    uint32_t Overflows = Core.QueueOverflows;
    Power(&Core, 1, 0, 0, Now);
    CHECK(Core.Count == MTK_BUTTON_QUEUE_CAPACITY && Core.QueueOverflows == Overflows + 1U);
  }
  CHECK(Pump(&Core, &Inbox, Now) == MTK_BUTTON_QUEUE_CAPACITY + 2U);
  /* Queued pairs delivered intact, then the resync pressed both keys. */
  CHECK(Inbox.State[MtkButtonVolumeUp] == 1 && Inbox.State[MtkButtonVolumeDown] == 1);
  CHECK(Core.VolumeDelivered == MTK_BUTTON_STATE_VOLUME && Core.ResyncPending == 0);
  Volume(&Core, 0, Now + 20);
  Power(&Core, 0, 0, 0, Now + 20);
  CHECK(Pump(&Core, &Inbox, Now + 20) == 2);
  CHECK(Inbox.State[MtkButtonVolumeUp] == 0 && Inbox.State[MtkButtonVolumeDown] == 0);
  CHECK(Inbox.PowerReports == 0);
}

static void TestIdenticalSamplesProduceNothing(void) {
  MTK_BUTTONS_CORE Core;
  INBOX Inbox;
  uint32_t Index;
  Start(&Core, &Inbox, 0, 0);
  Volume(&Core, MTK_BUTTON_STATE_VOLUME_UP, 20);
  Power(&Core, 1, 0, 0, 20);
  CHECK(Pump(&Core, &Inbox, 20) == 2);
  /* An interrupt storm resamples the same state many times. */
  for (Index = 0; Index < 5000; ++Index) {
    Volume(&Core, MTK_BUTTON_STATE_VOLUME_UP, 20 + Index % 7U);
    Power(&Core, 1, 0, 0, 20 + Index % 7U);
  }
  CHECK(Core.Count == 0 && Pump(&Core, &Inbox, 40) == 0 && Inbox.Writes == 2);
}

static void TestVolumeHoldLimit(void) {
  MTK_BUTTONS_CORE Core;
  INBOX Inbox;
  uint32_t Now;
  Start(&Core, &Inbox, 0, 0);

  Volume(&Core, MTK_BUTTON_STATE_VOLUME_UP, 100);
  CHECK(Pump(&Core, &Inbox, 100) == 1);
  for (Now = 120; Now < 100 + MTK_BUTTON_VOLUME_HOLD_LIMIT_MS; Now += 20) {
    Volume(&Core, MTK_BUTTON_STATE_VOLUME_UP, Now);
  }
  CHECK(Core.Count == 0 && Core.HoldLimitReleases == 0);
  Volume(&Core, MTK_BUTTON_STATE_VOLUME_UP, 100 + MTK_BUTTON_VOLUME_HOLD_LIMIT_MS);
  CHECK(Core.HoldLimitReleases == 1 && Core.VolumeSuppressed == MTK_BUTTON_STATE_VOLUME_UP);
  CHECK(Pump(&Core, &Inbox, Now) == 1 && Inbox.State[MtkButtonVolumeUp] == 0);
  Volume(&Core, MTK_BUTTON_STATE_VOLUME_UP, Now + 5000);
  CHECK(Pump(&Core, &Inbox, Now + 5000) == 0);
  Volume(&Core, 0, Now + 5020);
  CHECK(Pump(&Core, &Inbox, Now + 5020) == 0 && Core.VolumeSuppressed == 0);
  Volume(&Core, MTK_BUTTON_STATE_VOLUME_UP, Now + 5040);
  CHECK(Pump(&Core, &Inbox, Now + 5040) == 1 && Inbox.State[MtkButtonVolumeUp] == 1);

  /* Applied without new valid samples as well (dead matrix reads). */
  Start(&Core, &Inbox, 0, 0);
  Volume(&Core, MTK_BUTTON_STATE_VOLUME_DOWN, 20);
  CHECK(Pump(&Core, &Inbox, 20) == 1);
  MtkButtonsCoreCheckHoldLimit(&Core, 20 + MTK_BUTTON_VOLUME_HOLD_LIMIT_MS - 1U);
  CHECK(Core.Count == 0);
  MtkButtonsCoreCheckHoldLimit(&Core, 20 + MTK_BUTTON_VOLUME_HOLD_LIMIT_MS);
  CHECK(Pump(&Core, &Inbox, 20 + MTK_BUTTON_VOLUME_HOLD_LIMIT_MS) == 1 &&
        Inbox.State[MtkButtonVolumeDown] == 0);
}

static void TestInvalidSamplesChangeNothing(void) {
  MTK_BUTTONS_CORE Core;
  INBOX Inbox;
  MTK_BUTTON_KPD_SAMPLE Dead;
  Start(&Core, &Inbox, 0, 0);
  Volume(&Core, MTK_BUTTON_STATE_VOLUME_UP, 20);
  CHECK(Pump(&Core, &Inbox, 20) == 1);
  memset(&Dead, 0, sizeof(Dead));
  CHECK(MtkButtonsCoreSampleVolume(&Core, &Dead, 40) == MtkButtonsCoreNotReady);
  CHECK(Core.InvalidKpdSamples == 1 && Core.VolumePhysical == MTK_BUTTON_STATE_VOLUME_UP);
  CHECK(Core.Count == 0);
  CHECK(MtkButtonsCoreSampleVolume(&Core, 0, 40) == MtkButtonsCoreInvalid);
  CHECK(MtkButtonsCoreSampleVolume(0, &Dead, 40) == MtkButtonsCoreInvalid);
  CHECK(MtkButtonsCoreInitialize(0) == MtkButtonsCoreInvalid);
  {
    MTK_BUTTONS_CORE Raw;
    memset(&Raw, 0, sizeof(Raw));
    CHECK(MtkButtonsCoreSampleVolume(&Raw, &Dead, 0) == MtkButtonsCoreInvalid);
    CHECK(MtkButtonsCoreQueueReleaseAll(&Raw, 0, 0) == MtkButtonsCoreInvalid);
    CHECK(MtkButtonsCoreResetBaseline(&Raw) == MtkButtonsCoreInvalid);
  }
  /* An invalid first sample does not seed the baseline. */
  CHECK(MtkButtonsCoreInitialize(&Core) == MtkButtonsCoreSuccess);
  CHECK(MtkButtonsCoreSampleVolume(&Core, &Dead, 0) == MtkButtonsCoreNotReady);
  CHECK(Core.VolumeBaselineValid == 0);
}

static void TestLeavingAndReenteringD0(void) {
  MTK_BUTTONS_CORE Core;
  INBOX Inbox;
  MTK_BUTTON_ACTION Action;
  uint32_t Dropped = 99;
  Start(&Core, &Inbox, 0, 0);

  Volume(&Core, MTK_BUTTON_STATE_VOLUME, 20);
  CHECK(Pump(&Core, &Inbox, 20) == 2);
  Power(&Core, 1, 0, 0, 40);  /* queued, not delivered before D0 exit */
  CHECK(MtkButtonsCoreQueueReleaseAll(&Core, 60, &Dropped) == MtkButtonsCoreSuccess);
  CHECK(Dropped == 1 && Core.Count == 2);
  CHECK(Core.Queue[0].Button == MtkButtonVolumeDown && Core.Queue[0].Pressed == 0 &&
        Core.Queue[1].Button == MtkButtonVolumeUp && Core.Queue[1].Pressed == 0);
  CHECK(Pump(&Core, &Inbox, 60) == 2);
  CHECK(Inbox.State[MtkButtonVolumeUp] == 0 && Inbox.State[MtkButtonVolumeDown] == 0 &&
        Inbox.PowerReports == 0);
  CHECK(MtkButtonsCoreResetBaseline(&Core) == MtkButtonsCoreSuccess);
  CHECK(Core.ResyncPending == 0);
  /* Keys still held at the next D0 are ignored until released. */
  Volume(&Core, MTK_BUTTON_STATE_VOLUME, 1000);
  Power(&Core, 1, 0, 0, 1000);
  CHECK(Pump(&Core, &Inbox, 1000) == 0);
  Volume(&Core, 0, 1020);
  Power(&Core, 0, 0, 0, 1020);
  CHECK(Pump(&Core, &Inbox, 1020) == 0);

  /* Releases that could not be delivered are resynchronized after D0 entry. */
  Volume(&Core, MTK_BUTTON_STATE_VOLUME_UP, 1040);
  CHECK(Pump(&Core, &Inbox, 1040) == 1);
  CHECK(MtkButtonsCoreQueueReleaseAll(&Core, 1060, 0) == MtkButtonsCoreSuccess);
  CHECK(MtkButtonsCorePeek(&Core, 1060, &Action) == MtkButtonsCoreSuccess);
  CHECK(MtkButtonsCoreComplete(&Core, &Action, 0) == MtkButtonsCoreSuccess);
  CHECK(MtkButtonsCoreResetBaseline(&Core) == MtkButtonsCoreSuccess);
  CHECK(Core.Count == 0 && Core.ResyncPending == 1);
  Volume(&Core, MTK_BUTTON_STATE_VOLUME_UP, 2000); /* still held: ignored */
  CHECK(Pump(&Core, &Inbox, 2000) == 1 && Inbox.State[MtkButtonVolumeUp] == 0);
  Volume(&Core, 0, 2020);
  Volume(&Core, MTK_BUTTON_STATE_VOLUME_UP, 2040);
  CHECK(Pump(&Core, &Inbox, 2040) == 1 && Inbox.State[MtkButtonVolumeUp] == 1);
}

static void TestRandomSequencesStayConsistent(void) {
  MTK_BUTTONS_CORE Core;
  INBOX Inbox;
  uint32_t Seed = 0x1234567U, Step, Now = 0, Presses = 0;
  uint8_t VolumeState = 0, PowerDown = 0;
  Start(&Core, &Inbox, 0, 0);
  for (Step = 0; Step < 20000; ++Step) {
    MTK_BUTTON_KPD_SAMPLE Sample;
    MTK_BUTTON_ACTION Action;
    uint32_t Draw;
    Seed = Seed * 1103515245U + 12345U;
    Draw = Seed >> 8;
    Now += 1U + (Draw % 40U);
    if ((Draw & 0x30U) == 0) VolumeState ^= MTK_BUTTON_STATE_VOLUME_UP;
    if ((Draw & 0xc0U) == 0) VolumeState ^= MTK_BUTTON_STATE_VOLUME_DOWN;
    if ((Draw & 0x300U) == 0) {
      PowerDown ^= 1U;
      if (PowerDown) ++Presses;
    }
    Sample = Kpd(VolumeState);
    CHECK(MtkButtonsCoreSampleVolume(&Core, &Sample, Now) == MtkButtonsCoreSuccess);
    Power(&Core, PowerDown, 0, 0, Now);
    /* The injection target fails one write in eight. */
    while (MtkButtonsCorePeek(&Core, Now, &Action) == MtkButtonsCoreSuccess) {
      if (((Seed >> 20) & 7U) == 0) {
        CHECK(MtkButtonsCoreComplete(&Core, &Action, 0) == MtkButtonsCoreSuccess);
        Seed = Seed * 1103515245U + 12345U;
        break;
      }
      InboxWrite(&Inbox, Action.Button);
      CHECK(MtkButtonsCoreComplete(&Core, &Action, 1) == MtkButtonsCoreSuccess);
      Seed = Seed * 1103515245U + 12345U;
    }
    CHECK(Inbox.State[MtkButtonVolumeUp] ==
          ((Core.VolumeDelivered & MTK_BUTTON_STATE_VOLUME_UP) != 0));
    CHECK(Inbox.State[MtkButtonVolumeDown] ==
          ((Core.VolumeDelivered & MTK_BUTTON_STATE_VOLUME_DOWN) != 0));
    CHECK(Core.Count <= MTK_BUTTON_QUEUE_CAPACITY);
  }
  /* Settle: everything up, every queued write delivered or aged out. */
  {
    MTK_BUTTON_KPD_SAMPLE Up = Kpd(0);
    Now += 20;
    CHECK(MtkButtonsCoreSampleVolume(&Core, &Up, Now) == MtkButtonsCoreSuccess);
    Power(&Core, 0, 0, 0, Now);
    (void)Pump(&Core, &Inbox, Now);
  }
  CHECK(Inbox.State[MtkButtonVolumeUp] == 0 && Inbox.State[MtkButtonVolumeDown] == 0);
  CHECK(Core.Count == 0 && Core.VolumeDelivered == 0);
  CHECK(Inbox.PowerReports <= Presses);
  CHECK(Inbox.PowerReports == Core.Delivered[MTK_BUTTON_KEY_POWER]);
}

static void TestHeadsetButtons(void) {
  MTK_BUTTONS_CORE Core;
  INBOX Inbox;
  MTK_HEADSET_SAMPLE S = {1, 1, 0, 1, 0};
  for (int32_t V = -1; V <= 600; ++V) {
    uint8_t Key = V < 0 || V >= 400 ? MtkHeadsetNone : V < 80 ? MtkHeadsetPlayPause :
                  V < 220 ? MtkHeadsetUp : MtkHeadsetDown;
    Start(&Core, &Inbox, 0, 0);
    S.Ab = 1; S.Millivolts = V;
    CHECK(MtkButtonsCoreSampleHeadset(&Core, &S, 0) == MtkButtonsCoreSuccess);
    S.Ab = 0;
    MtkButtonsCoreSampleHeadset(&Core, &S, 1);
    MtkButtonsCoreSampleHeadset(&Core, &S, 10);
    CHECK(!Core.HeadsetKey && !Pump(&Core, &Inbox, 10));
    MtkButtonsCoreSampleHeadset(&Core, &S, 11);
    MtkButtonsCoreSampleHeadset(&Core, &S, 12);
    CHECK(Core.HeadsetKey == Key);
    CHECK(Pump(&Core, &Inbox, 12) == (Key == MtkHeadsetUp || Key == MtkHeadsetDown));
    CHECK(Inbox.State[MtkButtonVolumeUp] == (Key == MtkHeadsetUp));
    CHECK(Inbox.State[MtkButtonVolumeDown] == (Key == MtkHeadsetDown));
    S.Ab = 1;
    MtkButtonsCoreSampleHeadset(&Core, &S, 13);
    Pump(&Core, &Inbox, 13);
    CHECK(!Core.HeadsetKey && !Core.VolumeDelivered && !Inbox.PowerReports);
  }
  /* An edge captured before a headset report cannot expire its hold.
   * A disconnect during the guard must not generate a click. */
  Start(&Core, &Inbox, 0, 0);
  S = (MTK_HEADSET_SAMPLE){1, 1, 0, 1, 100};
  MtkButtonsCoreSampleHeadset(&Core, &S, 100);
  S.Ab = 0;
  MtkButtonsCoreSampleHeadset(&Core, &S, 110);
  S.PendingDetach = 1;
  MtkButtonsCoreSampleHeadset(&Core, &S, 120);
  CHECK(!Pump(&Core, &Inbox, 120) && !Core.HeadsetKey);
  S.PendingDetach = 0; S.Ab = 1;
  MtkButtonsCoreSampleHeadset(&Core, &S, 130);
  S.Ab = 0;
  MtkButtonsCoreSampleHeadset(&Core, &S, 140);
  MtkButtonsCoreSampleHeadset(&Core, &S, 150);
  Volume(&Core, 0, 135);
  CHECK(Pump(&Core, &Inbox, 151)==1 && Inbox.State[MtkButtonVolumeUp]);
  S.Attached = 0;
  MtkButtonsCoreSampleHeadset(&Core, &S, 160);
  CHECK(Pump(&Core, &Inbox, 160)==1 && !Inbox.State[MtkButtonVolumeUp]);
  for (unsigned Loss = 0; Loss < 6; ++Loss) {
    Start(&Core, &Inbox, 0, 0);
    S = (MTK_HEADSET_SAMPLE){1, 0, 0, 1, 150};
    /* Held at attach: wait for a real release. */
    MtkButtonsCoreSampleHeadset(&Core, &S, 100);
    MtkButtonsCoreSampleHeadset(&Core, &S, 130);
    CHECK(!Core.HeadsetKey && !Core.Count);
    S.Ab = 1;
    MtkButtonsCoreSampleHeadset(&Core, &S, UINT32_MAX - 6);
    S.Ab = 0;
    MtkButtonsCoreSampleHeadset(&Core, &S, UINT32_MAX - 5);
    MtkButtonsCoreSampleHeadset(&Core, &S, 4);
    CHECK(Pump(&Core, &Inbox, 4) == 1 && Inbox.State[MtkButtonVolumeUp]);
    if (Loss == 0) S.Attached = 0;
    if (Loss == 1) S.PendingDetach = 1;
    if (Loss == 2) S.VoltageValid = 0;
    if (Loss == 3) S.Millivolts = 250;
    if (Loss == 4) S.Ab = 3;
    if (Loss == 5) MtkButtonsCoreCheckHoldLimit(&Core, 10010);
    else MtkButtonsCoreSampleHeadset(&Core, &S, 6);
    CHECK(Pump(&Core, &Inbox, Loss == 5 ? 10010 : 6) == 1);
    CHECK(!Inbox.State[MtkButtonVolumeUp] && !Core.HeadsetKey && !Inbox.PowerReports);
  }
}

int TestMain(void) {
  TestHeadsetButtons();
  TestDecodeEveryKeyAndPolarity();
  TestVolumePressReleaseEachKey();
  TestSimultaneousOrdering();
  TestPowerIsOneWritePerPress();
  TestPowerCapturedTap();
  TestHeldAtStartIsIgnoredUntilReleased();
  TestFailedWriteIsRetriedInOrder();
  TestStaleWritesAreDroppedAndResynced();
  TestOverflowKeepsPairsAndConverges();
  TestIdenticalSamplesProduceNothing();
  TestVolumeHoldLimit();
  TestInvalidSamplesChangeNothing();
  TestLeavingAndReenteringD0();
  TestRandomSequencesStayConsistent();
  return (int)(mFailureLine ? mFailureLine : 0);
}
