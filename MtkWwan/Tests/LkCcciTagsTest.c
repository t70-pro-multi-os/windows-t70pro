/* SPDX-License-Identifier: GPL-2.0-only */
/* LK CCCI tag walk and lookups against synthetic v1/v2/v3 blocks. */
#include "../LkCcciTags.h"
#include <stddef.h>
#include <stdio.h>
#include <string.h>

static unsigned Checks, Failures;
#define CHECK(x) do { ++Checks; if (!(x)) { ++Failures; \
  fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); } } while (0)

/* ccci_util_lib_fo.c struct _ccci_tag / _ccci_tag_v2. */
struct ccci_tag_v1 { char tag_name[16]; uint32_t data_offset, data_size, next_tag_offset; };
struct ccci_tag_v2 { char tag_name[64]; uint32_t data_offset, data_size, next_tag_offset; };
_Static_assert(sizeof(struct ccci_tag_v1) == MTK_LK_TAGS_V1_HEADER_BYTES, "v1 header");
_Static_assert(sizeof(struct ccci_tag_v2) == MTK_LK_TAGS_V2_HEADER_BYTES, "v2 header");
_Static_assert(offsetof(struct ccci_tag_v2, data_offset) == 64, "v2 data_offset");
_Static_assert(offsetof(struct ccci_tag_v1, next_tag_offset) == 24, "v1 next");

typedef struct {
  uint8_t Data[MTK_LK_TAGS_MAX_BYTES];
  uint32_t Used, Count, NameBytes, Last;
  int HaveLast;
} BUILDER;

static BUILDER B;

static void Put32(uint8_t *P, uint32_t V)
{
  P[0] = (uint8_t)V; P[1] = (uint8_t)(V >> 8); P[2] = (uint8_t)(V >> 16); P[3] = (uint8_t)(V >> 24);
}

static void Start(uint32_t Version)
{
  memset(&B, 0, sizeof(B));
  B.NameBytes = Version >= 2U ? 64U : 16U;
}

/* Header, then the value 8-byte aligned; the previous header points here. */
static uint32_t Add(const char *Name, const void *Value, uint32_t Bytes)
{
  uint32_t Header = B.Used, HeaderBytes = B.NameBytes + 12U;
  uint32_t DataOffset = (Header + HeaderBytes + 7U) & ~7U;
  size_t Length = strlen(Name);
  if (B.HaveLast) Put32(B.Data + B.Last + B.NameBytes + 8U, Header);
  memcpy(B.Data + Header, Name, Length < B.NameBytes ? Length : B.NameBytes);
  Put32(B.Data + Header + B.NameBytes, DataOffset);
  Put32(B.Data + Header + B.NameBytes + 4U, Bytes);
  Put32(B.Data + Header + B.NameBytes + 8U, 0xDEADBEEFU); /* last: never followed */
  if (Bytes) memcpy(B.Data + DataOffset, Value, Bytes);
  B.Used = (DataOffset + Bytes + 7U) & ~7U;
  B.Last = Header;
  B.HaveLast = 1;
  B.Count++;
  return Header;
}

static MTK_LK_TAGS View;

static void BasicLookups(uint32_t Version)
{
  uint32_t A = 0x11223344U, Out = 0U, Size = 0U;
  uint8_t Pair[8] = {1, 2, 3, 4, 5, 6, 7, 8}, Big[16];
  char Name35[36], Name36[37];
  memset(Name35, 'k', 35); Name35[35] = 0;
  memset(Name36, 'l', 36); Name36[36] = 0;

  Start(Version);
  Add("hdr_count", &A, 4U);
  uint32_t PairHeader = Add("pair", Pair, 8U);
  uint32_t PairOffset = (PairHeader + B.NameBytes + 12U + 7U) & ~7U;
  Add("empty", NULL, 0U);
  if (Version >= 2U) {
    Add(Name35, &A, 4U); /* key_size 36: kept */
    Add(Name36, &A, 4U); /* key_size 37: dropped */
  }
  CHECK(MtkLkTagsInit(&View, B.Data, B.Used, Version, B.Count) == MtkLkTagsOk);
  CHECK(View.TagVersion == Version && View.TagCount == B.Count);
  CHECK(View.EntryCount == (Version >= 2U ? 4U : 3U));
  CHECK(View.SkippedLongNames == (Version >= 2U ? 1U : 0U));
  CHECK(MtkLkTagsFind(&View, "hdr_count", &Out, 4U, &Size) == 4 && Out == A && Size == 4U);
  CHECK(MtkLkTagsFind(&View, "pair", NULL, 0U, &Size) == 8 && Size == 8U);
  Size = 0U;
  CHECK(MtkLkTagsFind(&View, "pair", Big, 7U, &Size) == MTK_LK_TAGS_TOO_SMALL && Size == 8U);
  memset(Big, 0, sizeof(Big));
  CHECK(MtkLkTagsFind(&View, "pair", Big, sizeof(Big), NULL) == 8 && memcmp(Big, Pair, 8) == 0 && Big[8] == 0);
  CHECK(MtkLkTagsFind(&View, "empty", Big, 0U, &Size) == 0 && Size == 0U);
  CHECK(MtkLkTagsFind(&View, "hdr_coun", NULL, 0U, NULL) == MTK_LK_TAGS_NOT_FOUND);
  CHECK(MtkLkTagsFind(&View, "hdr_count_", NULL, 0U, NULL) == MTK_LK_TAGS_NOT_FOUND);
  CHECK(MtkLkTagsFind(&View, NULL, NULL, 0U, NULL) == MTK_LK_TAGS_NOT_FOUND);
  CHECK(MtkLkTagsFind(NULL, "pair", NULL, 0U, NULL) == MTK_LK_TAGS_NOT_FOUND);
  CHECK(MtkLkTagsGetExact(&View, "pair", Big, 8U) == 1);
  CHECK(MtkLkTagsGetExact(&View, "pair", Big, 4U) == -1);
  CHECK(MtkLkTagsGetExact(&View, "nothing", Big, 4U) == 0);
  CHECK(MtkLkTagsData(&View, "pair", &Size) == B.Data + PairOffset && Size == sizeof(Pair));
  CHECK(memcmp(MtkLkTagsData(&View, "pair", &Size), Pair, 8) == 0 && Size == 8U);
  CHECK(MtkLkTagsData(&View, "nothing", NULL) == NULL);
  if (Version >= 2U) {
    CHECK(MtkLkTagsFind(&View, Name35, &Out, 4U, NULL) == 4);
    /* mtk_ccci_find_args_val rejects the long key before searching. */
    CHECK(MtkLkTagsFind(&View, Name36, &Out, 4U, NULL) == MTK_LK_TAGS_NOT_FOUND);
  }
}

static void Duplicates(void)
{
  uint32_t First = 1U, Second = 2U, Out = 0U;
  Start(2U);
  Add("smem_layout", &First, 4U);
  Add("md_generation", &Second, 4U); /* the DT value is already in the table */
  Add("ap_platform", &Second, 4U);
  Add("smem_layout", &Second, 4U);
  CHECK(MtkLkTagsInit(&View, B.Data, B.Used, 2U, B.Count) == MtkLkTagsOk);
  CHECK(View.EntryCount == 1U && View.SkippedDuplicates == 3U);
  CHECK(MtkLkTagsFind(&View, "smem_layout", &Out, 4U, NULL) == 4 && Out == First);
  CHECK(MtkLkTagsFind(&View, "md_generation", &Out, 4U, NULL) == MTK_LK_TAGS_NOT_FOUND);
  CHECK(MtkLkTagsFind(&View, "ap_platform", &Out, 4U, NULL) == MTK_LK_TAGS_NOT_FOUND);
}

static void Limits(void)
{
  char Name[16];
  uint32_t Index, Value = 7U;
  Start(1U);
  for (Index = 0U; Index < MTK_LK_TAGS_MAX_KEYS; ++Index) {
    snprintf(Name, sizeof(Name), "k%u", Index);
    Add(Name, &Value, 4U);
  }
  CHECK(MtkLkTagsInit(&View, B.Data, B.Used, 1U, B.Count) == MtkLkTagsOk);
  CHECK(View.EntryCount == MTK_LK_TAGS_MAX_KEYS);
  Add("one_more", &Value, 4U);
  CHECK(MtkLkTagsInit(&View, B.Data, B.Used, 1U, B.Count) == MtkLkTagsTooMany);
  CHECK(View.Block == NULL && View.EntryCount == 0U);
  CHECK(MtkLkTagsFind(&View, "k0", NULL, 0U, NULL) == MTK_LK_TAGS_NOT_FOUND);
  /* Duplicates do not use slots. */
  Start(1U);
  for (Index = 0U; Index < MTK_LK_TAGS_MAX_KEYS + 5U; ++Index) {
    snprintf(Name, sizeof(Name), "k%u", Index % MTK_LK_TAGS_MAX_KEYS);
    Add(Name, &Value, 4U);
  }
  CHECK(MtkLkTagsInit(&View, B.Data, B.Used, 1U, B.Count) == MtkLkTagsOk);
  CHECK(View.SkippedDuplicates == 5U);
}

static void Malformed(void)
{
  uint32_t Value = 5U, Header;
  uint8_t Saved[4];

  CHECK(MtkLkTagsInit(NULL, B.Data, 64U, 1U, 1U) == MtkLkTagsInvalid);
  Start(1U);
  Add("a", &Value, 4U);
  Header = Add("b", &Value, 4U);
  CHECK(MtkLkTagsInit(&View, B.Data, B.Used, 1U, 2U) == MtkLkTagsOk);
  CHECK(MtkLkTagsInit(&View, NULL, B.Used, 1U, 2U) == MtkLkTagsInvalid);
  CHECK(MtkLkTagsInit(&View, B.Data, 0U, 1U, 2U) == MtkLkTagsInvalid);
  CHECK(MtkLkTagsInit(&View, B.Data, MTK_LK_TAGS_MAX_BYTES + 1U, 1U, 2U) == MtkLkTagsInvalid);
  CHECK(MtkLkTagsInit(&View, B.Data, B.Used, 0U, 2U) == MtkLkTagsInvalid);
  CHECK(MtkLkTagsInit(&View, B.Data, B.Used, 4U, 2U) == MtkLkTagsInvalid);
  CHECK(MtkLkTagsInit(&View, B.Data, B.Used, 1U, 0U) == MtkLkTagsInvalid);
  /* More tags than headers fit. */
  CHECK(MtkLkTagsInit(&View, B.Data, 2U * 28U - 1U, 1U, 2U) == MtkLkTagsMalformed);
  /* Same block read with long names: tag 0's next offset points backward
   * into its own 76-byte header. */
  CHECK(MtkLkTagsInit(&View, B.Data, B.Used, 2U, 2U) == MtkLkTagsMalformed);
  /* Next offset backward / beyond the block. */
  Put32(B.Data + 16U + 8U, 4U);
  CHECK(MtkLkTagsInit(&View, B.Data, B.Used, 1U, 2U) == MtkLkTagsMalformed);
  Put32(B.Data + 16U + 8U, B.Used);
  CHECK(MtkLkTagsInit(&View, B.Data, B.Used, 1U, 2U) == MtkLkTagsMalformed);
  Put32(B.Data + 16U + 8U, Header);
  /* A header that runs past the block. */
  Put32(B.Data + 16U + 8U, B.Used - 20U);
  CHECK(MtkLkTagsInit(&View, B.Data, B.Used, 1U, 2U) == MtkLkTagsMalformed);
  Put32(B.Data + 16U + 8U, Header);
  /* Data outside the block, and an overflowing size. */
  memcpy(Saved, B.Data + Header + 16U, 4U);
  Put32(B.Data + Header + 16U, B.Used + 1U);
  CHECK(MtkLkTagsInit(&View, B.Data, B.Used, 1U, 2U) == MtkLkTagsMalformed);
  memcpy(B.Data + Header + 16U, Saved, 4U);
  Put32(B.Data + Header + 20U, 0xFFFFFFF0U);
  CHECK(MtkLkTagsInit(&View, B.Data, B.Used, 1U, 2U) == MtkLkTagsMalformed);
  CHECK(!View.Block && !View.EntryCount);
  Put32(B.Data + Header + 20U, sizeof(Value));
  CHECK(MtkLkTagsInit(&View, B.Data, B.Used, 1U, 2U) == MtkLkTagsOk);
}

int main(void)
{
  for (uint32_t Version = 1; Version <= 3; ++Version) BasicLookups(Version);
  Duplicates();
  Limits();
  Malformed();
  printf("CCCI LK tags: %u checks, %u failures\n", Checks, Failures);
  return Failures != 0;
}
