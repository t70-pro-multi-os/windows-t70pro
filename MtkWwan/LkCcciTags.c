/* SPDX-License-Identifier: GPL-2.0-only */
/* LK CCCI tag view; see LkCcciTags.h. */
#include "LkCcciTags.h"
#include <string.h>

static uint32_t Le32(const uint8_t *P)
{
  return (uint32_t)P[0] | ((uint32_t)P[1] << 8) | ((uint32_t)P[2] << 16) |
      ((uint32_t)P[3] << 24);
}

/* ccci_util_boot_args.c:mtk_ccci_args_key_val_init adds these from the
 * mddriver node before lk_tag_inf_parsing_to_args_table runs. */
static const char *const DeviceTreeKeys[] = {"ap_platform", "md_generation"};

static int SameKey(const MTK_LK_TAGS *View, const MTK_LK_TAG_ENTRY *Entry,
                   const char *Name, uint32_t NameBytes)
{
  /* is_key_exist: equal key_size, then strncmp over key_size. */
  return Entry->NameBytes == NameBytes &&
      memcmp(View->Block + Entry->NameOffset, Name, NameBytes) == 0;
}

MTK_LK_TAGS_STATUS MtkLkTagsInit(MTK_LK_TAGS *View, const void *Block,
                                 uint32_t BlockBytes, uint32_t TagVersion,
                                 uint32_t TagCount)
{
  const uint8_t *Bytes = (const uint8_t *)Block;
  uint32_t NameBytes, HeaderBytes, Cursor = 0U, Index;
  MTK_LK_TAGS_STATUS Status = MtkLkTagsOk;

  if (View == NULL) return MtkLkTagsInvalid;
  memset(View, 0, sizeof(*View));
  if (Bytes == NULL || BlockBytes == 0U || BlockBytes > MTK_LK_TAGS_MAX_BYTES ||
      TagVersion == 0U || TagVersion > MTK_LK_TAGS_MAX_VERSION || TagCount == 0U)
    return MtkLkTagsInvalid;
  /* lk_tag_inf_parsing_to_args_table: s_g_lk_info_tag_version >=
   * CCCI_LK_INFO_VER_V2 selects struct _ccci_tag_v2. */
  NameBytes = TagVersion >= 2U ? MTK_LK_TAGS_V2_NAME_BYTES : MTK_LK_TAGS_V1_NAME_BYTES;
  HeaderBytes = NameBytes + 12U;
  if (TagCount > BlockBytes / HeaderBytes) return MtkLkTagsMalformed;

  View->Block = Bytes;
  View->BlockBytes = BlockBytes;
  View->TagVersion = TagVersion;
  View->TagCount = TagCount;
  for (Index = 0U; Index < TagCount; ++Index) {
    const uint8_t *Tag;
    const uint8_t *Nul;
    uint32_t KeyBytes, DataOffset, DataBytes, NextOffset, Entry;
    int Skip = 0;

    if (Cursor > BlockBytes || HeaderBytes > BlockBytes - Cursor) {
      Status = MtkLkTagsMalformed;
      break;
    }
    Tag = Bytes + Cursor;
    /* scnprintf(tag_name, 64, "%s", ...) reads up to the NUL; an
     * unterminated name would run into the offsets. */
    Nul = (const uint8_t *)memchr(Tag, 0, NameBytes);
    if (Nul == NULL) {
      Status = MtkLkTagsMalformed;
      break;
    }
    KeyBytes = (uint32_t)(Nul - Tag) + 1U;
    DataOffset = Le32(Tag + NameBytes);
    DataBytes = Le32(Tag + NameBytes + 4U);
    NextOffset = Le32(Tag + NameBytes + 8U);
    /* The kernel stores base + data_offset without checking it. */
    if (DataOffset > BlockBytes || DataBytes > BlockBytes - DataOffset) {
      Status = MtkLkTagsMalformed;
      break;
    }
    if (KeyBytes > MTK_LK_TAGS_KEY_BYTES) {
      View->SkippedLongNames++;
      Skip = 1;
    }
    for (Entry = 0U; !Skip && Entry < sizeof(DeviceTreeKeys) / sizeof(DeviceTreeKeys[0]); ++Entry)
      if (strlen(DeviceTreeKeys[Entry]) + 1U == KeyBytes &&
          memcmp(DeviceTreeKeys[Entry], Tag, KeyBytes) == 0) {
        View->SkippedDuplicates++;
        Skip = 1;
      }
    for (Entry = 0U; !Skip && Entry < View->EntryCount; ++Entry)
      if (SameKey(View, &View->Entries[Entry], (const char *)Tag, KeyBytes)) {
        View->SkippedDuplicates++;
        Skip = 1;
      }
    if (!Skip) {
      if (View->EntryCount == MTK_LK_TAGS_MAX_KEYS) {
        Status = MtkLkTagsTooMany;
        break;
      }
      View->Entries[View->EntryCount].NameOffset = Cursor;
      View->Entries[View->EntryCount].NameBytes = KeyBytes;
      View->Entries[View->EntryCount].DataOffset = DataOffset;
      View->Entries[View->EntryCount].DataBytes = DataBytes;
      View->EntryCount++;
    }
    if (Index + 1U < TagCount) {
      /* curr = base + next_tag_offset; only forward steps that leave room
       * for at least the next header's first byte are accepted. */
      if (NextOffset < Cursor + HeaderBytes || NextOffset >= BlockBytes) {
        Status = MtkLkTagsMalformed;
        break;
      }
      Cursor = NextOffset;
    }
  }
  if (Status != MtkLkTagsOk) memset(View, 0, sizeof(*View));
  return Status;
}

static const MTK_LK_TAG_ENTRY *Lookup(const MTK_LK_TAGS *View, const char *Name)
{
  size_t Length;
  uint32_t Entry;

  if (View == NULL || View->Block == NULL || Name == NULL) return NULL;
  /* mtk_ccci_find_args_val rejects keys longer than ARGS_KEY_VAL_KEY_SIZE. */
  Length = strlen(Name);
  if (Length + 1U > MTK_LK_TAGS_KEY_BYTES) return NULL;
  for (Entry = 0U; Entry < View->EntryCount; ++Entry)
    if (SameKey(View, &View->Entries[Entry], Name, (uint32_t)Length + 1U))
      return &View->Entries[Entry];
  return NULL;
}

int32_t MtkLkTagsFind(const MTK_LK_TAGS *View, const char *Name, void *Out,
                      uint32_t OutCapacity, uint32_t *DataBytes)
{
  const MTK_LK_TAG_ENTRY *Tag = Lookup(View, Name);

  if (Tag == NULL) return MTK_LK_TAGS_NOT_FOUND;
  if (DataBytes != NULL) *DataBytes = Tag->DataBytes;
  if (Out == NULL) return (int32_t)Tag->DataBytes;
  if (OutCapacity < Tag->DataBytes) return MTK_LK_TAGS_TOO_SMALL;
  if (Tag->DataBytes != 0U) memcpy(Out, View->Block + Tag->DataOffset, Tag->DataBytes);
  return (int32_t)Tag->DataBytes;
}

const void *MtkLkTagsData(const MTK_LK_TAGS *View, const char *Name, uint32_t *DataBytes)
{
  const MTK_LK_TAG_ENTRY *Tag = Lookup(View, Name);

  if (Tag == NULL) return NULL;
  if (DataBytes != NULL) *DataBytes = Tag->DataBytes;
  return View->Block + Tag->DataOffset;
}

int MtkLkTagsGetExact(const MTK_LK_TAGS *View, const char *Name, void *Out,
                      uint32_t Bytes)
{
  uint32_t Size = 0U;
  if (MtkLkTagsFind(View, Name, NULL, 0U, &Size) < 0) return 0;
  if (Size != Bytes || Out == NULL) return -1;
  return MtkLkTagsFind(View, Name, Out, Bytes, NULL) == (int32_t)Bytes ? 1 : -1;
}
