/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Saving the firmware TPM's NV image from its two RAM slots to two files on
 * the EFI system partition. Portable C: the driver supplies the slot I/O,
 * the host test fakes it. The two-copy rules are those of EmuTpm/NvImage.h.
 */
#ifndef EMU_TPM_NV_STORE_CORE_H_
#define EMU_TPM_NV_STORE_CORE_H_

#include <EmuTpm/NvImage.h>

typedef enum {
  EmuTpmNvSyncNone = 0,   /* nothing done yet */
  EmuTpmNvSyncSaved,      /* the RAM image was written to a file */
  EmuTpmNvSyncCurrent,    /* the files already hold the RAM image */
  EmuTpmNvSyncNoImage,    /* neither RAM slot holds a valid image */
  EmuTpmNvSyncRefused,    /* the files hold another instance or a later image */
  EmuTpmNvSyncIoError     /* opening, writing or flushing a file failed */
} EMU_TPM_NV_SYNC_RESULT;

/* The RAM image whose file work last concluded (saved, current or refused). */
typedef struct {
  int       Valid;
  uint8_t   InstanceId[EMU_TPM_NV_INSTANCE_SIZE];
  uint64_t  Sequence;
} EMU_TPM_NV_KNOWN;

typedef struct {
  EMU_TPM_NV_SYNC_RESULT  Result;
  int                     RamSlot;       /* slot read, -1 when none is valid */
  int                     FileSlot;      /* newest valid file before saving, -1 when none */
  int                     Written;       /* file written, -1 when none */
  uint64_t                RamSequence;
  uint64_t                FileSequence;  /* of FileSlot */
} EMU_TPM_NV_SYNC;

/* Work area for both steps. */
#define EMU_TPM_NV_SYNC_WORK_SIZE  (3U * EMU_TPM_NV_IMAGE_SIZE)

/*
 * Step 1, memory only: load the newest valid RAM slot into Work. Returns 1
 * when the files must be looked at, 0 when Sync->Result is final (no image,
 * or the same image as Known).
 */
int EmuTpmNvSyncLoad(const EMU_TPM_NV_SLOTS *Ram, uint8_t *Work, const EMU_TPM_NV_KNOWN *Known,
                     EMU_TPM_NV_SYNC *Sync);

/*
 * Step 2: compare with the files and save the RAM image into the file that
 * does not hold the newest valid image, unless that would replace another
 * instance or a later image. Updates Known unless the files failed.
 */
void EmuTpmNvSyncSave(const EMU_TPM_NV_SLOTS *Files, uint8_t *Work, EMU_TPM_NV_KNOWN *Known,
                      EMU_TPM_NV_SYNC *Sync);

#endif
