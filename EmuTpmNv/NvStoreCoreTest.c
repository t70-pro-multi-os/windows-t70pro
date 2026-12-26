/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Host test of NvStoreCore.c: RAM slots and ESP files are byte arrays.
 * Covers saving and alternating files, the unchanged fast path, a torn RAM
 * slot, refusals (other instance, later file image), write failures, and
 * a cut after every write or flush of a save.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "NvStoreCore.h"

#define SIZE EMU_TPM_NV_IMAGE_SIZE

typedef struct {
  uint8_t  Data[2][SIZE];
  size_t   Length[2];     /* file length; RAM slots are always SIZE */
  int      FailWrites;    /* fail every write */
  int      Budget;        /* writes and flushes allowed, -1 unlimited */
  int      Reads;
} STORE;

static int Checks;

#define CHECK(Cond) do { Checks++; if (!(Cond)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #Cond); exit(1); } } while (0)

static int Spend(STORE *Store)
{
  if (Store->Budget == 0) {
    return -1;
  }
  if (Store->Budget > 0) {
    Store->Budget--;
  }
  return 0;
}

static int Read(void *Context, unsigned Slot, uint32_t Offset, void *Buffer, uint32_t Size)
{
  STORE *Store = Context;

  Store->Reads++;
  if (Slot > 1 || Offset + Size > Store->Length[Slot]) {
    return -1;
  }
  memcpy(Buffer, &Store->Data[Slot][Offset], Size);
  return 0;
}

static int Write(void *Context, unsigned Slot, uint32_t Offset, const void *Buffer, uint32_t Size)
{
  STORE *Store = Context;

  if (Slot > 1 || Store->FailWrites || Spend(Store) != 0) {
    return -1;
  }
  memcpy(&Store->Data[Slot][Offset], Buffer, Size);
  if (Offset + Size > Store->Length[Slot]) {
    Store->Length[Slot] = Offset + Size;
  }
  return 0;
}

static int Flush(void *Context, unsigned Slot)
{
  (void)Slot;
  return Spend(Context);
}

static void Image(uint8_t *Out, uint8_t Instance, uint64_t Sequence, uint8_t Fill)
{
  memset(Out, Fill, SIZE);
  memset(((EMU_TPM_NV_HEADER *)Out)->InstanceId, Instance, EMU_TPM_NV_INSTANCE_SIZE);
  EmuTpmNvSeal(Out, Sequence);
}

static void Ram(STORE *Store, unsigned Slot, uint8_t Instance, uint64_t Sequence)
{
  Image(Store->Data[Slot], Instance, Sequence, (uint8_t)(Sequence * 7 + Instance));
  Store->Length[Slot] = SIZE;
}

typedef struct {
  STORE             Ram;
  STORE             Files;
  EMU_TPM_NV_KNOWN  Known;
  uint8_t           Work[EMU_TPM_NV_SYNC_WORK_SIZE];
} WORLD;

static EMU_TPM_NV_SYNC Sync(WORLD *World)
{
  EMU_TPM_NV_SLOTS RamSlots = { &World->Ram, Read, Write, Flush };
  EMU_TPM_NV_SLOTS FileSlots = { &World->Files, Read, Write, Flush };
  EMU_TPM_NV_SYNC Result;

  World->Files.Reads = 0;
  if (EmuTpmNvSyncLoad(&RamSlots, World->Work, &World->Known, &Result)) {
    EmuTpmNvSyncSave(&FileSlots, World->Work, &World->Known, &Result);
  }
  return Result;
}

/* Sequence of the newest valid file image, -1 when none. */
static long long FileNewest(STORE *Files, uint8_t Instance)
{
  long long Best = -1;
  unsigned Slot;

  for (Slot = 0; Slot < 2; Slot++) {
    const uint8_t *Data = Files->Data[Slot];
    if (Files->Length[Slot] == SIZE && EmuTpmNvValid(Data) &&
        ((const EMU_TPM_NV_HEADER *)Data)->InstanceId[0] == Instance &&
        (long long)EmuTpmNvSequence(Data) > Best) {
      Best = (long long)EmuTpmNvSequence(Data);
    }
  }
  return Best;
}

static void SavesAndAlternates(void)
{
  static WORLD World;
  EMU_TPM_NV_SYNC Result;

  memset(&World, 0, sizeof(World));
  World.Files.Budget = -1;
  Result = Sync(&World);
  CHECK(Result.Result == EmuTpmNvSyncNoImage && World.Files.Reads == 0);

  Ram(&World.Ram, 0, 1, 5);
  Result = Sync(&World);
  CHECK(Result.Result == EmuTpmNvSyncSaved && Result.Written == 0 && Result.FileSlot == -1);
  CHECK(FileNewest(&World.Files, 1) == 5);

  Result = Sync(&World);
  CHECK(Result.Result == EmuTpmNvSyncCurrent && World.Files.Reads == 0);

  Ram(&World.Ram, 1, 1, 6);
  Result = Sync(&World);
  CHECK(Result.Result == EmuTpmNvSyncSaved && Result.Written == 1 && Result.RamSlot == 1);
  Ram(&World.Ram, 0, 1, 7);
  Result = Sync(&World);
  CHECK(Result.Result == EmuTpmNvSyncSaved && Result.Written == 0 && Result.FileSequence == 6);
  CHECK(FileNewest(&World.Files, 1) == 7);

  /* The firmware cut the newer RAM slot short: the older one is used. */
  Ram(&World.Ram, 1, 1, 8);
  World.Ram.Data[1][100] ^= 1;
  Result = Sync(&World);
  CHECK(Result.Result == EmuTpmNvSyncCurrent && Result.RamSlot == 0 && Result.RamSequence == 7);

  /* A new helper run (no memory) finds the files current. */
  memset(&World.Known, 0, sizeof(World.Known));
  Result = Sync(&World);
  CHECK(Result.Result == EmuTpmNvSyncCurrent && World.Files.Reads == 2);

  World.Ram.Data[0][0] ^= 1;
  Result = Sync(&World);
  CHECK(Result.Result == EmuTpmNvSyncNoImage);
}

static void Refuses(void)
{
  static WORLD World;
  static uint8_t Before[2][SIZE];
  EMU_TPM_NV_SYNC Result;

  /* The files hold another instance (the firmware could not read them and made a new TPM). */
  memset(&World, 0, sizeof(World));
  World.Files.Budget = -1;
  Image(World.Files.Data[0], 2, 40, 0x11);
  World.Files.Length[0] = SIZE;
  memcpy(Before, World.Files.Data, sizeof(Before));
  Ram(&World.Ram, 0, 1, 1);
  Result = Sync(&World);
  CHECK(Result.Result == EmuTpmNvSyncRefused && memcmp(Before, World.Files.Data, sizeof(Before)) == 0);
  Result = Sync(&World);
  CHECK(Result.Result == EmuTpmNvSyncRefused && World.Files.Reads == 2);
  CHECK(!World.Known.Valid && memcmp(Before, World.Files.Data, sizeof(Before)) == 0);

  /* The files hold a later image of the same instance. */
  memset(&World, 0, sizeof(World));
  World.Files.Budget = -1;
  Image(World.Files.Data[1], 3, 9, 0x22);
  World.Files.Length[1] = SIZE;
  Ram(&World.Ram, 0, 3, 8);
  Result = Sync(&World);
  CHECK(Result.Result == EmuTpmNvSyncRefused && FileNewest(&World.Files, 3) == 9);

  /* A later RAM image is saved next to it. */
  Ram(&World.Ram, 1, 3, 10);
  Result = Sync(&World);
  CHECK(Result.Result == EmuTpmNvSyncSaved && Result.Written == 0 && FileNewest(&World.Files, 3) == 10);
}

static void WriteFailures(void)
{
  static WORLD World;
  EMU_TPM_NV_SYNC Result;

  memset(&World, 0, sizeof(World));
  World.Files.Budget = -1;
  Ram(&World.Ram, 0, 4, 3);
  Result = Sync(&World);
  CHECK(Result.Result == EmuTpmNvSyncSaved);
  Ram(&World.Ram, 1, 4, 4);
  World.Files.FailWrites = 1;
  Result = Sync(&World);
  CHECK(Result.Result == EmuTpmNvSyncIoError && FileNewest(&World.Files, 4) == 3);
  /* Not remembered: the next pass tries again. */
  World.Files.FailWrites = 0;
  Result = Sync(&World);
  CHECK(Result.Result == EmuTpmNvSyncSaved && FileNewest(&World.Files, 4) == 4);
}

/* Cut the save after every write or flush: the files keep the old or the new image. */
static void PowerCuts(void)
{
  static WORLD World;
  int Budget;

  for (Budget = 0; Budget <= 6; Budget++) {
    EMU_TPM_NV_SYNC Result;
    long long Newest;

    memset(&World, 0, sizeof(World));
    World.Files.Budget = -1;
    Ram(&World.Ram, 0, 5, 20);
    CHECK(Sync(&World).Result == EmuTpmNvSyncSaved);
    Ram(&World.Ram, 1, 5, 21);
    CHECK(Sync(&World).Result == EmuTpmNvSyncSaved);
    Ram(&World.Ram, 0, 5, 22);
    World.Files.Budget = Budget;
    Result = Sync(&World);
    Newest = FileNewest(&World.Files, 5);
    CHECK(Newest == 21 || Newest == 22);
    CHECK((Result.Result == EmuTpmNvSyncSaved) == (Budget >= 6));
    CHECK((Newest == 22) == (Budget >= 5));
    /* After the cut, the next pass completes the save. */
    World.Files.Budget = -1;
    memset(&World.Known, 0, sizeof(World.Known));
    Result = Sync(&World);
    CHECK(FileNewest(&World.Files, 5) == 22);
    CHECK(Result.Result == (Newest == 22 ? EmuTpmNvSyncCurrent : EmuTpmNvSyncSaved));
  }
}

int main(void)
{
  SavesAndAlternates();
  Refuses();
  WriteFailures();
  PowerCuts();
  printf("{\"nv_store_core_checks\": %d}\n", Checks);
  return 0;
}
