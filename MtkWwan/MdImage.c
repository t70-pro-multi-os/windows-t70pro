/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "MdImage.h"
#include <string.h>

#define PART_MAGIC 0x58881688U
#define PART_HEADER_BYTES 512U
#define PART_NAME_BYTES 32U
#define PART_LIMIT 64U
#define CHECK_BYTES 1024U /* md_chk_hdr_info_parse */

int MtkMdImageFind(const MTK_MD_IMAGE *Image, const char *Name, uint64_t *Offset, uint32_t *Bytes) {
  uint64_t At = 0;
  for (uint32_t Part = 0; Part < PART_LIMIT; Part++) {
    struct { uint32_t Magic, Bytes; char Name[PART_NAME_BYTES]; } Header;
    if (At + PART_HEADER_BYTES > Image->Bytes || Image->Read(Image->Context, At, &Header, sizeof(Header)) ||
        Header.Magic != PART_MAGIC || Header.Bytes > Image->Bytes - At - PART_HEADER_BYTES)
      return 0;
    At += PART_HEADER_BYTES;
    if (!strncmp(Header.Name, Name, sizeof(Header.Name))) {
      *Offset = At;
      *Bytes = Header.Bytes;
      return 1;
    }
    At = (At + Header.Bytes + 15U) & ~UINT64_C(15);
  }
  return 0;
}

int MtkMdImageMatches(const MTK_MD_IMAGE *Image, const uint8_t *Check, uint32_t CheckBytes) {
  uint8_t Chunk[64];
  uint64_t Rom;
  uint32_t RomBytes;
  if (!CheckBytes || CheckBytes > CHECK_BYTES || !MtkMdImageFind(Image, "md1rom", &Rom, &RomBytes) ||
      RomBytes < CheckBytes)
    return 0;
  Rom += RomBytes - CheckBytes;
  for (uint32_t Done = 0; Done < CheckBytes;) {
    const uint32_t Bytes = CheckBytes - Done < sizeof(Chunk) ? CheckBytes - Done : (uint32_t)sizeof(Chunk);
    if (Image->Read(Image->Context, Rom + Done, Chunk, Bytes) || memcmp(Chunk, Check + Done, Bytes))
      return 0;
    Done += Bytes;
  }
  return 1;
}
