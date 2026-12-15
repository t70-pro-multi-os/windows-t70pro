/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_MTP_CORE_H
#define MTK_MTP_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* USB PTP containers with MTP browse/transfer operations for one volume.
 * Property lists cover a single object, one level, or the whole store. No
 * property-group queries, subtree recursion beyond one level, property writes,
 * object references, bulk delete or extended USB data lengths. The adapter
 * owns USB descriptors, class requests and pipe reset/drain. */

/* One logical store. In object metadata parent 0 means the storage root.
 * For ListOpen, 0 means all objects and ROOT means immediate root children. */
#define MTK_MTP_STORAGE_ID   UINT32_C(0x00010001)
#define MTK_MTP_ROOT         UINT32_C(0xffffffff)
#define MTK_MTP_MAX_STRING   254U
#define MTK_MTP_IO_BYTES     4096U
/* 0xffffffff is the extended USB data length marker. */
#define MTK_MTP_MAX_FILE     UINT32_C(0xfffffff2)
#define MTK_MTP_FORMAT_FILE  UINT16_C(0x3000)
#define MTK_MTP_FORMAT_FOLDER UINT16_C(0x3001)

typedef enum {
  MtkMtpRcOk = 0x2001,
  MtkMtpRcGeneralError = 0x2002,
  MtkMtpRcSessionNotOpen = 0x2003,
  MtkMtpRcInvalidTransaction = 0x2004,
  MtkMtpRcOperationNotSupported = 0x2005,
  MtkMtpRcParameterNotSupported = 0x2006,
  MtkMtpRcIncompleteTransfer = 0x2007,
  MtkMtpRcInvalidStorage = 0x2008,
  MtkMtpRcInvalidHandle = 0x2009,
  MtkMtpRcDevicePropNotSupported = 0x200a,
  MtkMtpRcInvalidFormat = 0x200b,
  MtkMtpRcStoreFull = 0x200c,
  MtkMtpRcObjectWriteProtected = 0x200d,
  MtkMtpRcStoreReadOnly = 0x200e,
  MtkMtpRcAccessDenied = 0x200f,
  MtkMtpRcPartialDeletion = 0x2012,
  MtkMtpRcStoreNotAvailable = 0x2013,
  MtkMtpRcNoValidObjectInfo = 0x2015,
  MtkMtpRcDeviceBusy = 0x2019,
  MtkMtpRcInvalidParent = 0x201a,
  MtkMtpRcInvalidParameter = 0x201d,
  MtkMtpRcSessionAlreadyOpen = 0x201e,
  MtkMtpRcTransactionCancelled = 0x201f,
  MtkMtpRcDestinationNotSupported = 0x2020,
  MtkMtpRcInvalidObjectProp = 0xa801,
  MtkMtpRcInvalidDataset = 0xa806,
  MtkMtpRcGroupNotSupported = 0xa807,
  MtkMtpRcDepthNotSupported = 0xa808,
  MtkMtpRcObjectTooLarge = 0xa809,
  MtkMtpRcObjectPropNotSupported = 0xa80a
} MTK_MTP_RESPONSE;

/* UTF-16 code units, excluding a terminator. MTP encodes them little-endian. */
typedef struct {
  uint16_t Length;
  uint16_t Text[MTK_MTP_MAX_STRING];
} MTK_MTP_STRING;

typedef struct {
  uint32_t Handle;             /* neither zero nor MTK_MTP_ROOT */
  uint32_t Parent;             /* zero for a root object */
  uint16_t Format;             /* FILE or FOLDER */
  bool ReadOnly;
  uint64_t Size;
  uint8_t PersistentId[16];    /* stable UINT128, least significant byte first */
  MTK_MTP_STRING Name;         /* leaf only */
  MTK_MTP_STRING Created;      /* optional PTP date string */
  MTK_MTP_STRING Modified;     /* optional PTP date string */
} MTK_MTP_OBJECT;

typedef struct {
  uint64_t Capacity, FreeBytes;
  uint32_t FreeObjects;        /* UINT32_MAX when unknown */
  bool ReadOnly;
} MTK_MTP_STORAGE;

typedef struct {
  uint32_t Parent;
  uint16_t Format;
  uint64_t Size;
  MTK_MTP_STRING Name, Created, Modified;
} MTK_MTP_UPLOAD;

/* Callbacks return a response code. Cookies can be zero. Handles are scoped
 * to this store; names are metadata, never a path supplied by the protocol.
 * The adapter confines handle resolution and leaf creation to the exported
 * root, including against reparse points, namespace escapes and aliases.
 *
 * ListOpen snapshots Count objects. ListAt by ordinal returns identical
 * metadata until ListClose, including across the two GetObjectPropList passes.
 * ReadOpen pins a file snapshot and reports its exact length. ReadAt fills
 * exactly Bytes or returns an error. Close is called once after each open.
 *
 * BeginUpload reserves a new handle for the session and creates hidden staging.
 * WriteUpload writes exactly Bytes at Offset, including rewriting a range on a
 * retry of SendObject. CommitUpload publishes atomically and consumes the cookie
 * only on success. Failed writes and commits leave the cookie usable or
 * abortable. AbortUpload consumes all other cookies. Folders and zero-length
 * files commit at SendObjectInfo and have no WriteUpload.
 * Begin/Write/Commit/Abort are optional as a group; Delete is independently
 * optional. Callbacks may not replace an existing object implicitly. Delete
 * receives a specific handle; the store owns any folder traversal and must
 * reject protected descendants or report PartialDeletion if applicable. */
typedef struct {
  void *Context;
  MTK_MTP_RESPONSE (*GetStorage)(void *Context, MTK_MTP_STORAGE *Storage);
  MTK_MTP_RESPONSE (*Lookup)(void *Context, uint32_t Handle, MTK_MTP_OBJECT *Object);
  MTK_MTP_RESPONSE (*ListOpen)(void *Context, uint32_t Parent, uint16_t Format,
                              uint64_t *Cookie, uint32_t *Count);
  MTK_MTP_RESPONSE (*ListAt)(void *Context, uint64_t Cookie, uint32_t Ordinal,
                            MTK_MTP_OBJECT *Object);
  void (*ListClose)(void *Context, uint64_t Cookie);
  MTK_MTP_RESPONSE (*ReadOpen)(void *Context, uint32_t Handle, uint64_t *Cookie, uint64_t *Size);
  MTK_MTP_RESPONSE (*ReadAt)(void *Context, uint64_t Cookie, uint64_t Offset,
                            uint8_t *Data, size_t Bytes);
  void (*ReadClose)(void *Context, uint64_t Cookie);
  MTK_MTP_RESPONSE (*BeginUpload)(void *Context, const MTK_MTP_UPLOAD *Upload,
                                 uint64_t *Cookie, uint32_t *Handle);
  MTK_MTP_RESPONSE (*WriteUpload)(void *Context, uint64_t Cookie, uint64_t Offset,
                                 const uint8_t *Data, size_t Bytes);
  MTK_MTP_RESPONSE (*CommitUpload)(void *Context, uint64_t Cookie);
  void (*AbortUpload)(void *Context, uint64_t Cookie);
  MTK_MTP_RESPONSE (*Delete)(void *Context, uint32_t Handle);
} MTK_MTP_STORE;

/* Identity strings are optional, ASCII and owned by the adapter for the
 * lifetime of Core. Provide a unique stable serial for each device. */
typedef struct {
  const char *Manufacturer, *Model, *DeviceVersion, *Serial;
  const char *FriendlyName, *StorageDescription, *VolumeLabel;
} MTK_MTP_IDENTITY;

typedef struct {
  void *Context;
  /* Synchronous all-or-error EP1 IN. Non-final calls are 4096 bytes and
   * start/continue a logical container. End terminates that container; add
   * the USB ZLP when its last transfer is an exact max-packet multiple.
   * Buffers are borrowed for the call only. */
  bool (*Send)(void *Context, const uint8_t *Data, size_t Bytes, bool End);
  /* Optional nonblocking EP2 event enqueue. False drops the notification. */
  bool (*SendEvent)(void *Context, const uint8_t *Data, size_t Bytes);
  /* Optional thread-safe adapter cancellation flag. Publish the control
   * cancellation here and interrupt blocked transport I/O if needed.
   * The core checks it between streamed reads/writes and before commit. */
  bool (*IsCancelled)(void *Context, uint32_t Transaction);
  /* Optional synchronous publication on the serialized worker. Active starts
   * after accepting a command header, and stays true through its data phase.
   * Active clears after its response completes or after the core drops the
   * transaction. Publish the ID/Active pair atomically for EP0; do not call
   * back into Core from this callback. No notification from Initialize. */
  void (*TransactionChanged)(void *Context, uint32_t Transaction, bool Active);
} MTK_MTP_TRANSPORT;

typedef enum {
  MtkMtpOk,
  MtkMtpInvalid,
  MtkMtpProtocolError,
  MtkMtpTransportError,
  MtkMtpCancelled
} MTK_MTP_RESULT;

/* Caller-owned storage. The fields are private after initialization. */
typedef struct {
  MTK_MTP_STORE Store;
  MTK_MTP_TRANSPORT Transport;
  MTK_MTP_IDENTITY Identity;
  uint64_t UploadCookie, DeviceStatusGeneration;
  uint32_t PendingHandle, PendingSize, UploadWritten;
  uint32_t Session, Transaction, Params[5], Remaining, BodyBytes, Used;
  uint16_t Operation, DiscardResponse;
  uint8_t Header[12], Command[20], Buffer[MTK_MTP_IO_BYTES];
  uint8_t HeaderUsed, Kind, ParamCount, AwaitingData, InputMode;
  bool Initialized, UploadPending, EmptyUpload, Faulted, Active, CancelStatusPending;
} MTK_MTP_CORE;

/* Calls on a Core (including Reset/Cancel/status) are serialized by its
 * adapter. Reset before destroying the store or releasing its callbacks. */
MTK_MTP_RESULT MtkMtpCoreInitialize(MTK_MTP_CORE *Core, const MTK_MTP_STORE *Store,
                                   const MTK_MTP_TRANSPORT *Transport,
                                   const MTK_MTP_IDENTITY *Identity);

/* Production UFX entry. Pass each successful EP1 OUT read completion once,
 * in order, with the actual byte count from a MTK_MTP_IO_BYTES (4096-byte)
 * request. Less than the request, including zero, seals the USB transfer.
 * A full read that completes a phase waits for the separate terminating ZLP.
 * A first short DATA transfer containing exactly the 12-byte header and
 * declaring a nonempty payload is accepted as the Appendix H split header.
 * The next transfer then carries the entire declared payload. A 12-byte
 * DATA container declaring zero payload is complete on its own.
 * Framing/transport errors require resetting the pipes and Core. */
MTK_MTP_RESULT MtkMtpCoreFeedUsbOut(MTK_MTP_CORE *Core, const uint8_t *Data, size_t Bytes);

/* Byte-stream entry for tests or a transport with its own phase framing.
 * Feed arbitrary fragments and coalesced containers. A zero-byte fragment
 * is a no-op. Pick one entry per Core between Reset calls. */
MTK_MTP_RESULT MtkMtpCoreFeed(MTK_MTP_CORE *Core, const uint8_t *Data, size_t Bytes);

/* After stopping/draining the cancelled transaction's pipe traffic, Cancel
 * drops its pending bytes/staging and preserves the session. A stale ID is
 * ignored. Reset drops all staging, partial packets and the session. */
bool MtkMtpCoreCancel(MTK_MTP_CORE *Core, uint32_t Transaction);
void MtkMtpCoreReset(MTK_MTP_CORE *Core);

/* USB GetDeviceStatus: snapshot four bytes (length and response code) without
 * consuming anything. A nonzero return identifies this cancellation latch.
 * Calls are serialized with Feed/Reset/Cancel. EP0 can serve DeviceBusy while
 * the worker is in flight. Out and the token may outlive the serialized call. */
uint64_t MtkMtpCorePeekDeviceStatus(const MTK_MTP_CORE *Core, uint8_t Out[4]);

/* After the full EP0 control transfer succeeds, acknowledge its token under
 * the same serialization. True means that exact latch was cleared. Leave
 * the latch pending on failed or aborted control transfers. Reset invalidates
 * outstanding tokens and newer cancellations supersede earlier tokens. */
bool MtkMtpCoreAcknowledgeDeviceStatus(MTK_MTP_CORE *Core, uint64_t Token);

/* Compatibility read without a token. This also leaves the latch pending. */
void MtkMtpCoreDeviceStatus(MTK_MTP_CORE *Core, uint8_t Out[4]);

#endif
