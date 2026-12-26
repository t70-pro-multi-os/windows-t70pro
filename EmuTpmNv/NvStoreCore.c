/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "NvStoreCore.h"

#define RAM_IMAGE(Work)   (Work)
#define FILE_IMAGE(Work)  ((Work) + EMU_TPM_NV_IMAGE_SIZE)
#define SCRATCH(Work)     ((Work) + 2U * EMU_TPM_NV_IMAGE_SIZE)

static int SameAsKnown(const EMU_TPM_NV_KNOWN *Known, const uint8_t *Image)
{
  const EMU_TPM_NV_HEADER *Header = (const EMU_TPM_NV_HEADER *)Image;
  unsigned Index;

  if (Known == NULL || !Known->Valid || Known->Sequence != EmuTpmNvSequence(Image)) {
    return 0;
  }
  for (Index = 0; Index < EMU_TPM_NV_INSTANCE_SIZE; Index++) {
    if (Known->InstanceId[Index] != Header->InstanceId[Index]) {
      return 0;
    }
  }
  return 1;
}

static void Remember(EMU_TPM_NV_KNOWN *Known, const uint8_t *Image)
{
  const EMU_TPM_NV_HEADER *Header = (const EMU_TPM_NV_HEADER *)Image;
  unsigned Index;

  for (Index = 0; Index < EMU_TPM_NV_INSTANCE_SIZE; Index++) {
    Known->InstanceId[Index] = Header->InstanceId[Index];
  }
  Known->Sequence = EmuTpmNvSequence(Image);
  Known->Valid = 1;
}

int EmuTpmNvSyncLoad(const EMU_TPM_NV_SLOTS *Ram, uint8_t *Work, const EMU_TPM_NV_KNOWN *Known,
                     EMU_TPM_NV_SYNC *Sync)
{
  Sync->Result = EmuTpmNvSyncNone;
  Sync->FileSlot = -1;
  Sync->Written = -1;
  Sync->FileSequence = 0;
  Sync->RamSlot = EmuTpmNvSlotsLoad(Ram, RAM_IMAGE(Work), SCRATCH(Work));
  Sync->RamSequence = Sync->RamSlot >= 0 ? EmuTpmNvSequence(RAM_IMAGE(Work)) : 0;
  if (Sync->RamSlot < 0) {
    Sync->Result = EmuTpmNvSyncNoImage;
    return 0;
  }
  if (SameAsKnown(Known, RAM_IMAGE(Work))) {
    Sync->Result = EmuTpmNvSyncCurrent;
    Sync->FileSequence = Sync->RamSequence;
    return 0;
  }
  return 1;
}

void EmuTpmNvSyncSave(const EMU_TPM_NV_SLOTS *Files, uint8_t *Work, EMU_TPM_NV_KNOWN *Known,
                      EMU_TPM_NV_SYNC *Sync)
{
  const uint8_t *Ram = RAM_IMAGE(Work);
  const uint8_t *File = FILE_IMAGE(Work);

  Sync->FileSlot = EmuTpmNvSlotsLoad(Files, FILE_IMAGE(Work), SCRATCH(Work));
  Sync->FileSequence = Sync->FileSlot >= 0 ? EmuTpmNvSequence(File) : 0;
  if (Sync->FileSlot >= 0 && EmuTpmNvSameInstance(File, Ram) && Sync->FileSequence == Sync->RamSequence) {
    Sync->Result = EmuTpmNvSyncCurrent;
  } else if (!EmuTpmNvMayReplace(Sync->FileSlot >= 0 ? File : NULL, Ram)) {
    Sync->Result = EmuTpmNvSyncRefused;
  } else {
    Sync->Written = EmuTpmNvSlotsStore(Files, Ram, Sync->FileSlot);
    Sync->Result = Sync->Written < 0 ? EmuTpmNvSyncIoError : EmuTpmNvSyncSaved;
  }
  if (Sync->Result == EmuTpmNvSyncSaved || Sync->Result == EmuTpmNvSyncCurrent) {
    Remember(Known, Ram);
  }
}
