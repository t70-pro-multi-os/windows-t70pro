/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* md1img part walk and the match against LK's check header. With arguments
 * (md1img file, check header file) the same functions run on a real image. */
#include "../MdImage.h"
#include <stdio.h>
#include <string.h>

static unsigned Checks, Failures;
#define CHECK(x) do { ++Checks; if (!(x)) { ++Failures; \
  fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); } } while (0)

static uint8_t Raw[8192];
static int FailAt = -1;
static int Read(void *Context, uint64_t Offset, void *Buffer, uint32_t Bytes) {
  if (Offset + Bytes > sizeof(Raw) || (FailAt >= 0 && Offset >= (uint64_t)FailAt)) return 1;
  memcpy(Buffer, (uint8_t *)Context + Offset, Bytes);
  return 0;
}
static int ReadFile(void *Context, uint64_t Offset, void *Buffer, uint32_t Bytes) {
  return fseek(Context, (long)Offset, SEEK_SET) || fread(Buffer, 1, Bytes, Context) != Bytes;
}
static uint32_t Add(uint32_t At, const char *Name, uint32_t Bytes, uint8_t Fill) {
  const uint32_t Magic = 0x58881688U;
  memcpy(Raw + At, &Magic, 4); memcpy(Raw + At + 4, &Bytes, 4);
  strncpy((char *)Raw + At + 8, Name, 32);
  memset(Raw + At + 512, Fill, Bytes);
  return (At + 512 + Bytes + 15) & ~15U;
}

int main(int Count, char **Arguments) {
  uint64_t Offset = 0;
  uint32_t Bytes = 0;
  if (Count == 3) {
    static uint8_t Check[1024];
    FILE *File = fopen(Arguments[1], "rb"), *Header = fopen(Arguments[2], "rb");
    const uint32_t HeaderBytes = Header ? (uint32_t)fread(Check, 1, sizeof(Check), Header) : 0;
    MTK_MD_IMAGE Real = {File, ReadFile, 0};
    if (!File || fseek(File, 0, SEEK_END)) return 2;
    Real.Bytes = (uint64_t)ftell(File);
    printf("match %d drdi %d", MtkMdImageMatches(&Real, Check, HeaderBytes),
           MtkMdImageFind(&Real, "md1drdi", &Offset, &Bytes));
    printf(" at %#llx size %#x\n", (unsigned long long)Offset, Bytes);
    return 0;
  }
  const MTK_MD_IMAGE Image = {Raw, Read, sizeof(Raw)};
  uint8_t Check[200];
  uint32_t At = Add(0, "md1rom", 1001, 0x11);
  for (unsigned I = 0; I < sizeof(Check); I++) Check[I] = Raw[512 + 1001 - sizeof(Check) + I] = (uint8_t)(I * 3);
  At = Add(At, "cert1md", 70, 0x22);
  At = Add(At, "md1drdi", 300, 0x33);
  CHECK(MtkMdImageFind(&Image, "md1drdi", &Offset, &Bytes) && Bytes == 300 && Raw[Offset] == 0x33 &&
        Raw[Offset + 299] == 0x33 && !(Offset & 15));
  CHECK(!MtkMdImageFind(&Image, "md1dsp", &Offset, &Bytes) && !MtkMdImageFind(&Image, "md1", &Offset, &Bytes));
  CHECK(MtkMdImageMatches(&Image, Check, sizeof(Check)));
  Check[199] ^= 1;
  CHECK(!MtkMdImageMatches(&Image, Check, sizeof(Check)));
  Check[199] ^= 1;
  CHECK(!MtkMdImageMatches(&Image, Check, 0) && !MtkMdImageMatches(&Image, Raw, 1025));
  /* A size field beyond the partition, a read error, an empty slot. */
  uint32_t Huge = sizeof(Raw);
  memcpy(Raw + 4, &Huge, 4);
  CHECK(!MtkMdImageFind(&Image, "md1rom", &Offset, &Bytes));
  Add(0, "md1rom", 1001, 0x11);
  FailAt = 600;
  CHECK(!MtkMdImageFind(&Image, "md1drdi", &Offset, &Bytes));
  FailAt = -1;
  memset(Raw, 0, sizeof(Raw));
  CHECK(!MtkMdImageFind(&Image, "md1rom", &Offset, &Bytes) && !MtkMdImageMatches(&Image, Check, 100));
  (void)At;
  printf("MdImageTest: %u checks, %u failures\n", Checks, Failures);
  return Failures ? 1 : 0;
}
