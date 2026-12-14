/* SPDX-License-Identifier: GPL-2.0-only */
#include "DpmaifResources.h"
#include <stdio.h>
#include <string.h>

static unsigned Checks, Failure;
#define CHECK(X) do { ++Checks; if (!(X) && !Failure) Failure = __LINE__; } while (0)

static MTK_DPMAIF_RESOURCE Resources[6] = {
  {MtkDpmaifResourceMemory, 0x10014000, 0x1000, 0, 0, 0},
  {MtkDpmaifResourceMemory, 0x1022D000, 0x1000, 0, 0, 0},
  {MtkDpmaifResourceMemory, 0x1022C000, 0x1000, 0, 0, 0},
  {MtkDpmaifResourceMemory, 0x1022E000, 0x1000, 0, 0, 0},
  {MtkDpmaifResourceInterrupt, 273, 0, 1, 1, 0},
  {MtkDpmaifResourceMemory, 0x43F7F180, 0x40, 0, 0, 0}
};

static void TestExactResourceMap(void)
{
  MTK_DPMAIF_RESOURCE_MAP Map;
  MTK_DPMAIF_RESOURCE Before;

  memset(&Map, 0xa5, sizeof(Map));
  CHECK(MtkDpmaifMapResources(Resources, 6, &Map) ==
        MtkDpmaifResourceSuccess);
  CHECK(Map.AoUlBase == 0x10014000 && Map.PdUlBase == 0x1022D000 &&
        Map.PdMdMiscBase == 0x1022C000 && Map.PdSramBase == 0x1022E000 &&
        Map.CcciHandoffBase == 0x43F7F180 && Map.CcciHandoffLength == 0x40 &&
        Map.Interrupt == 273);

  Before = Resources[4];
  Resources[4].Shared = 1;
  MTK_DPMAIF_RESOURCE_MAP Original = Map;
  CHECK(MtkDpmaifMapResources(Resources, 6, &Map) ==
        MtkDpmaifResourceMismatch);
  CHECK(memcmp(&Map, &Original, sizeof(Map)) == 0);
  Resources[4] = Before;
}

static void TestRejectsAmbiguousSets(void)
{
  MTK_DPMAIF_RESOURCE_MAP Map, Before;
  MTK_DPMAIF_RESOURCE Changed[6];

  memset(&Map, 0x6d, sizeof(Map));
  Before = Map;
  CHECK(MtkDpmaifMapResources(NULL, 5, &Map) ==
        MtkDpmaifResourceInvalid);
  CHECK(memcmp(&Map, &Before, sizeof(Map)) == 0);
  CHECK(MtkDpmaifMapResources(Resources, 5, &Map) ==
        MtkDpmaifResourceMismatch);
  CHECK(memcmp(&Map, &Before, sizeof(Map)) == 0);

  memcpy(Changed, Resources, sizeof(Changed));
  Changed[1] = Changed[0];
  CHECK(MtkDpmaifMapResources(Changed, 6, &Map) ==
        MtkDpmaifResourceMismatch);
  CHECK(memcmp(&Map, &Before, sizeof(Map)) == 0);

  memcpy(Changed, Resources, sizeof(Changed));
  Changed[0].Length--;
  CHECK(MtkDpmaifMapResources(Changed, 6, &Map) ==
        MtkDpmaifResourceMismatch);
  CHECK(memcmp(&Map, &Before, sizeof(Map)) == 0);

  memcpy(Changed, Resources, sizeof(Changed));
  Changed[4].LevelTriggered = 0;
  CHECK(MtkDpmaifMapResources(Changed, 6, &Map) ==
        MtkDpmaifResourceMismatch);
  memcpy(Changed, Resources, sizeof(Changed));
  Changed[4].ActiveHigh = 0;
  CHECK(MtkDpmaifMapResources(Changed, 6, &Map) ==
        MtkDpmaifResourceMismatch);
  memcpy(Changed, Resources, sizeof(Changed));
  Changed[4].Start = 274;
  CHECK(MtkDpmaifMapResources(Changed, 6, &Map) ==
        MtkDpmaifResourceMismatch);
  CHECK(memcmp(&Map, &Before, sizeof(Map)) == 0);
  memcpy(Changed, Resources, sizeof(Changed));
  Changed[5].Length=0x20U;
  CHECK(MtkDpmaifMapResources(Changed, 6, &Map)==MtkDpmaifResourceMismatch);
  CHECK(memcmp(&Map,&Before,sizeof(Map))==0);
  memcpy(Changed, Resources, sizeof(Changed));
  Changed[5].Start=0x43f7f140U;
  CHECK(MtkDpmaifMapResources(Changed, 6, &Map)==MtkDpmaifResourceMismatch);
  CHECK(memcmp(&Map,&Before,sizeof(Map))==0);
  memcpy(Changed, Resources, sizeof(Changed));
  Changed[5].Shared=1U;
  CHECK(MtkDpmaifMapResources(Changed, 6, &Map)==MtkDpmaifResourceMismatch);
  CHECK(memcmp(&Map,&Before,sizeof(Map))==0);
}

int main(void)
{
  TestExactResourceMap();
  TestRejectsAmbiguousSets();
  if (Failure) {
    fprintf(stderr, "DpmaifResourcesTest failed at line %u after %u checks\n",
            Failure, Checks);
    return (int)Failure;
  }
  printf("DPMAIF ACPI resource map: %u resource and failure checks passed\n",
         Checks);
  return 0;
}
