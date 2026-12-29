/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_SCP_HUB_H
#define MTK_SCP_HUB_H

#include <stddef.h>
#include <stdint.h>

/*
 * Wire format of the stock MT6789 sensor hub (sensorhub.ko and the SCP
 * tinysys firmware), independent of WDF and of the mailbox transport.
 *
 * Mailbox 2 carries the hub: IPI 29 control (out, pin 0, 16 words),
 * IPI 31 notify (out, pin 8, 7 words), IPI 30 control ack (in, pin 13,
 * 2 words), IPI 32 notify (in, pin 14, 7 words). Every header is
 * {seq, type, cmd, length, crc8 over bytes 0..3}; one sequence counter is
 * shared by control and notify frames.
 */

#define MTK_HUB_CONTROL_MAX 64U
#define MTK_HUB_CONTROL_HEADER 8U
#define MTK_HUB_ACK_BYTES 8U
#define MTK_HUB_NOTIFY_BYTES 28U
#define MTK_HUB_LIST_ENTRY_BYTES 40U
#define MTK_HUB_ITEM_BYTES 36U
#define MTK_HUB_RING_HEADER 16U
#define MTK_HUB_TYPE_LIMIT 69U /* Android types 1..68 */

/* Mailbox 2 pins (bit = pin, payload at 8 * pin bytes). */
#define MTK_HUB_PIN_CONTROL 0U
#define MTK_HUB_PIN_NOTIFY_OUT 8U
#define MTK_HUB_PIN_ACK 13U
#define MTK_HUB_PIN_NOTIFY_IN 14U
#define MTK_HUB_PIN_SPEAKER_IN 18U
#define MTK_HUB_MBOX_SET 0x100U
#define MTK_HUB_MBOX_CLR 0x10CU
#define MTK_HUB_MBOX_BYTES 0x110U
/* SCP cfgreg: the mailbox post-callback writes 1 here after every receive. */
#define MTK_HUB_CFG_SPM_CLEAR 0x94U

typedef enum {
    MtkHubDisable = 0,
    MtkHubEnable = 1,
    MtkHubFlush = 2,
    MtkHubCali = 3,
    MtkHubConfig = 4,
    MtkHubSelfTest = 5,
    MtkHubMaskNotify = 8,
    MtkHubUnmaskNotify = 9,
    MtkHubTimeSync = 10,
    MtkHubShareMemory = 11,
} MTK_HUB_COMMAND;

typedef enum {
    MtkHubNotifyData = 0,
    MtkHubNotifyFull = 1,
    MtkHubNotifySuperData = 2,
    MtkHubNotifySuperFull = 3,
    MtkHubNotifyReady = 4,
    MtkHubNotifyList = 5,
    MtkHubNotifyLast = 9,
} MTK_HUB_NOTIFY_COMMAND;

typedef enum {
    MtkHubActionData = 0,
    MtkHubActionFlush = 1,
    MtkHubActionBias = 2,
    MtkHubActionCali = 3,
    MtkHubActionTemp = 4,
    MtkHubActionTest = 5,
    MtkHubActionRaw = 6,
    MtkHubActionLimit = 7,
} MTK_HUB_ACTION;

/* Android sensor types reported by the stock firmware list. */
typedef enum {
    MtkHubAccelerometer = 1,
    MtkHubMagnetometer = 2,
    MtkHubOrientation = 3,
    MtkHubGyroscope = 4,
    MtkHubLight = 5,
    MtkHubProximity = 8,
    MtkHubGravity = 9,
    MtkHubLinearAcceleration = 10,
    MtkHubRotationVector = 11,
    MtkHubMagnetometerUncalibrated = 14,
    MtkHubGameRotationVector = 15,
    MtkHubGyroscopeUncalibrated = 16,
    MtkHubSignificantMotion = 17,
    MtkHubStepDetector = 18,
    MtkHubStepCounter = 19,
    MtkHubGeomagneticRotationVector = 20,
    MtkHubTilt = 22,
    MtkHubWakeGesture = 23,
    MtkHubDeviceOrientation = 27,
    MtkHubAccelerometerUncalibrated = 35,
    /* Shipping T70 Pro SensorListV2 handles. The vendor IDs 55..57
     * differ from some generic hf_sensor_type.h versions. */
    MtkHubGlance = 24,
    MtkHubPickup = 25,
    MtkHubStationary = 29,
    MtkHubMotion = 30,
    MtkHubRgbw = 55,
    MtkHubGyroTemperature = 56,
    MtkHubSar = 57,
    MtkHubBarometer = 6,
    MtkHubHinge = 36,
} MTK_HUB_TYPE;

/* Shared-memory payload types for SHARE_MEMORY and their regions. */
typedef enum {
    MtkHubPayloadData = 0,
    MtkHubPayloadSuper = 1,
    MtkHubPayloadList = 2,
    MtkHubPayloadDebug = 3,
    MtkHubPayloadCustomWrite = 4,
    MtkHubPayloadCustomRead = 5,
    MtkHubPayloadCount = 6,
} MTK_HUB_PAYLOAD;

typedef enum {
    MtkHubOk = 0,
    MtkHubInvalid,
    MtkHubCorrupt,     /* CRC or layout */
    MtkHubStale,       /* sequence does not match the pending frame */
    MtkHubMismatch,    /* type or command does not match */
    MtkHubRefused,     /* firmware returned a negative status */
    MtkHubIdle,        /* nothing pending */
    MtkHubEmpty,
    MtkHubSkip,
} MTK_HUB_STATUS;

typedef struct {
    uint8_t Sequence;      /* last AP sequence across both transmit pins */
    uint8_t Pending;
    uint8_t PendingSequence;
    uint8_t PendingType;
    uint8_t PendingCommand;
} MTK_HUB_LINK;

typedef struct {
    uint8_t Sequence;
    uint8_t Type;
    uint8_t Command;
    int32_t Value[5];
} MTK_HUB_NOTIFY;

typedef struct {
    uint32_t BufferBytes; /* whole items only */
    uint32_t ItemBytes;
    uint32_t Read;
} MTK_HUB_RING;

typedef struct {
    uint8_t Type;
    uint8_t Action;
    uint8_t Accuracy;
    int64_t Timestamp;
    int32_t Value[6];
} MTK_HUB_ITEM;

typedef struct {
    uint32_t Gain[MTK_HUB_TYPE_LIMIT];
    char Name[MTK_HUB_TYPE_LIMIT][16];
    char Vendor[MTK_HUB_TYPE_LIMIT][16];
    uint32_t Count;
    uint32_t Skipped;
    uint32_t ZeroGainMask[3];
} MTK_HUB_LIST;

typedef struct {
    uint8_t PayloadType;
    uint32_t Base;          /* AP physical address of the region, below 4 GiB */
} MTK_HUB_SHARE_ENTRY;

uint8_t MtkHubCrc8(const uint8_t *Bytes, size_t Count);
/* T7SC revision 1 contains an optional boot-time sensor READY acknowledgement. */
#define MTK_HUB_FIRMWARE_STATUS_BYTES 56U
int MtkHubFirmwareReady(const uint8_t *Table, size_t Bytes);

/* Item size of each shared-memory payload type (stock .data table). */
uint32_t MtkHubPayloadItemBytes(MTK_HUB_PAYLOAD Payload);

/*
 * Build a control frame for IPI 29. IPI 29 and 31 use a single sequence.
 * Build each frame on a copy of the link and commit it at the doorbell
 * when posting can fail. A posted frame consumes its number even on timeout.
 * Returns the bytes to copy, rounded up to whole 32-bit words, or 0.
 */
size_t MtkHubBuildControl(MTK_HUB_LINK *Link, uint8_t Type, uint8_t Command,
                          const void *Payload, uint8_t PayloadBytes,
                          uint8_t Frame[MTK_HUB_CONTROL_MAX]);

/* Notify frame for IPI 31 (READY, LIST); Values may be NULL. */
size_t MtkHubBuildNotify(MTK_HUB_LINK *Link, uint8_t Type, uint8_t Command,
                         const int32_t *Values, uint8_t Frame[MTK_HUB_NOTIFY_BYTES]);

/* Check an IPI 30 ack against the pending control frame. On Ok or Refused
 * the frame is no longer pending; FirmwareStatus receives the int8 result. */
MTK_HUB_STATUS MtkHubAcceptAck(MTK_HUB_LINK *Link, const uint8_t Ack[MTK_HUB_ACK_BYTES],
                               int *FirmwareStatus);

void MtkHubCancelPending(MTK_HUB_LINK *Link);

/* Parse an IPI 32 notify. Byte 3 (length) is not checked, as stock. */
MTK_HUB_STATUS MtkHubParseNotify(const uint8_t Frame[MTK_HUB_NOTIFY_BYTES],
                                 MTK_HUB_NOTIFY *Notify);

/* DATA/FULL notify fields: ring write position, SCP time, arch counter. */
uint32_t MtkHubNotifyWritePosition(const MTK_HUB_NOTIFY *Notify);
int64_t MtkHubNotifyScpTime(const MTK_HUB_NOTIFY *Notify);
uint64_t MtkHubNotifyCounter(const MTK_HUB_NOTIFY *Notify);

/* Payloads. */
uint8_t MtkHubEnablePayload(uint8_t Payload[16], uint64_t PeriodNs, uint64_t LatencyNs);
/* Stock sensorhub sensor_comm_timesync, encoded as little-endian words. */
#define MTK_HUB_TIME_SYNC_BYTES 48U
typedef struct {
    uint64_t BootNs;
    uint64_t Counter;
    uint64_t SchedulerNs;
    uint32_t Microsecond;
    uint32_t Second;
    uint32_t Minute;
    uint32_t Hour;
    uint32_t Day;
    uint32_t Month;
} MTK_HUB_TIME_SYNC;

uint8_t MtkHubTimeSyncPayload(uint8_t Payload[MTK_HUB_TIME_SYNC_BYTES], const MTK_HUB_TIME_SYNC *Time);
uint8_t MtkHubSharePayload(uint8_t Payload[36], const MTK_HUB_SHARE_ENTRY *Entries,
                           unsigned Count);

/* Calibration blob carried by CONFIG: bias, cali and temperature parts. */
typedef struct {
    uint8_t BiasBytes;
    uint8_t CaliBytes;
    uint8_t TempBytes;
} MTK_HUB_CONFIG_LAYOUT;

int MtkHubConfigLayout(uint8_t Type, MTK_HUB_CONFIG_LAYOUT *Layout);
/* Merge a BIAS/CALI/TEMP item into the blob; returns 1 if it changed. */
int MtkHubConfigUpdate(uint8_t Type, const MTK_HUB_ITEM *Item, uint8_t *Blob, size_t BlobBytes);

/* Ring handling: header written by the AP, read position kept locally. */
int MtkHubRingInit(MTK_HUB_RING *Ring, uint32_t RegionBytes, uint32_t ItemBytes,
                   uint8_t Header[MTK_HUB_RING_HEADER]);
/* Contiguous span from the read position towards Write (one wrap at most per
 * call). Returns Ok with Bytes > 0, Empty, or Corrupt for an impossible Write. */
MTK_HUB_STATUS MtkHubRingSpan(const MTK_HUB_RING *Ring, uint32_t Write,
                              uint32_t *Offset, uint32_t *Bytes);
void MtkHubRingAdvance(MTK_HUB_RING *Ring, uint32_t Bytes);
int MtkHubRingHeaderMatches(const MTK_HUB_RING *Ring, const uint8_t Header[MTK_HUB_RING_HEADER]);

/* Decode one 36-byte item; Skip for type > 68 or unknown action. */
MTK_HUB_STATUS MtkHubDecodeItem(const uint8_t Bytes[MTK_HUB_ITEM_BYTES], MTK_HUB_ITEM *Item);

/* Sensor list: entries with type 1..68 and nonzero gain; others skipped. */
void MtkHubListReset(MTK_HUB_LIST *List);
MTK_HUB_STATUS MtkHubListParse(MTK_HUB_LIST *List, const uint8_t *Bytes, size_t ByteCount);
int MtkHubListHas(const MTK_HUB_LIST *List, uint8_t Type);

/* value / gain for Count values; 0 if the type has no gain. */
int MtkHubScale(const MTK_HUB_LIST *List, const MTK_HUB_ITEM *Item, float *Out, unsigned Count);

#endif
