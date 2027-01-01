/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_GPT_VIEW_H_
#define MTK_GPT_VIEW_H_
#include <stddef.h>
#include <stdint.h>
/* Windows mounts every GPT basic-data partition. The tablet Android partitions
 * (boot_a, nvram, userdata, ...) are basic data, so WinPE and Windows give
 * them every drive letter and Explorer offers to format them (11-29 device
 * run: 124 volumes, launcher "No free drive letter").
 *
 * The view marks retained Android partitions hidden, without a drive
 * letter, and platform required. It leaves super and userdata's original
 * attributes visible to Setup. The miniport reads and checks the primary
 * GPT before advertising the LU. With a valid layout, super and userdata are
 * the only Android ranges Windows may replace. Every other
 * known Android/firmware range stays protected; an incomplete or invalid GPT
 * remains read-only. On a converted Windows disk the firmware partitions are
 * still protected:
 *  - only the 8-byte attribute field of an entry differs, by one of seven
 *    fixed XOR masks: bits 62/63/0 plus 32 bits in reserved bits 16..47
 *    chosen so the mask, as a polynomial, is a multiple of the CRC-32
 *    polynomial. The entry array CRC in both headers therefore stays valid
 *    wherever the entry sits. Short entry arrays can be extended in the
 *    view to the end of their already allocated blocks, using zero entries;
 *  - every write into the GPT areas has the mask taken off again before it
 *    reaches the device, so a layout Windows writes (Setup, diskpart) keeps
 *    the stored attributes; reordered or added entries do not matter because
 *    the mask is CRC-neutral at any position;
 *  - a primary header Windows writes pointing away from the entries it
 *    wrote with it is pointed back at them (GptView.c FixHeader), so the
 *    preloader, LK and UEFI keep a valid primary table;
 *  - writes that would delete, move or overwrite a firmware partition, or
 *    wipe the table, are refused as write protected
 *    (MtkGptViewWriteAllowed), since the attribute alone does not stop
 *    "delete partition override" (VM 11-30) or Setup.
 * Partitions Windows creates are named "Basic data partition" and stay
 * visible; so do entries with reserved bits 16..47 already in use. */
#define MTK_GPT_ENTRY_BYTES 128U
#define MTK_GPT_MAX_ENTRIES 1024U
#define MTK_GPT_MAX_KEPT 128U

typedef struct {
  uint64_t Lba;          /* first block of the entry array */
  uint32_t Count;        /* entries covered by the header CRC */
  uint32_t Blocks;
  uint32_t Crc;
  uint8_t Known;
} MTK_GPT_ARRAY;

typedef struct {           /* a firmware partition seen in a read */
  uint8_t Id[16];
  uint64_t First, Last;
} MTK_GPT_KEPT;

/* MtkInit records the reason and an LBA, entry index, or entry count. */
typedef enum {
  MtkGptWriteAccepted = 0,
  MtkGptWriteUnverified,
  MtkGptWriteOutsideDisk,
  MtkGptWriteProtectedRange,
  MtkGptWriteBadMbr,
  MtkGptWriteBadHeader,
  MtkGptWriteHeaderLocation,
  MtkGptWriteFirstUsable,
  MtkGptWriteLastUsable,
  MtkGptWriteBadArray,
  MtkGptWriteMissingPartition,
  MtkGptWriteBadExtent,
  MtkGptWriteMovedPartition,
  MtkGptWriteOverlappingPartition,
  MtkGptWritePartialArray
} MTK_GPT_WRITE_REJECT;

typedef struct {
  uint32_t BlockBytes;
  uint8_t PrimaryKnown;
  uint8_t Writable; /* granted only after checking the whole on-disk entry array */
  uint64_t FirstUsable, LastUsable, Alternate;
  MTK_GPT_ARRAY Array[2];   /* primary, backup */
  uint32_t Shown, Restored; /* entries changed by reads and by writes */
  uint32_t HeadersFixed;    /* primary/padded headers fixed for LK/UEFI */
  uint32_t OrigCount, OrigCrc;     /* stock non-block-aligned entry count and CRC */
  uint32_t PaddedCount, PaddedCrc; /* block-aligned entry count (e.g. 61 -> 64) and CRC */
  MTK_GPT_KEPT Kept[MTK_GPT_MAX_KEPT];
  uint32_t KeptCount, Refused;
  MTK_GPT_WRITE_REJECT WriteReject;
  uint32_t WriteRejectDetail;
} MTK_GPT_VIEW;

void MtkGptViewInit(MTK_GPT_VIEW *View, uint32_t BlockBytes);
/* The startup read of the entire primary array, before showing the LU.
 * Return zero and leave writes closed on an incomplete or untrusted layout. */
int MtkGptViewCheckLayout(MTK_GPT_VIEW *View, const uint8_t *Data, size_t Bytes);
/* After a read of Blocks blocks at Lba: notes GPT headers, then masks the
 * Android entries in Data. Returns the entries masked. */
uint32_t MtkGptViewRead(MTK_GPT_VIEW *View, uint64_t Lba, uint32_t Blocks, uint8_t *Data);
/* Nonzero when MtkGptViewRead could note or change anything in a read of
 * Blocks blocks at Lba (a header or a known entry array). The driver reads
 * every other block straight into the caller's pages. */
int MtkGptViewReadTouches(const MTK_GPT_VIEW *View, uint64_t Lba, uint32_t Blocks);
/* Zero when a write would lose or overwrite a firmware partition (GptView.c
 * has the rules); the driver then fails it as write protected. */
int MtkGptViewWriteAllowed(MTK_GPT_VIEW *View, uint64_t Lba, uint32_t Blocks, const uint8_t *Data);
/* The same for the blocks of an UNMAP descriptor, which the device drops:
 * zero when they touch a firmware partition or a GPT area. */
int MtkGptViewUnmapAllowed(MTK_GPT_VIEW *View, uint64_t Lba, uint32_t Blocks);
/* Nonzero when a write of Blocks blocks at Lba touches a GPT area. */
int MtkGptViewWriteTouches(const MTK_GPT_VIEW *View, uint64_t Lba, uint32_t Blocks);
/* Before such a write, on a private copy of the data: takes the masks off,
 * and points a primary header Windows wrote with a wrong entry LBA at the
 * entries it wrote with it (GptView.c FixPrimary). Returns the entries
 * restored. */
uint32_t MtkGptViewWrite(MTK_GPT_VIEW *View, uint64_t Lba, uint32_t Blocks, uint8_t *Data);
uint32_t MtkGptCrc32(const uint8_t *Data, size_t Bytes);
/* The attribute masks, for tests: index + 1 = 1 hidden | 2 no letter | 4 required. */
extern const uint64_t MtkGptViewMask[7];
#endif
