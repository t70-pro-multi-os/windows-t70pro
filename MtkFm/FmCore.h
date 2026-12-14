/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_FM_CORE_H
#define MTK_FM_CORE_H

#include <stdint.h>

/*
 * Portable protocol core for the MT6631/MT6635 FM receiver behind STP
 * channel 1 (Windows/MtkFm/FM-PROTOCOL.md). It has no OS dependency: the
 * caller supplies a byte link, a clock, a delay, file loading and a cancel
 * test. Every wait is bounded by the link clock.
 *
 * Frequencies inside the core are in units of 10 kHz (8750 = 87.50 MHz),
 * the unit the receiver uses on the wire.
 */

typedef enum {
    FmOk = 0,
    FmTimeout = 1,       /* no answer within the command deadline */
    FmLinkFailed = 2,    /* the lower channel refused a request */
    FmReset = 3,         /* the CONN subsystem reset under the session */
    FmProtocol = 4,      /* malformed or impossible answer */
    FmWrongChip = 5,     /* the A-die answered with another id */
    FmNoClock = 6,       /* the A-die lost its clock after DSP start */
    FmNoFirmware = 7,    /* patch or coefficient file missing */
    FmBadFirmware = 8,   /* empty or oversized file */
    FmCancelled = 9,
    FmInvalid = 10,      /* bad parameter or unsupported configuration */
    FmNotFound = 11,     /* a search swept the band without a station */
    FmNotPowered = 12,
    FmDeadline = 13,     /* a search ran out of its time budget */
} FM_STATUS;

/* Stages reported through FM_LINK.Stage before each risky step. */
typedef enum {
    FmStageNone = 0,
    FmStageClock = 1,      /* CONN side clock and A-die clock on, id check */
    FmStageRom = 2,        /* DSP ROM version */
    FmStagePatch = 3,
    FmStageCoeff = 4,
    FmStageDigital = 5,    /* digital init, A-die clock check */
    FmStageAudio = 6,      /* I2S output on */
    FmStageReady = 7,
    FmStageTune = 8,
    FmStageSearch = 9,
    FmStageRds = 10,
    FmStagePowerDown = 11,
} FM_STAGE;

typedef struct {
    void *Context;
    uint32_t MaxWrite;   /* bytes per Write; larger packets are split */
    FM_STATUS (*Write)(void *Context, const uint8_t *Data, uint32_t Length);
    /* Returns FmOk with *Got > 0, or FmTimeout when nothing came in time. */
    FM_STATUS (*Read)(void *Context, uint8_t *Data, uint32_t Capacity, uint32_t TimeoutMs, uint32_t *Got);
    void (*Delay)(void *Context, uint32_t Microseconds);
    uint64_t (*NowMs)(void *Context);
    FM_STATUS (*LoadFile)(void *Context, const char *Name, uint8_t *Buffer, uint32_t Capacity, uint32_t *Length);
    int (*Cancelled)(void *Context);
    void (*Stage)(void *Context, FM_STAGE Stage);   /* optional */
} FM_LINK;

#define FM_CORE_FIRMWARE_MAX 24576U   /* the stock driver's file buffer */
#define FM_CORE_PAYLOAD_MAX 160U      /* largest event payload kept (RDS: 148) */
#define FM_CORE_CQI_BYTES 96U
#define FM_CORE_TX_MAX 640U
#define FM_CORE_RX_CHUNK 512U
#define FM_CORE_POLL_ROUNDS 32U    /* extra reads one poll may take */
#define FM_CORE_CLOCK_SNAPSHOT 11U
#define FM_CORE_MAX_VOLUME 15U
#define FM_CORE_FREQ_MIN 7600U        /* 76.0 MHz */
#define FM_CORE_FREQ_MAX 10800U       /* 108.0 MHz */
#define FM_CORE_RDS_GROUPS_MAX 12U

/* FM_RDS_STATE.Valid */
#define FM_RDS_PI 0x1U
#define FM_RDS_PTY 0x2U
#define FM_RDS_PS 0x4U
#define FM_RDS_RT 0x8U
#define FM_RDS_AF 0x10U

#define FM_RDS_AF_MAX 25U            /* method A lists hold at most 25 entries */

/* FM_CORE.Notify, set by the core and cleared by the caller. */
#define FM_NOTIFY_RDS 0x1U
#define FM_NOTIFY_TUNED 0x2U

/* Good-block bits of an RDS group as the receiver reports them. */
#define FM_RDS_BLOCK_A 0x8U
#define FM_RDS_BLOCK_B 0x4U
#define FM_RDS_BLOCK_C 0x2U
#define FM_RDS_BLOCK_D 0x1U

typedef struct {
    uint16_t Pi;
    uint8_t Pty;
    uint8_t Valid;             /* FM_RDS_* */
    char Ps[9];
    char Rt[65];
    uint8_t AfCount;
    uint16_t Af[FM_RDS_AF_MAX];  /* alternative frequencies, 10 kHz units */
    /* work state */
    uint16_t AfWork[FM_RDS_AF_MAX];
    uint8_t AfWorkCount;       /* FM entries collected for the list in progress */
    uint8_t AfExpected;        /* entries announced by the count code, 0: none */
    uint8_t AfSeen;            /* entries of the list in progress seen so far */
    uint8_t AfSkip;            /* the next code is an LF/MF frequency */
    uint16_t PiCandidate;
    char PsWork[8];
    uint8_t PsNext;            /* next PS segment of an in-order run, 0..3 */
    uint8_t RtAb;
    uint8_t RtAbKnown;
    uint8_t RtEnd;             /* index of the 0x0D end mark, 0xFF while unknown */
    uint8_t RtLong;            /* 1: 2A text (64), 0: 2B text (32) */
    char RtWork[64];
    uint16_t RtMask;
    uint64_t LastGoodMs;
    uint32_t Groups;
    uint32_t Decoded;
    uint32_t BadBlocks;
    uint32_t CorrectedBits;
} FM_RDS_STATE;

typedef struct {
    uint32_t Commands;
    uint32_t Writes;
    uint32_t Timeouts;
    uint32_t Events;
    uint32_t JunkBytes;
    uint32_t Oversize;
    uint32_t Malformed;
    uint32_t RdsEvents;
    uint32_t LastOpcode;
    uint32_t LastMask;
    uint32_t LastStatus;       /* FM_STATUS of the last failing step */
} FM_STATS;

/* One CQI answer of a soft-mute tune, already sign-extended. */
typedef struct {
    int32_t Rssi;      /* receiver units; dBm = floor(Rssi * 6 / 16) */
    int32_t Pamd;
    int32_t Mr;
    uint32_t Atdc;     /* magnitude */
    uint32_t Prx;
    uint32_t Atdev;
    uint32_t Smg;
} FM_CQI;

typedef struct {
    uint16_t Min;      /* 10 kHz units */
    uint16_t Max;
    uint16_t Spacing;  /* 5, 10 or 20 */
} FM_BAND;

typedef struct {
    FM_LINK Link;
    uint16_t Adie;             /* 0x6631 or 0x6635 */
    uint8_t TopIndex;          /* CONN top register bank in CSPI commands */
    uint8_t ConnVersion;       /* stock CONNAC code of the SoC; 6 on MT6789 */
    uint8_t Powered, Muted, Mono, RdsOn, Volume, Hopped, Deemphasis75;
    uint16_t Frequency;
    uint16_t ChipId;           /* register 0x62 after clock on */
    uint32_t TopId;            /* MT6631 top register 0x024 */
    uint16_t RomVersion;
    uint8_t PatchVersion;      /* 1..5: the vN file pair used */
    uint32_t PatchBytes, CoeffBytes;
    uint32_t ConnHwId;         /* high half of host 0x80021010, last hop */
    uint32_t Clock[FM_CORE_CLOCK_SNAPSHOT];
    uint32_t Notify;
    /* answers */
    uint8_t Interruptible;    /* power-up and direct tuning may abandon a command */
    uint32_t EventFlags;
    uint16_t RegValue;
    uint32_t WideValue;
    uint8_t Cqi[FM_CORE_CQI_BYTES];
    uint32_t CqiBytes;
    /* receive parser */
    uint8_t RxState, RxOpcode;
    uint16_t RxLength, RxFill;
    uint8_t RxPayload[FM_CORE_PAYLOAD_MAX];
    uint8_t RxChunk[FM_CORE_RX_CHUNK];
    /* transmit */
    uint32_t TxLength;
    uint8_t Tx[FM_CORE_TX_MAX];
    FM_RDS_STATE Rds;
    FM_STATS Stats;
    uint8_t File[FM_CORE_FIRMWARE_MAX];
} FM_CORE;

/* Set up an idle core. ConnVersion must be above 2 (MT6789 is 6). */
FM_STATUS FmCoreInit(FM_CORE *Core, const FM_LINK *Link, uint16_t Adie, uint8_t TopIndex, uint8_t ConnVersion);
/* Forget all receiver state, for example after a CONN reset. */
void FmCoreForget(FM_CORE *Core);

/* After a cancelled power-up or direct tune, close the link and reopen it
 * before issuing commands. An unfinished packet or reply may remain. */
FM_STATUS FmCorePowerUp(FM_CORE *Core, int Deemphasis75);
FM_STATUS FmCorePowerDown(FM_CORE *Core);
FM_STATUS FmCoreTune(FM_CORE *Core, uint16_t Frequency);
FM_STATUS FmCoreSoftMuteTune(FM_CORE *Core, uint16_t Frequency, FM_CQI *Cqi, int *Valid);
FM_STATUS FmCoreSeek(FM_CORE *Core, const FM_BAND *Band, int Up, int Wrap, uint32_t TimeoutMs, uint16_t *Found);
FM_STATUS FmCoreScan(FM_CORE *Core, const FM_BAND *Band, uint32_t TimeoutMs, uint16_t *List, uint32_t Capacity, uint32_t *Count);
FM_STATUS FmCoreSetMute(FM_CORE *Core, int Mute);
FM_STATUS FmCoreSetVolume(FM_CORE *Core, uint32_t Volume);
FM_STATUS FmCoreSetMono(FM_CORE *Core, int Mono);
FM_STATUS FmCoreSetRds(FM_CORE *Core, int On);
FM_STATUS FmCoreSignal(FM_CORE *Core, int32_t *RssiDbm, int *Stereo);
/* Drain what the receiver sent (RDS) for at most TimeoutMs. */
FM_STATUS FmCorePoll(FM_CORE *Core, uint32_t TimeoutMs);
int FmCoreRdsSync(const FM_CORE *Core);

/* Pure helpers, exposed for tests and the driver. */
void FmCoreFeed(FM_CORE *Core, const uint8_t *Data, uint32_t Length);
void FmRdsReset(FM_RDS_STATE *Rds);
int FmRdsGroup(FM_RDS_STATE *Rds, const uint16_t Block[4], uint16_t Good, uint16_t Corrected, uint64_t NowMs);
uint16_t FmChannelParameter(uint16_t Adie, uint16_t Frequency);
int FmTddChannel(uint16_t Adie, uint16_t Frequency);
int FmHopChannel(uint16_t Frequency);
int FmDesenseChannel(uint16_t Frequency);
int FmCqiValid(const FM_CQI *Cqi);
int32_t FmRssiDbm(int32_t Rssi);
uint16_t FmVolumeGain(uint32_t Volume);

#endif
