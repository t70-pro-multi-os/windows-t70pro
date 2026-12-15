/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_BUTTONS_CORE_H_
#define MTK_BUTTONS_CORE_H_

#include <stdint.h>

/*
 * Portable button state machine between the hardware samples and the inbox
 * GPIO button injection interface (msgpiowin32, GUID_GPIOBUTTONS_NOTIFY_
 * INTERFACE). Single caller: the driver serializes every call.
 *
 * Inbox contract (msgpiowin32 10.0.26100, write handler and report builder):
 * - one write of one byte holding a button index below 5; the write only
 *   queues the index, the button state toggles when the HID report is built;
 *   a failed write (bad length or index) changes nothing;
 * - volume up/down: every write toggles the button, so press and release are
 *   one write each and the two must stay paired;
 * - power: BTN0 has neither GpioInt resources nor the Windows button array
 *   _DSM, so the inbox driver runs the power button press-only. Every power
 *   write produces one "System Power Down" report and the button state is
 *   reset at once. A physical press is therefore exactly one write and a
 *   release is none; a second write would be a second press.
 *
 * Stock wiring (stock DT kp@10010000, mt6366keys): KP_MEM1 bit 0 is volume up
 * (KEY_VOLUMEUP), bit 1 volume down (KEY_VOLUMEDOWN), both active-low after
 * the KPD hardware debounce; the power key is MT6366 PWRKEY, TOPSTATUS
 * (0x28) bit 1 active-low, with captured press/release events in
 * PSC_TOP_INT_STATUS0 (0x91c) bits 0 and 2.
 */

/* Values are the inbox GPIO button notify interface indices. */
typedef enum {
  MtkButtonPower = 0,
  MtkButtonWindows = 1,
  MtkButtonVolumeUp = 2,
  MtkButtonVolumeDown = 3,
  MtkButtonRotationLock = 4
} MTK_BUTTON_ID;

typedef enum {
  MtkButtonsCoreSuccess = 0,
  MtkButtonsCoreInvalid,
  MtkButtonsCoreNotReady
} MTK_BUTTONS_CORE_STATUS;

#define MTK_BUTTON_STATE_POWER       0x01U
#define MTK_BUTTON_STATE_VOLUME_UP   0x02U
#define MTK_BUTTON_STATE_VOLUME_DOWN 0x04U
#define MTK_BUTTON_STATE_VOLUME \
  (MTK_BUTTON_STATE_VOLUME_UP | MTK_BUTTON_STATE_VOLUME_DOWN)

/* KP_MEM1 bits (active-low). */
#define MTK_BUTTON_KPD_VOLUME_UP_BIT   0x0001U
#define MTK_BUTTON_KPD_VOLUME_DOWN_BIT 0x0002U
#define MTK_BUTTON_KPD_MEM5_MASK       0x00ffU

/* PMIC TOPSTATUS bit 1 (active-low) and PSC_TOP_INT_STATUS0 event bits. */
#define MTK_BUTTON_PMIC_PWRKEY_LEVEL_BIT 0x0002U
#define MTK_BUTTON_POWER_EVENT_PRESSED   0x01U
#define MTK_BUTTON_POWER_EVENT_RELEASED  0x04U
#define MTK_BUTTON_POWER_EVENT_MASK \
  (MTK_BUTTON_POWER_EVENT_PRESSED | MTK_BUTTON_POWER_EVENT_RELEASED)

/* Statistics index per physical key. */
#define MTK_BUTTON_KEY_POWER       0U
#define MTK_BUTTON_KEY_VOLUME_UP   1U
#define MTK_BUTTON_KEY_VOLUME_DOWN 2U
#define MTK_BUTTON_KEY_COUNT       3U

#define MTK_BUTTON_QUEUE_CAPACITY 16U
/* Undelivered writes older than this are not replayed: a power press or a
 * volume change seconds late would act on a state the user no longer sees.
 * Dropped volume writes are replaced by a resynchronization to the current
 * key state once the injection target accepts writes again. */
#define MTK_BUTTON_ACTION_MAX_AGE_MS 1500U
/* A volume key reported down this long is released to the inbox driver and
 * ignored until it is physically released (bounds a stuck matrix line). */
#define MTK_BUTTON_VOLUME_HOLD_LIMIT_MS 10000U

typedef struct {
  uint8_t Button;   /* MTK_BUTTON_ID */
  uint8_t Pressed;  /* 1 press, 0 release; power writes are always presses */
  uint8_t Resync;   /* 1: queued by a resynchronization */
  uint8_t Reserved;
  uint32_t QueuedMs;
} MTK_BUTTON_ACTION;

typedef struct {
  uint16_t Mem[5];  /* KP_MEM1..KP_MEM5 raw reads */
} MTK_BUTTON_KPD_SAMPLE;

/* T70 ACCDET uses the three-key DT table. The centre key is a media
 * control, never a GPIO power or Windows button. */
typedef enum {
  MtkHeadsetNone, MtkHeadsetPlayPause, MtkHeadsetUp, MtkHeadsetDown
} MTK_HEADSET_KEY;

typedef struct {
  uint8_t Attached;       /* confirmed audio accessory with a microphone */
  uint8_t Ab;             /* 1 idle, 0 pressed */
  uint8_t PendingDetach;  /* EINT bits 2/3 or port removal in progress */
  uint8_t VoltageValid;
  int32_t Millivolts;     /* calibrated value, not the raw ADC code */
} MTK_HEADSET_SAMPLE;

typedef struct {
  uint32_t Signature;
  uint8_t VolumeBaselineValid;
  uint8_t VolumePhysical;    /* last decoded volume state */
  uint8_t VolumeSuppressed;  /* held at baseline or past the hold limit */
  uint8_t VolumeWanted;      /* state the inbox driver should report */
  uint8_t VolumeDelivered;   /* state after every successful write */
  uint8_t PowerBaselineValid;
  uint8_t PowerPhysical;
  uint8_t PowerSuppressed;
  uint8_t ResyncPending;
  uint8_t Head;
  uint8_t Count;
  uint8_t Reserved;
  uint8_t HeadsetArmed;
  uint8_t HeadsetCandidate;
  uint8_t HeadsetKey;
  uint32_t HeadsetSinceMs;
  uint32_t VolumeWantedSinceMs[2];
  MTK_BUTTON_ACTION Queue[MTK_BUTTON_QUEUE_CAPACITY];
  /* Statistics, modulo 2^32. */
  uint32_t Presses[MTK_BUTTON_KEY_COUNT];
  uint32_t Releases[MTK_BUTTON_KEY_COUNT];
  uint32_t Delivered[MTK_BUTTON_KEY_COUNT];
  uint32_t PowerTaps;
  uint32_t InvalidKpdSamples;
  uint32_t QueueOverflows;
  uint32_t StaleDropped;
  uint32_t Resyncs;
  uint32_t HoldLimitReleases;
  uint32_t SuppressedAtBaseline;
} MTK_BUTTONS_CORE;

MTK_BUTTONS_CORE_STATUS MtkButtonsCoreInitialize(MTK_BUTTONS_CORE *Core);

/* Decode KP_MEM1 bits 0/1 (active-low). Returns 0 for a sample that cannot
 * come from a working matrix (every status bit low, as a dead bus reads). */
int MtkButtonsCoreDecodeKpd(const MTK_BUTTON_KPD_SAMPLE *Sample,
                            uint8_t *Pressed);

/*
 * Consume one KPD sample taken at NowMs. The first sample after Initialize
 * or ResetBaseline seeds the state; keys already held are ignored until
 * released. Each change of a non-ignored key queues one toggle (releases
 * before presses, volume down before volume up). Returns NotReady for an
 * invalid sample, which changes nothing.
 */
MTK_BUTTONS_CORE_STATUS MtkButtonsCoreSampleVolume(
  MTK_BUTTONS_CORE *Core,
  const MTK_BUTTON_KPD_SAMPLE *Sample,
  uint32_t NowMs);

/*
 * Consume one PMIC sample. TopStatus is TOPSTATUS (0x28). EventMask holds
 * PSC_TOP_INT_STATUS0 bits 0/2 and is used only when EventsTrusted is
 * nonzero, i.e. the status was cleared after the previous sample: a captured
 * press while the level was up before and is up now is a tap shorter than
 * the sampling gap and counts as one press. Each counted press queues one
 * power write. The first sample seeds the state; a key held then is ignored
 * until released.
 */
MTK_BUTTONS_CORE_STATUS MtkButtonsCoreSamplePower(
  MTK_BUTTONS_CORE *Core,
  uint16_t TopStatus,
  uint8_t EventMask,
  uint8_t EventsTrusted,
  uint32_t NowMs);

/* Single serialized caller, also on detach and input loss. Requires an
 * idle baseline and a matching sample after the 10 ms plug-out guard.
 * Inspect HeadsetKey for the media state. Only volume goes to msgpiowin32. */
MTK_BUTTONS_CORE_STATUS MtkButtonsCoreSampleHeadset(
  MTK_BUTTONS_CORE *Core, const MTK_HEADSET_SAMPLE *Sample, uint32_t NowMs);

/* Apply the volume hold limit at NowMs (also done by SampleVolume). */
void MtkButtonsCoreCheckHoldLimit(MTK_BUTTONS_CORE *Core, uint32_t NowMs);

/*
 * Next write to send at NowMs. Stale writes are dropped first; a dropped
 * volume write discards every queued volume write and schedules a
 * resynchronization, which is queued once no volume write is pending.
 * Returns NotReady when nothing is to be sent.
 */
MTK_BUTTONS_CORE_STATUS MtkButtonsCorePeek(MTK_BUTTONS_CORE *Core,
                                           uint32_t NowMs,
                                           MTK_BUTTON_ACTION *Action);

/*
 * Report the result of the write for the action Peek returned. Delivered=1
 * consumes it. Delivered=0 (the inbox driver did not take the write) keeps
 * it at the head for a later retry; it ages out like any queued write.
 */
MTK_BUTTONS_CORE_STATUS MtkButtonsCoreComplete(MTK_BUTTONS_CORE *Core,
                                               const MTK_BUTTON_ACTION *Action,
                                               uint8_t Delivered);

/*
 * Leaving D0: drop every queued write (counted as stale) and queue releases
 * for the volume keys the inbox driver last saw down. Returns the number of
 * dropped writes in *Dropped when Dropped is not NULL.
 */
MTK_BUTTONS_CORE_STATUS MtkButtonsCoreQueueReleaseAll(MTK_BUTTONS_CORE *Core,
                                                      uint32_t NowMs,
                                                      uint32_t *Dropped);

/*
 * Forget the physical baseline so the next samples seed it again. Queued
 * writes are dropped; volume keys the inbox driver still reports down are
 * released by a resynchronization on the next Peek.
 */
MTK_BUTTONS_CORE_STATUS MtkButtonsCoreResetBaseline(MTK_BUTTONS_CORE *Core);

#endif
