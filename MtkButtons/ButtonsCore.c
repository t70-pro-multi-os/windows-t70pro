/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "ButtonsCore.h"

#define MTK_BUTTONS_CORE_SIGNATURE 0x42373055U

static void MtkButtonsZero(void *Buffer, uint32_t Length) {
  uint8_t *Bytes = (uint8_t *)Buffer;
  uint32_t Index;
  for (Index = 0; Index < Length; ++Index) {
    Bytes[Index] = 0;
  }
}

static int MtkButtonsCoreValid(const MTK_BUTTONS_CORE *Core) {
  return Core != 0 && Core->Signature == MTK_BUTTONS_CORE_SIGNATURE;
}

static uint8_t MtkButtonsVolumeBit(uint8_t Button) {
  if (Button == MtkButtonVolumeUp) return MTK_BUTTON_STATE_VOLUME_UP;
  if (Button == MtkButtonVolumeDown) return MTK_BUTTON_STATE_VOLUME_DOWN;
  return 0;
}

static uint32_t MtkButtonsKeyIndex(uint8_t Button) {
  if (Button == MtkButtonVolumeUp) return MTK_BUTTON_KEY_VOLUME_UP;
  if (Button == MtkButtonVolumeDown) return MTK_BUTTON_KEY_VOLUME_DOWN;
  return MTK_BUTTON_KEY_POWER;
}

MTK_BUTTONS_CORE_STATUS MtkButtonsCoreInitialize(MTK_BUTTONS_CORE *Core) {
  if (Core == 0) {
    return MtkButtonsCoreInvalid;
  }
  MtkButtonsZero(Core, (uint32_t)sizeof(*Core));
  Core->Signature = MTK_BUTTONS_CORE_SIGNATURE;
  return MtkButtonsCoreSuccess;
}

int MtkButtonsCoreDecodeKpd(const MTK_BUTTON_KPD_SAMPLE *Sample,
                            uint8_t *Pressed) {
  uint8_t State = 0;
  if (Sample == 0 || Pressed == 0) {
    return 0;
  }
  /* A working matrix idles with every status bit high (released); all low,
     MEM5 included, is what an unclocked or absent block reads. */
  if (Sample->Mem[0] == 0 && Sample->Mem[1] == 0 && Sample->Mem[2] == 0 &&
      Sample->Mem[3] == 0 &&
      (Sample->Mem[4] & MTK_BUTTON_KPD_MEM5_MASK) == 0) {
    return 0;
  }
  if ((Sample->Mem[0] & MTK_BUTTON_KPD_VOLUME_UP_BIT) == 0) {
    State |= MTK_BUTTON_STATE_VOLUME_UP;
  }
  if ((Sample->Mem[0] & MTK_BUTTON_KPD_VOLUME_DOWN_BIT) == 0) {
    State |= MTK_BUTTON_STATE_VOLUME_DOWN;
  }
  *Pressed = State;
  return 1;
}

static int MtkButtonsEnqueue(MTK_BUTTONS_CORE *Core, uint8_t Button,
                             uint8_t Pressed, uint8_t Resync, uint32_t NowMs) {
  MTK_BUTTON_ACTION *Slot;
  if (Core->Count >= MTK_BUTTON_QUEUE_CAPACITY) {
    return 0;
  }
  Slot = &Core->Queue[(Core->Head + Core->Count) % MTK_BUTTON_QUEUE_CAPACITY];
  Slot->Button = Button;
  Slot->Pressed = Pressed;
  Slot->Resync = Resync;
  Slot->Reserved = 0;
  Slot->QueuedMs = NowMs;
  ++Core->Count;
  return 1;
}

static void MtkButtonsPop(MTK_BUTTONS_CORE *Core) {
  MtkButtonsZero(&Core->Queue[Core->Head], (uint32_t)sizeof(Core->Queue[0]));
  Core->Head = (uint8_t)((Core->Head + 1U) % MTK_BUTTON_QUEUE_CAPACITY);
  --Core->Count;
  if (Core->Count == 0) {
    Core->Head = 0;
  }
}

static int MtkButtonsVolumeQueued(const MTK_BUTTONS_CORE *Core) {
  uint8_t Index;
  for (Index = 0; Index < Core->Count; ++Index) {
    if (MtkButtonsVolumeBit(
          Core->Queue[(Core->Head + Index) % MTK_BUTTON_QUEUE_CAPACITY].Button)) {
      return 1;
    }
  }
  return 0;
}

/* Remove every queued volume write, keeping power writes in order. */
static uint32_t MtkButtonsDropVolume(MTK_BUTTONS_CORE *Core) {
  MTK_BUTTON_ACTION Kept[MTK_BUTTON_QUEUE_CAPACITY];
  uint8_t Index, KeptCount = 0;
  uint32_t Dropped = 0;
  for (Index = 0; Index < Core->Count; ++Index) {
    MTK_BUTTON_ACTION *Entry =
      &Core->Queue[(Core->Head + Index) % MTK_BUTTON_QUEUE_CAPACITY];
    if (MtkButtonsVolumeBit(Entry->Button)) {
      ++Dropped;
    } else {
      Kept[KeptCount++] = *Entry;
    }
  }
  MtkButtonsZero(Core->Queue, (uint32_t)sizeof(Core->Queue));
  for (Index = 0; Index < KeptCount; ++Index) {
    Core->Queue[Index] = Kept[Index];
  }
  Core->Head = 0;
  Core->Count = KeptCount;
  return Dropped;
}

/* An ISR sample may have been captured just before a newer headset
 * observation. It must not appear to be four billion milliseconds old. */
static int MtkButtonsHeldTooLong(uint32_t NowMs, uint32_t SinceMs) {
  uint32_t Age = NowMs - SinceMs;
  return Age <= INT32_MAX && Age >= MTK_BUTTON_VOLUME_HOLD_LIMIT_MS;
}

/* Queue toggles that move the wanted volume state to NewWanted. Once a
   toggle could not be queued, later changes wait for the resynchronization so
   that press/release pairs never split. */
static void MtkButtonsApplyVolume(MTK_BUTTONS_CORE *Core, uint8_t NewWanted,
                                  uint32_t NowMs) {
  static const uint8_t Order[4][2] = {
    { MTK_BUTTON_STATE_VOLUME_DOWN, 0 }, { MTK_BUTTON_STATE_VOLUME_UP, 0 },
    { MTK_BUTTON_STATE_VOLUME_UP, 1 }, { MTK_BUTTON_STATE_VOLUME_DOWN, 1 }
  };
  uint8_t Changed = (uint8_t)(NewWanted ^ Core->VolumeWanted);
  uint32_t Index;

  if (Changed & NewWanted & MTK_BUTTON_STATE_VOLUME_UP) {
    Core->VolumeWantedSinceMs[0] = NowMs;
  }
  if (Changed & NewWanted & MTK_BUTTON_STATE_VOLUME_DOWN) {
    Core->VolumeWantedSinceMs[1] = NowMs;
  }
  for (Index = 0; Index < 4U && !Core->ResyncPending; ++Index) {
    uint8_t Bit = Order[Index][0];
    uint8_t Pressed = Order[Index][1];
    if ((Changed & Bit) == 0 || ((NewWanted & Bit) != 0) != (Pressed != 0)) {
      continue;
    }
    if (!MtkButtonsEnqueue(Core,
                           Bit == MTK_BUTTON_STATE_VOLUME_UP
                             ? (uint8_t)MtkButtonVolumeUp
                             : (uint8_t)MtkButtonVolumeDown,
                           Pressed, 0, NowMs)) {
      ++Core->QueueOverflows;
      Core->ResyncPending = 1;
    }
  }
  Core->VolumeWanted = NewWanted;
}

static uint8_t MtkButtonsHoldLimit(MTK_BUTTONS_CORE *Core, uint8_t Wanted,
                                   uint32_t NowMs) {
  static const uint8_t Bits[2] = {
    MTK_BUTTON_STATE_VOLUME_UP, MTK_BUTTON_STATE_VOLUME_DOWN
  };
  uint32_t Index;
  for (Index = 0; Index < 2U; ++Index) {
    uint8_t Bit = Bits[Index];
    if ((Wanted & Core->VolumeWanted & Bit) != 0 &&
        MtkButtonsHeldTooLong(NowMs, Core->VolumeWantedSinceMs[Index])) {
      Core->VolumeSuppressed |= Bit;
      Wanted &= (uint8_t)~Bit;
      ++Core->HoldLimitReleases;
    }
  }
  return Wanted;
}

static void MtkButtonsMergeVolume(MTK_BUTTONS_CORE *Core, uint32_t NowMs) {
  uint8_t Down = Core->VolumePhysical;
  if (Core->HeadsetKey == MtkHeadsetUp) Down |= MTK_BUTTON_STATE_VOLUME_UP;
  if (Core->HeadsetKey == MtkHeadsetDown) Down |= MTK_BUTTON_STATE_VOLUME_DOWN;
  Core->VolumeSuppressed &= Down;
  Down &= (uint8_t)~Core->VolumeSuppressed;
  MtkButtonsApplyVolume(Core, MtkButtonsHoldLimit(Core, Down, NowMs), NowMs);
}

static void MtkButtonsForgetHeadset(MTK_BUTTONS_CORE *Core) {
  Core->HeadsetArmed = 0;
  Core->HeadsetCandidate = Core->HeadsetKey = MtkHeadsetNone;
  Core->HeadsetSinceMs = 0;
}

MTK_BUTTONS_CORE_STATUS MtkButtonsCoreSampleHeadset(
  MTK_BUTTONS_CORE *Core, const MTK_HEADSET_SAMPLE *Sample, uint32_t NowMs) {
  if (!MtkButtonsCoreValid(Core) || !Sample) return MtkButtonsCoreInvalid;
  if (!Core->VolumeBaselineValid) return MtkButtonsCoreNotReady;
  if (Sample->Attached != 1 || Sample->PendingDetach || Sample->Ab > 1) {
    MtkButtonsForgetHeadset(Core);
  } else if (Sample->Ab == 1) {
    MtkButtonsForgetHeadset(Core);
    Core->HeadsetArmed = 1;
  } else if (Sample->VoltageValid != 1 || Sample->Millivolts < 0 || Sample->Millivolts >= 400) {
    MtkButtonsForgetHeadset(Core);
  } else if (Core->HeadsetArmed) {
    uint8_t Key = Sample->Millivolts < 80 ? MtkHeadsetPlayPause :
                  Sample->Millivolts < 220 ? MtkHeadsetUp : MtkHeadsetDown;
    if (Core->HeadsetCandidate == MtkHeadsetNone) {
      Core->HeadsetCandidate = Key;
      Core->HeadsetSinceMs = NowMs;
    } else if (Core->HeadsetCandidate != Key ||
               (uint32_t)(NowMs - Core->HeadsetSinceMs) >= MTK_BUTTON_VOLUME_HOLD_LIMIT_MS) {
      /* Do not switch keys on voltage drift within a single press. */
      MtkButtonsForgetHeadset(Core);
    } else if (NowMs - Core->HeadsetSinceMs >= 10U) {
      Core->HeadsetKey = Key;
    }
  }
  MtkButtonsMergeVolume(Core, NowMs);
  return MtkButtonsCoreSuccess;
}

MTK_BUTTONS_CORE_STATUS MtkButtonsCoreSampleVolume(
  MTK_BUTTONS_CORE *Core,
  const MTK_BUTTON_KPD_SAMPLE *Sample,
  uint32_t NowMs) {
  uint8_t Physical = 0, Changed;

  if (!MtkButtonsCoreValid(Core) || Sample == 0) {
    return MtkButtonsCoreInvalid;
  }
  if (!MtkButtonsCoreDecodeKpd(Sample, &Physical)) {
    ++Core->InvalidKpdSamples;
    return MtkButtonsCoreNotReady;
  }
  if (!Core->VolumeBaselineValid) {
    Core->VolumeBaselineValid = 1;
    Core->VolumePhysical = Physical;
    Core->VolumeSuppressed = Physical;
    if (Physical & MTK_BUTTON_STATE_VOLUME_UP) ++Core->SuppressedAtBaseline;
    if (Physical & MTK_BUTTON_STATE_VOLUME_DOWN) ++Core->SuppressedAtBaseline;
    MtkButtonsApplyVolume(Core, 0, NowMs);
    if (Core->VolumeDelivered != Core->VolumeWanted) {
      Core->ResyncPending = 1;
    }
    return MtkButtonsCoreSuccess;
  }

  Changed = (uint8_t)(Physical ^ Core->VolumePhysical);
  if (Changed & MTK_BUTTON_STATE_VOLUME_UP) {
    if (Physical & MTK_BUTTON_STATE_VOLUME_UP) ++Core->Presses[MTK_BUTTON_KEY_VOLUME_UP];
    else ++Core->Releases[MTK_BUTTON_KEY_VOLUME_UP];
  }
  if (Changed & MTK_BUTTON_STATE_VOLUME_DOWN) {
    if (Physical & MTK_BUTTON_STATE_VOLUME_DOWN) ++Core->Presses[MTK_BUTTON_KEY_VOLUME_DOWN];
    else ++Core->Releases[MTK_BUTTON_KEY_VOLUME_DOWN];
  }
  Core->VolumePhysical = Physical;
  if (Core->HeadsetCandidate && MtkButtonsHeldTooLong(NowMs, Core->HeadsetSinceMs))
    MtkButtonsForgetHeadset(Core);
  MtkButtonsMergeVolume(Core, NowMs);
  return MtkButtonsCoreSuccess;
}

void MtkButtonsCoreCheckHoldLimit(MTK_BUTTONS_CORE *Core, uint32_t NowMs) {
  uint8_t Wanted;
  if (!MtkButtonsCoreValid(Core) || !Core->VolumeBaselineValid) {
    return;
  }
  if (Core->HeadsetCandidate && MtkButtonsHeldTooLong(NowMs, Core->HeadsetSinceMs)) {
    MtkButtonsForgetHeadset(Core);
    MtkButtonsMergeVolume(Core, NowMs);
    return;
  }
  Wanted = MtkButtonsHoldLimit(Core, Core->VolumeWanted, NowMs);
  MtkButtonsApplyVolume(Core, Wanted, NowMs);
}

MTK_BUTTONS_CORE_STATUS MtkButtonsCoreSamplePower(
  MTK_BUTTONS_CORE *Core,
  uint16_t TopStatus,
  uint8_t EventMask,
  uint8_t EventsTrusted,
  uint32_t NowMs) {
  uint8_t Physical;
  uint8_t Press = 0;

  if (!MtkButtonsCoreValid(Core) || EventsTrusted > 1 ||
      (EventMask & (uint8_t)~MTK_BUTTON_POWER_EVENT_MASK) != 0) {
    return MtkButtonsCoreInvalid;
  }
  Physical = (uint8_t)((TopStatus & MTK_BUTTON_PMIC_PWRKEY_LEVEL_BIT) == 0);
  if (!Core->PowerBaselineValid) {
    Core->PowerBaselineValid = 1;
    Core->PowerPhysical = Physical;
    Core->PowerSuppressed = Physical;
    if (Physical) ++Core->SuppressedAtBaseline;
    return MtkButtonsCoreSuccess;
  }

  if (Physical && !Core->PowerPhysical) {
    ++Core->Presses[MTK_BUTTON_KEY_POWER];
    Press = 1;
  } else if (!Physical && Core->PowerPhysical) {
    ++Core->Releases[MTK_BUTTON_KEY_POWER];
  } else if (!Physical && !Core->PowerPhysical && EventsTrusted &&
             (EventMask & MTK_BUTTON_POWER_EVENT_PRESSED) != 0) {
    /* Up at both samples, but the PMIC captured a press since the status was
       last cleared: a complete tap between two samples. */
    ++Core->PowerTaps;
    ++Core->Presses[MTK_BUTTON_KEY_POWER];
    ++Core->Releases[MTK_BUTTON_KEY_POWER];
    Press = 1;
  }
  Core->PowerPhysical = Physical;
  Core->PowerSuppressed = (uint8_t)(Core->PowerSuppressed && Physical);
  if (Press && !MtkButtonsEnqueue(Core, MtkButtonPower, 1, 0, NowMs)) {
    ++Core->QueueOverflows;
  }
  return MtkButtonsCoreSuccess;
}

static void MtkButtonsDropStale(MTK_BUTTONS_CORE *Core, uint32_t NowMs) {
  while (Core->Count != 0) {
    MTK_BUTTON_ACTION *Head = &Core->Queue[Core->Head];
    if ((uint32_t)(NowMs - Head->QueuedMs) <= MTK_BUTTON_ACTION_MAX_AGE_MS) {
      return;
    }
    if (MtkButtonsVolumeBit(Head->Button)) {
      Core->StaleDropped += MtkButtonsDropVolume(Core);
      Core->ResyncPending = 1;
    } else {
      MtkButtonsPop(Core);
      ++Core->StaleDropped;
    }
  }
}

static void MtkButtonsQueueResync(MTK_BUTTONS_CORE *Core, uint32_t NowMs) {
  uint8_t Release = (uint8_t)(Core->VolumeDelivered & (uint8_t)~Core->VolumeWanted);
  uint8_t Press = (uint8_t)(Core->VolumeWanted & (uint8_t)~Core->VolumeDelivered);
  int Queued = 1;

  Core->ResyncPending = 0;
  if ((Release | Press) == 0) {
    return;
  }
  ++Core->Resyncs;
  if (Release & MTK_BUTTON_STATE_VOLUME_DOWN)
    Queued &= MtkButtonsEnqueue(Core, MtkButtonVolumeDown, 0, 1, NowMs);
  if (Release & MTK_BUTTON_STATE_VOLUME_UP)
    Queued &= MtkButtonsEnqueue(Core, MtkButtonVolumeUp, 0, 1, NowMs);
  if (Press & MTK_BUTTON_STATE_VOLUME_UP)
    Queued &= MtkButtonsEnqueue(Core, MtkButtonVolumeUp, 1, 1, NowMs);
  if (Press & MTK_BUTTON_STATE_VOLUME_DOWN)
    Queued &= MtkButtonsEnqueue(Core, MtkButtonVolumeDown, 1, 1, NowMs);
  if (!Queued) {
    ++Core->QueueOverflows;
    Core->StaleDropped += MtkButtonsDropVolume(Core);
    Core->ResyncPending = 1;
  }
}

MTK_BUTTONS_CORE_STATUS MtkButtonsCorePeek(MTK_BUTTONS_CORE *Core,
                                           uint32_t NowMs,
                                           MTK_BUTTON_ACTION *Action) {
  if (!MtkButtonsCoreValid(Core) || Action == 0) {
    return MtkButtonsCoreInvalid;
  }
  MtkButtonsDropStale(Core, NowMs);
  if (Core->ResyncPending && !MtkButtonsVolumeQueued(Core)) {
    MtkButtonsQueueResync(Core, NowMs);
  }
  if (Core->Count == 0) {
    return MtkButtonsCoreNotReady;
  }
  *Action = Core->Queue[Core->Head];
  return MtkButtonsCoreSuccess;
}

MTK_BUTTONS_CORE_STATUS MtkButtonsCoreComplete(MTK_BUTTONS_CORE *Core,
                                               const MTK_BUTTON_ACTION *Action,
                                               uint8_t Delivered) {
  const MTK_BUTTON_ACTION *Head;
  uint8_t Bit;

  if (!MtkButtonsCoreValid(Core) || Action == 0 || Delivered > 1) {
    return MtkButtonsCoreInvalid;
  }
  if (Core->Count == 0) {
    return MtkButtonsCoreNotReady;
  }
  Head = &Core->Queue[Core->Head];
  if (Head->Button != Action->Button || Head->Pressed != Action->Pressed ||
      Head->Resync != Action->Resync || Head->QueuedMs != Action->QueuedMs) {
    return MtkButtonsCoreInvalid;
  }
  if (!Delivered) {
    return MtkButtonsCoreSuccess;
  }
  Bit = MtkButtonsVolumeBit(Head->Button);
  if (Bit != 0) {
    /* Every accepted write toggles the inbox state. */
    if (((Core->VolumeDelivered & Bit) != 0) == (Head->Pressed != 0)) {
      Core->ResyncPending = 1;
    }
    Core->VolumeDelivered ^= Bit;
  }
  ++Core->Delivered[MtkButtonsKeyIndex(Head->Button)];
  MtkButtonsPop(Core);
  return MtkButtonsCoreSuccess;
}

MTK_BUTTONS_CORE_STATUS MtkButtonsCoreQueueReleaseAll(MTK_BUTTONS_CORE *Core,
                                                      uint32_t NowMs,
                                                      uint32_t *Dropped) {
  uint32_t Count;
  if (!MtkButtonsCoreValid(Core)) {
    return MtkButtonsCoreInvalid;
  }
  Count = Core->Count;
  MtkButtonsZero(Core->Queue, (uint32_t)sizeof(Core->Queue));
  Core->Head = 0;
  Core->Count = 0;
  Core->StaleDropped += Count;
  if (Dropped != 0) {
    *Dropped = Count;
  }
  MtkButtonsForgetHeadset(Core);
  Core->ResyncPending = 0;
  Core->VolumeWanted = 0;
  if (Core->VolumeDelivered & MTK_BUTTON_STATE_VOLUME_DOWN)
    (void)MtkButtonsEnqueue(Core, MtkButtonVolumeDown, 0, 1, NowMs);
  if (Core->VolumeDelivered & MTK_BUTTON_STATE_VOLUME_UP)
    (void)MtkButtonsEnqueue(Core, MtkButtonVolumeUp, 0, 1, NowMs);
  return MtkButtonsCoreSuccess;
}

MTK_BUTTONS_CORE_STATUS MtkButtonsCoreResetBaseline(MTK_BUTTONS_CORE *Core) {
  if (!MtkButtonsCoreValid(Core)) {
    return MtkButtonsCoreInvalid;
  }
  Core->StaleDropped += Core->Count;
  MtkButtonsZero(Core->Queue, (uint32_t)sizeof(Core->Queue));
  Core->Head = 0;
  Core->Count = 0;
  MtkButtonsForgetHeadset(Core);
  Core->VolumeBaselineValid = 0;
  Core->VolumePhysical = 0;
  Core->VolumeSuppressed = 0;
  Core->VolumeWanted = 0;
  Core->PowerBaselineValid = 0;
  Core->PowerPhysical = 0;
  Core->PowerSuppressed = 0;
  Core->ResyncPending = (uint8_t)(Core->VolumeDelivered != 0);
  return MtkButtonsCoreSuccess;
}
