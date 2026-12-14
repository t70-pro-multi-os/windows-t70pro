// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MTK_FM_IO_H
#define MTK_FM_IO_H
/*
 * Control interface of the MtkFm UMDF driver for the FM radio app.
 *
 * MtkFm binds to MTK\MT6789_FM. It talks to the FM receiver over STP
 * channel 1 through MtkConnRadioIo.h, and it registers
 * GUID_DEVINTERFACE_MTK_FM_RADIO.
 *
 * Handles: one controlling handle. The driver refuses a second open with
 * STATUS_SHARING_VIOLATION (ERROR_SHARING_VIOLATION); the device is not
 * marked exclusive. MtkFm.inf sets the device security to
 * D:P(A;;GA;;;SY)(A;;GRGW;;;BA)(A;;GRGW;;;IU): SYSTEM full access,
 * administrators and interactive users read and write, so a standard
 * signed-in user can open the interface for GENERIC_READ | GENERIC_WRITE.
 * Closing the handle powers the receiver down.
 *
 * Audio does not pass through this interface. The receiver's I2S output
 * reaches the AFE, and MtkAudio exposes it as a capture endpoint named
 * "FM 라디오" (KSNODETYPE_FM_RX). The app renders that capture stream to the
 * output device the user picks.
 *
 * Antenna: the wired headset cable is the antenna. POWER does not check for
 * a headset. The receiver's short-antenna input is not used (stock selects
 * it only from its engineering menu), so MTK_FM_CAP_SHORT_ANTENNA is never
 * reported and there is no antenna request.
 *
 * Every request is bounded. SEEK and SCAN pend until done, cancelled or
 * timed out; WAIT_EVENT pends until an event or cancel.
 *
 * Frequencies are in kHz and are multiples of 10 kHz.
 *
 * Request         input (bytes)              output (bytes)
 * GET_INFO        none                       MTK_FM_INFO (32)
 * POWER           MTK_FM_POWER_PARAM (32)    none
 * TUNE            MTK_FM_TUNE_PARAM (8)      none
 * SEEK            MTK_FM_SEEK_PARAM (16)     MTK_FM_STATUS (40)
 * SCAN            MTK_FM_SEEK_PARAM (16)     MTK_FM_SCAN_RESULT (264); Up and Wrap must be 0
 * GET_STATUS      none                       MTK_FM_STATUS (40)
 * SET_AUDIO       MTK_FM_AUDIO_PARAM (16)    none
 * GET_RDS         none                       MTK_FM_RDS (92)
 * WAIT_EVENT      none                       MTK_FM_EVENT (16); one pending at a time,
 *                                            a second one fails with STATUS_DEVICE_BUSY
 * GET_AF          none                       MTK_FM_AF (108)
 *
 * Lengths must match exactly: a shorter output fails with
 * STATUS_BUFFER_TOO_SMALL, any other mismatch with STATUS_INVALID_PARAMETER.
 * TUNE, SEEK, SCAN, SET_AUDIO, GET_RDS and GET_AF need a powered receiver
 * (else STATUS_INVALID_DEVICE_STATE). TUNE and POWER take a frequency on the
 * band raster set by POWER.
 *
 * POWER on and direct TUNE have command budgets of 8 s and 3 s. Closing
 * a session has its own timeout. A cancelled or timed-out direct tune
 * stops the receiver and queues MTK_FM_EVENT_STOPPED. POWER again.
 *
 * SEEK and SCAN step through the band with audio muted and restore it.
 * SEEK succeeds only when it found a station and tuned to it; MTK_FM_STATUS
 * then holds the new frequency. Otherwise the receiver is back on the start
 * frequency and SEEK fails:
 *   STATUS_NOT_FOUND    no station in the band (ERROR_NOT_FOUND)
 *   STATUS_IO_TIMEOUT   TimeoutMs passed
 *   STATUS_CANCELLED    the request was cancelled
 * SCAN does not change the frequency. It returns the stations in ascending
 * order, at most MTK_FM_SCAN_MAX, and fails with STATUS_IO_TIMEOUT or
 * STATUS_CANCELLED like SEEK. An empty band is a success with Count 0.
 *
 * A failure to restore the audio path or retune takes precedence over the
 * search outcome. The previous frequency is then no longer guaranteed.
 * STATUS_CONNECTION_RESET means the CONN subsystem restarted under the
 * receiver: it is off and MTK_FM_EVENT_RESET is queued. POWER again.
 */

/* {392C1A3D-C401-4DCE-80BD-9AF2B3A13DB1} */
DEFINE_GUID(GUID_DEVINTERFACE_MTK_FM_RADIO,
    0x392c1a3d, 0xc401, 0x4dce, 0x80, 0xbd, 0x9a, 0xf2, 0xb3, 0xa1, 0x3d, 0xb1);

#define MTK_FM_IO_VERSION 1U

#define MTK_FM_CTL(n, m, a) CTL_CODE(FILE_DEVICE_UNKNOWN, 0xB00 + (n), (m), (a))
#define IOCTL_MTK_FM_GET_INFO    MTK_FM_CTL(0, METHOD_BUFFERED, FILE_READ_DATA)
#define IOCTL_MTK_FM_POWER       MTK_FM_CTL(1, METHOD_BUFFERED, FILE_READ_DATA | FILE_WRITE_DATA)
#define IOCTL_MTK_FM_TUNE        MTK_FM_CTL(2, METHOD_BUFFERED, FILE_READ_DATA | FILE_WRITE_DATA)
#define IOCTL_MTK_FM_SEEK        MTK_FM_CTL(3, METHOD_BUFFERED, FILE_READ_DATA | FILE_WRITE_DATA)
#define IOCTL_MTK_FM_SCAN        MTK_FM_CTL(4, METHOD_BUFFERED, FILE_READ_DATA | FILE_WRITE_DATA)
#define IOCTL_MTK_FM_GET_STATUS  MTK_FM_CTL(5, METHOD_BUFFERED, FILE_READ_DATA)
#define IOCTL_MTK_FM_SET_AUDIO   MTK_FM_CTL(6, METHOD_BUFFERED, FILE_WRITE_DATA)
#define IOCTL_MTK_FM_GET_RDS     MTK_FM_CTL(7, METHOD_BUFFERED, FILE_READ_DATA)
#define IOCTL_MTK_FM_WAIT_EVENT  MTK_FM_CTL(8, METHOD_BUFFERED, FILE_READ_DATA)
#define IOCTL_MTK_FM_GET_AF      MTK_FM_CTL(9, METHOD_BUFFERED, FILE_READ_DATA)

/* MTK_FM_INFO.Capabilities */
#define MTK_FM_CAP_RDS 0x1U
#define MTK_FM_CAP_STEREO 0x2U
#define MTK_FM_CAP_SEEK 0x4U
#define MTK_FM_CAP_SCAN 0x8U
#define MTK_FM_CAP_SPACING_50 0x10U
#define MTK_FM_CAP_SHORT_ANTENNA 0x20U  /* never reported, see Antenna above */
#define MTK_FM_CAP_AF 0x40U

typedef struct {
    ULONG Size;
    ULONG Version;            /* MTK_FM_IO_VERSION */
    ULONG Capabilities;       /* MTK_FM_CAP_* the receiver and firmware support */
    ULONG ChipId;             /* A-die with the receiver: 0x6631 or 0x6635, 0 unknown */
    ULONG BandMinKHz;         /* hardware limits */
    ULONG BandMaxKHz;
    ULONG MaxVolume;          /* receiver volume steps: 0..MaxVolume */
    ULONG Reserved;
} MTK_FM_INFO;

typedef struct {
    ULONG Size;
    ULONG On;                 /* 1 power up and tune, 0 power down */
    ULONG BandMinKHz;         /* e.g. 87500 or 88100 */
    ULONG BandMaxKHz;         /* e.g. 108000 or 107900 */
    ULONG SpacingKHz;         /* 50, 100 or 200 */
    ULONG FrequencyKHz;       /* initial station */
    ULONG Flags;              /* MTK_FM_POWER_* */
    ULONG Reserved;
} MTK_FM_POWER_PARAM;
#define MTK_FM_POWER_RDS 0x1U
#define MTK_FM_POWER_MONO 0x2U
#define MTK_FM_POWER_DEEMPHASIS_75 0x4U  /* 75 us (Americas, Korea); default 50 us */

typedef struct {
    ULONG Size;
    ULONG FrequencyKHz;
} MTK_FM_TUNE_PARAM;

typedef struct {
    ULONG Size;
    ULONG Up;                 /* 1 up, 0 down */
    ULONG Wrap;               /* continue from the other band edge */
    ULONG TimeoutMs;          /* 0 = default: SEEK 10000, SCAN 30000;
                                 at most 60000 (SEEK) or 120000 (SCAN) */
} MTK_FM_SEEK_PARAM;

#define MTK_FM_SCAN_MAX 64U
typedef struct {
    ULONG Size;
    ULONG Count;
    ULONG FrequencyKHz[MTK_FM_SCAN_MAX];
} MTK_FM_SCAN_RESULT;

typedef struct {
    ULONG Size;
    ULONG Powered;
    ULONG FrequencyKHz;       /* SEEK output too */
    LONG RssiDbm;
    ULONG Stereo;             /* pilot detected and stereo output */
    ULONG Muted;
    ULONG Volume;
    ULONG RdsSync;            /* an RDS group decoded in the last 3 s */
    ULONGLONG Generation;     /* increases with every successful POWER on */
} MTK_FM_STATUS;

typedef struct {
    ULONG Size;
    ULONG Mute;
    ULONG Volume;             /* 0..MTK_FM_INFO.MaxVolume */
    ULONG Mono;
} MTK_FM_AUDIO_PARAM;

typedef struct {
    ULONG Size;
    ULONG Flags;              /* MTK_FM_RDS_* valid fields */
    ULONG Pi;
    ULONG Pty;
    CHAR Ps[9];               /* program service name, NUL terminated */
    CHAR Rt[65];              /* radio text, NUL terminated */
    UCHAR Reserved[2];
} MTK_FM_RDS;
#define MTK_FM_RDS_PI 0x1U
#define MTK_FM_RDS_PTY 0x2U
#define MTK_FM_RDS_PS 0x4U
#define MTK_FM_RDS_RT 0x8U
#define MTK_FM_RDS_AF 0x10U         /* an alternative frequency list is known: GET_AF */

/* RDS alternative frequencies of the tuned station (group 0A), in the order
 * the station sends them. The list is replaced when a complete new one
 * arrives and cleared on a new PI or a tune. */
#define MTK_FM_AF_MAX 25U
typedef struct {
    ULONG Size;
    ULONG Count;
    ULONG FrequencyKHz[MTK_FM_AF_MAX];
} MTK_FM_AF;

#define MTK_FM_EVENT_TUNED 1U       /* a TUNE or SEEK changed the frequency */
#define MTK_FM_EVENT_RDS 2U         /* PI, PTY, PS, RT or AF changed; read GET_RDS */
#define MTK_FM_EVENT_SIGNAL 3U      /* stereo changed or RSSI moved by 3 dB or more */
#define MTK_FM_EVENT_RESET 4U       /* CONN reset: receiver is off; power up again */
#define MTK_FM_EVENT_STOPPED 5U     /* the device left D0: receiver is off */
/* Up to 16 events are queued; when full the oldest is dropped, which shows
 * as a gap in Sequence. */
typedef struct {
    ULONG Size;
    ULONG Type;
    ULONGLONG Sequence;       /* starts at 1 */
} MTK_FM_EVENT;

C_ASSERT(sizeof(MTK_FM_INFO) == 32);
C_ASSERT(sizeof(MTK_FM_POWER_PARAM) == 32);
C_ASSERT(sizeof(MTK_FM_TUNE_PARAM) == 8);
C_ASSERT(sizeof(MTK_FM_SEEK_PARAM) == 16);
C_ASSERT(sizeof(MTK_FM_SCAN_RESULT) == 264);
C_ASSERT(sizeof(MTK_FM_STATUS) == 40);
C_ASSERT(sizeof(MTK_FM_AUDIO_PARAM) == 16);
C_ASSERT(sizeof(MTK_FM_RDS) == 92);
C_ASSERT(sizeof(MTK_FM_EVENT) == 16);
C_ASSERT(sizeof(MTK_FM_AF) == 108);

#endif
