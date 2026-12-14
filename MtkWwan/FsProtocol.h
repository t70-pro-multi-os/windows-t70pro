/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Modem file-server (CCCI FS) wire protocol as the stock ccci_mdinit fsd
 * thread speaks it (stream mode, selected because /sys/kernel/ccci/version
 * starts with '6'; fsd_main 0x1a6f8, slot buffers 0x1a974). Addresses are
 * offsets in the stock vendor/bin/ccci_mdinit. Status of each item: [R] read
 * from code, [I] inferred. No implementation yet; this header records the
 * protocol for FsServer/FsOverlay/Ext4Ro.
 *
 * Request (modem -> AP, channel FS_RX 14; read size 0xd94 = 3456 + 20):
 *   ccci_header (16) | u32 op | u32 argc | argc x {u32 len; data; pad to 4}
 *   data[0] bit 31: more packets follow; bit 30: wakeup flag (logged, cleared)
 *   data[1]: packet length (trusted as the copy length, <= 0x40dc)
 *   channel & 0xffff must be 14; reserved = slot 0..4                  [R 0x1b500]
 *   Reassembly per slot (0x1b55c-0x1b8e4): first packet copied whole;
 *   continuation packets append bytes from +0x14 (header and repeated op
 *   dropped); the final packet appends its payload after +0x14 and its
 *   16-byte header is copied to the slot start (length < 0x15: header only).
 *   Arguments (0x1b8ec): argc <= 6, no zero length, 4 + sum(4 + align4(len))
 *   <= 0x40c8, else reply -2. Stock never checks args against the received
 *   length nor argc per operation.                                       [R]
 * Reply (AP -> modem, channel FS_TX 15; 0x1cb84-0x1d2d4), built in place:
 *   request header with the channel/seq word + 1 (14 -> 15, seq kept),
 *   reserved = slot, data[0] = request data[0] with bit 31 = more;
 *   u32 op | 0xFFFF0000 | u32 argc | args as in the request; total <= 0x40c8.
 *   Payload after the op word <= 3456: one packet, data[1] = total length.
 *   Larger: packets of 20 bytes (header + op word) + chunks <= 3456; non-final
 *   data[1] = 0xd94 with bit 31 set, the last data[1] = rest + 20.        [R]
 * Header failure (0x1cc44): slot > 4, or no request ever completed -> stock
 * force-asserts the modem (CCCI_IOC_FORCE_MD_ASSERT); else reply -2.     [R]
 *
 * Paths (FS_ConvWcsToCs 0x1d5e0): UTF-16LE, low byte kept, '\' -> '/'.
 * "X:" drive letter selects a root (table .data 0x38200, 0x24-byte entries):
 *   Z /mnt/vendor/nvdata/md     X /mnt/vendor/protect_f/md
 *   Y /mnt/vendor/protect_s/md  W /vendor/firmware (opens ignore the name and
 *     open dsp_<s>.bin, s from ioctl 0x80044322, fallback /custom/etc/firmware)
 *   V /mnt/vendor/nvdata/md_cmn U /data/vendor/mdlpm  T /vendor/etc/mdota
 *   S /mnt/vendor/nvcfg         R /vendor/etc/md      Q /data/vendor_de/md
 *   O /mnt/vendor/md_sec
 * Other letters -19; root + path[2:] (no '/' added) >= 4096 -> -49; longer
 * than 4095 chars cut. Open rejects ".." with -16; every other handler only
 * cuts the path after the second dot and continues.                     [R]
 *
 * Handles (table 0x38688): u32 count, entries h = 1..128 at +8 + 0x28*h
 * {u32 in_use; u32 type (1 = find); i64 fd / DIR*; u32 flags; char *path}.
 * Handle ops check, in order: h >= 0x81, count == 0, fd == -1, in_use != 1
 * -> -10. Full table -> -5.                                             [R]
 * errno mapping (FS_ErrorConv 0x18560): ENOENT -9, EACCES -16, EMFILE -5,
 * others -18; malloc failure -1.                                        [R]
 *
 * Operations (jump table 0xc548 base 0x1bc9c; op - 0x1001 <= 0x25, else -2):
 *  0x1001 OPEN(path, flags): default O_RDWR; 0x100 O_RDONLY; 0x10000
 *         O_RDWR|O_CREAT; 0x20000 O_RDWR|O_CREAT|O_TRUNC; 0x10000000
 *         O_NONBLOCK; mode 0660. Returns the handle.
 *  0x1002 SEEK(h, i32 off, whence 0..2 else -2) -> position (int32)
 *  0x1003 READ(h, n): one read(); reply {ret, bytes, data at payload+0x1c}
 *  0x1004 WRITE(h, data, n): one write(); success only if all n (n != 0)
 *         written; reply {ret, written}; no fsync
 *  0x1005 CLOSE(h): find handle -> closedir; file -> fsync if flags &
 *         0x01030000, then close; failure keeps the entry
 *  0x1006 CLOSEALL; 0x1017 SHUTDOWN (CloseAll, reply argc 0)
 *  0x1007 CREATEDIR(path) mkdir 0770 (U: creates /data/vendor/mdlpm first)
 *  0x1008 REMOVEDIR(path) rmdir;  0x100f DELETE(path) unlink
 *  0x1009 GETFILESIZE(h) -> {ret, size32}
 *  0x100a GETFOLDERSIZE(path, flag): clusters (size/csZ + 1 per non-empty
 *         file, recursive) x (flag == 2 ? 1 : cluster size); not a dir -2
 *  0x100b RENAME(old, new) rename(), replaces an existing file
 *  0x100c MOVE(src, dst, flag): bits 1 COPY, 2 KILL, 0x10000 OVERWRITE only;
 *         read-only checks -45; COPY reads/writes whole file (creat 0777)
 *  0x100d COUNT(path, flag): 0x4 files, 0x8 dirs, 0x10 recursive
 *  0x100e GETDISKINFO -> {ret, 0x54 bytes}: statfs of the Z: root only;
 *         +0x30 = 512, +0x34 = f_bsize >> 9, +0x38 = f_blocks, +0x40 = 512
 *  0x1010 GETATTRIBUTES(path): 0x10 dir, 0x01 read-only (mode & 0444 and
 *         not & 0333)
 *  0x1011 OPENHINT = Open(P0, *P1), reply {ret, P2 echoed (8 bytes)}
 *  0x1012 FINDFIRST(pattern, u8 attr, u8 mask, u32 maxlen): split at the
 *         last '/', case-sensitive '*'/'?' match, skips "." and ".."; match
 *         needs (attr & ~a) == 0 and (mask & a) == 0; none -> -6; reply
 *         {ret = handle, 0x34-byte entry, UTF-16 name (2n+2 bytes)}.
 *         Entry: +0x0B attr, +0x0C name fit, +0x0E/+0x16 DOS datetime
 *         (stock: seconds not halved, month = mday & 0xf), +0x1C size.
 *  0x1013 FINDNEXT(h, maxlen): does not skip "."/".."; end -> -6, handle kept
 *  0x1014 FINDCLOSE(h): closes find or file handles
 *  0x1015 LOCKFAT -> 0; 0x1016 UNLOCKALL -> 1; 0x1019 CLEARDISKFLAG -> 0;
 *  0x101c SETDISKFLAG -> 0 (no handlers)
 *  0x1018 XDELETE(path, flag 0x4|0x8|0x10 only): children first; returns the
 *         number deleted (+1 with the top dir when 0x18)
 *  0x101a GETDRIVE(u32, u32, u32), 0x101b GETCLUSTERSIZE(letter) = statfs
 *         f_bsize, -4 outside O..Z or 'P'                    [handlers not read]
 *  0x101d OTP_WRITE(dev, off, data, len); 0x101e OTP_READ(dev, off, len) ->
 *         {ret, data at payload+0x14}; 0x101f OTP_QUERYLEN -> {ret, half};
 *         0x1020 OTP_LOCK -> 0 on UFS. libstorage_otp, user region 0 of the
 *         raw otp partition; MD1 uses the first half; errors 0/-1/-2/-12.
 *  0x1021 RESTORE(path): NVM_RestoreFromBinRegion_OneFile(-1, path); bit 0
 *         of the result -> 0, else -18
 *  0x1022 CMPT_READ, 0x1024 CMPT_WRITE, 0x1026 CMPT_READ_EX: combined
 *         open/getsize/seek/read|write/close steps (opid_map bits 0x01 OPEN,
 *         0x02 GETSIZE, 0x04 SEEK, 0x08 READ, 0x10 CLOSE, 0x20 WRITE) with a
 *         parameter blob in P1; reply arg0 = {u32 done_map, i32 err}
 *  0x1023 BIN_REGION_ACCESS -> -2;  0x1025 GETFILEDETAIL(path) ->
 *         {ret, u64 mtime, u64 atime, u64 ctime}
 * Not analysed: GETDRIVE, FS_Init (0x18600) and the nvram-ready gating, the
 * name of ioctl 0x80044322, and the modem's boot-time request order (needs a
 * device trace).
 *
 * Windows backing: the ext4 partitions nvdata, protect1, protect2, nvcfg and
 * the raw otp/nvram partitions are read only; every write goes to an overlay
 * directory on the Windows volume (copy-up on first write, whiteouts for
 * deletes). Roots with no partition (W R T U Q O) are overlay only. */
#ifndef MTK_FS_PROTOCOL_H
#define MTK_FS_PROTOCOL_H

#define MTK_FS_CHANNEL_RX 14U
#define MTK_FS_CHANNEL_TX 15U
#define MTK_FS_SLOTS 5U
#define MTK_FS_SLOT_BYTES 0x40DCU
#define MTK_FS_MAX_ARGS 6U
#define MTK_FS_ARGS_LIMIT 0x40C8U
#define MTK_FS_PACKET_PAYLOAD 3456U
#define MTK_FS_HEADER_BYTES 20U
#define MTK_FS_MORE 0x80000000U
#define MTK_FS_WAKEUP 0x40000000U
#define MTK_FS_REPLY_OP(op) (0xFFFF0000U | (op))
#define MTK_FS_MAX_HANDLES 128U

enum {
  MtkFsOpOpen = 0x1001, MtkFsOpSeek, MtkFsOpRead, MtkFsOpWrite, MtkFsOpClose,
  MtkFsOpCloseAll, MtkFsOpCreateDir, MtkFsOpRemoveDir, MtkFsOpGetFileSize,
  MtkFsOpGetFolderSize, MtkFsOpRename, MtkFsOpMove, MtkFsOpCount, MtkFsOpGetDiskInfo,
  MtkFsOpDelete, MtkFsOpGetAttributes, MtkFsOpOpenHint, MtkFsOpFindFirst, MtkFsOpFindNext,
  MtkFsOpFindClose, MtkFsOpLockFat, MtkFsOpUnlockAll, MtkFsOpShutdown, MtkFsOpXDelete,
  MtkFsOpClearDiskFlag, MtkFsOpGetDrive, MtkFsOpGetClusterSize, MtkFsOpSetDiskFlag,
  MtkFsOpOtpWrite, MtkFsOpOtpRead, MtkFsOpOtpQueryLength, MtkFsOpOtpLock, MtkFsOpRestore,
  MtkFsOpCmptRead, MtkFsOpBinRegionAccess, MtkFsOpCmptWrite, MtkFsOpGetFileDetail,
  MtkFsOpCmptReadEx
};

#define MTK_FS_OPEN_READ_ONLY 0x100U
#define MTK_FS_OPEN_CREATE 0x10000U
#define MTK_FS_OPEN_CREATE_ALWAYS 0x20000U
#define MTK_FS_OPEN_NONBLOCK 0x10000000U
#define MTK_FS_OPEN_FSYNC_ON_CLOSE 0x01030000U

#define MTK_FS_ATTR_READ_ONLY 0x01U
#define MTK_FS_ATTR_DIR 0x10U

enum {
  MtkFsErrGeneric = -1, MtkFsErrParam = -2, MtkFsErrClusterDrive = -4, MtkFsErrTooManyFiles = -5,
  MtkFsErrNoMoreFiles = -6, MtkFsErrNotFound = -9, MtkFsErrBadHandle = -10, MtkFsErrUnsupported = -12,
  MtkFsErrAccess = -16, MtkFsErrDevice = -18, MtkFsErrDrive = -19, MtkFsErrReadOnly = -45,
  MtkFsErrPathTooLong = -49
};
#endif
