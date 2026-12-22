/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Parts of the md1img partition: a 512-byte header (magic, data size, name)
 * before each part, the next header at the following 16-byte boundary. */
#ifndef MTK_MD_IMAGE_H
#define MTK_MD_IMAGE_H
#include <stdint.h>

typedef struct {
  void *Context;
  /* Nonzero = failed. */
  int (*Read)(void *Context, uint64_t Offset, void *Buffer, uint32_t Bytes);
  uint64_t Bytes;
} MTK_MD_IMAGE;

/* Offset and size of a part; 0 when the image has none. */
int MtkMdImageFind(const MTK_MD_IMAGE *Image, const char *Name, uint64_t *Offset, uint32_t *Bytes);
/* Whether this is the image LK loaded: ccci_util_lib_load_img.c reads the
 * check header from the end of md1rom, and LK passes a copy as md1_chk. */
int MtkMdImageMatches(const MTK_MD_IMAGE *Image, const uint8_t *Check, uint32_t CheckBytes);
#endif
