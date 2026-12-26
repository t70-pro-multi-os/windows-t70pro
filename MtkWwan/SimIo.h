/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_SIM_IO_H
#define MTK_SIM_IO_H
#include "MdmPhone.h"
#include "VoiceIo.h"
/* Slots are zero-based everywhere below. A change of SIM or data mapping
 * invalidates earlier requests. Never cache a subscriber identity in this ABI. */
#define SIM_IO_VERSION 1U
#define SIM_COUNT 2U
#define SIM_UNKNOWN 0U
#define SIM_EMPTY 1U
#define SIM_LOCKED 2U
#define SIM_READY 3U
#define SIM_ERROR 4U
#define SIM_DUAL 1U       /* independent control paths established */
#define SIM_SWITCHING 2U  /* data change in progress */
#define SIM_CONNECTED 4U  /* disconnect WWAN data before switching */

typedef struct {
    uint32_t State, Registered, Generation, SmsIndex;
    MDM_PHONE_STATUS Phone;
} SIM_LINE;

typedef struct {
    uint32_t Version, Flags, DataSlot, SwitchError;
    SIM_LINE Lines[SIM_COUNT];
} SIM_STATUS;

typedef struct { uint32_t Slot, Generation; } SIM_TARGET;
typedef struct { SIM_TARGET Target; MDM_PHONE_REQUEST Request; } SIM_CALL;
typedef struct { SIM_TARGET Target; VOICE_REQUEST Request; } SIM_VOICE;

#define SIM_SMS_ALL 1U
#define SIM_SMS_UNREAD 2U
#define SIM_SMS_INDEX 3U
#define SIM_SMS_SEND 4U
#define SIM_SMS_FETCH 5U
#define SIM_SMS_BYTES 200U
#define SIM_SMS_WAITING 1U
#define SIM_SMS_DONE 2U
#define SIM_SMS_ERROR 3U
/* Submit ALL, UNREAD, INDEX (one-based Index), or SEND (binary PDU,
 * including SMSC). FETCH the returned Ticket with zero-based Offset
 * until State changes, then iterate Offset < Count. No send retries.
 * Index 0xffffffff identifies a class-0 event. */
typedef struct {
    SIM_TARGET Target;
    uint32_t Action, Index, Ticket, Offset, Bytes;
    uint8_t Pdu[SIM_SMS_BYTES];
} SIM_SMS_REQUEST;
typedef struct {
    uint32_t Ticket, State, Error, Count, Index, Status, Bytes;
    uint8_t Pdu[SIM_SMS_BYTES];
} SIM_SMS_REPLY;

/* Existing MdmPhoneInterface. All five controls use the same caller check. */
#define IOCTL_MDM_SIM_STATUS CTL_CODE(FILE_DEVICE_NETWORK, 0xBD3, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_MDM_SIM_CALL CTL_CODE(FILE_DEVICE_NETWORK, 0xBD4, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define IOCTL_MDM_SIM_VOICE CTL_CODE(FILE_DEVICE_NETWORK, 0xBD5, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define IOCTL_MDM_SIM_SMS CTL_CODE(FILE_DEVICE_NETWORK, 0xBD6, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define IOCTL_MDM_SIM_DATA CTL_CODE(FILE_DEVICE_NETWORK, 0xBD7, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#endif
