/* SPDX-License-Identifier: GPL-2.0-only */
/* Read-only view of the LK CCCI tag block ("ccci,modem_info(_v2)") with the
 * semantics of the T70 kernel's ccci_util_lib: the tag walk of
 * ccci_util_lib_fo.c:lk_tag_inf_parsing_to_args_table (struct _ccci_tag and
 * _ccci_tag_v2) feeding ccci_util_boot_args.c:mtk_ccci_add_new_args, and the
 * lookups of ccci_util_boot_args.c:mtk_ccci_find_args_val.
 *
 * The caller copies the block out of the firmware-reserved range into normal
 * memory first; the view keeps a pointer to that snapshot and never writes
 * it. Unlike the kernel, which trusts every offset, MtkLkTagsInit checks the
 * whole walk and fails closed. Nothing here allocates. */
#ifndef MTK_LK_CCCI_TAGS_H
#define MTK_LK_CCCI_TAGS_H
#include <stddef.h>
#include <stdint.h>

/* ccci_util_lib_fo.c: MAX_LK_INFO_SIZE, the most the kernel maps. */
#define MTK_LK_TAGS_MAX_BYTES 0x10000U
/* CCCI_TAG_NAME_LEN and CCCI_TAG_NAME_LEN_V2; each header adds
 * data_offset, data_size and next_tag_offset (three u32). */
#define MTK_LK_TAGS_V1_NAME_BYTES 16U
#define MTK_LK_TAGS_V2_NAME_BYTES 64U
#define MTK_LK_TAGS_V1_HEADER_BYTES 28U
#define MTK_LK_TAGS_V2_HEADER_BYTES 76U
/* lk_info version: 1 uses short names, CCCI_LK_INFO_VER_V2 (2) and later
 * long ones; 3 only stops the kernel from zeroing the block afterwards. */
#define MTK_LK_TAGS_MAX_VERSION 3U
/* ccci_util_boot_args.c: ARGS_KEY_VAL_KEY_SIZE. Longer names are dropped by
 * mtk_ccci_add_new_args and can never be found. */
#define MTK_LK_TAGS_KEY_BYTES 36U
/* ARGS_KEY_VAL_MAX_KEY_NUM (73) less the two device-tree keys added before
 * the LK tags. The kernel does not check this bound on the LK path; a block
 * with more distinct keys would overrun its table, so it is rejected. */
#define MTK_LK_TAGS_MAX_KEYS 71U

/* mtk_ccci_find_args_val returns -1 for both; they are told apart here. */
#define MTK_LK_TAGS_NOT_FOUND (-1)
#define MTK_LK_TAGS_TOO_SMALL (-2)

typedef enum {
  MtkLkTagsOk = 0,
  MtkLkTagsInvalid,   /* arguments, size, version or count out of range */
  MtkLkTagsMalformed, /* header, name, data or next offset outside the block */
  MtkLkTagsTooMany    /* more than MTK_LK_TAGS_MAX_KEYS accepted keys */
} MTK_LK_TAGS_STATUS;

typedef struct {
  uint32_t NameOffset; /* NUL-terminated name inside the block */
  uint32_t NameBytes;  /* strlen + 1, at most MTK_LK_TAGS_KEY_BYTES */
  uint32_t DataOffset;
  uint32_t DataBytes;
} MTK_LK_TAG_ENTRY;

typedef struct {
  const uint8_t *Block; /* NULL until MtkLkTagsInit succeeds */
  uint32_t BlockBytes;
  uint32_t TagVersion;
  uint32_t TagCount;
  uint32_t EntryCount;        /* keys a lookup can find */
  uint32_t SkippedLongNames;  /* strlen + 1 > MTK_LK_TAGS_KEY_BYTES */
  uint32_t SkippedDuplicates; /* repeated or device-tree keys; first wins */
  MTK_LK_TAG_ENTRY Entries[MTK_LK_TAGS_MAX_KEYS];
} MTK_LK_TAGS;

/* Block: BlockBytes (1..MTK_LK_TAGS_MAX_BYTES) of the tag area, read from
 * the lk_info "size" field. TagVersion and TagCount come from the same
 * property (v1 property: version 1). Tag i+1 starts at tag i's
 * next_tag_offset, which must point forward; the last one is not followed,
 * as in the kernel. The names "ap_platform" and "md_generation" are taken by
 * device-tree values before the LK tags are added, so LK tags of those names
 * are skipped like duplicates. On any failure the view is left empty. */
MTK_LK_TAGS_STATUS MtkLkTagsInit(MTK_LK_TAGS *View, const void *Block,
                                 uint32_t BlockBytes, uint32_t TagVersion,
                                 uint32_t TagCount);

/* mtk_ccci_find_args_val: the value's size when found; Out == NULL only
 * reports the size; a value larger than OutCapacity is not copied
 * (MTK_LK_TAGS_TOO_SMALL). DataBytes, if given, receives the size whenever
 * the key exists. Callers compare the result with the size they expect. */
int32_t MtkLkTagsFind(const MTK_LK_TAGS *View, const char *Name, void *Out,
                      uint32_t OutCapacity, uint32_t *DataBytes);

/* The value in place inside the snapshot (read-only), or NULL when absent;
 * DataBytes receives its size. */
const void *MtkLkTagsData(const MTK_LK_TAGS *View, const char *Name, uint32_t *DataBytes);

/* Exact-size lookup: 1 copied, 0 absent, -1 present with another size
 * (nothing copied). */
int MtkLkTagsGetExact(const MTK_LK_TAGS *View, const char *Name, void *Out,
                      uint32_t Bytes);

#endif
