/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_FM_MOCK_H
#define MTK_FM_MOCK_H

/*
 * Receiver side of STP channel 1 for tests: a register model of the A-die
 * and DSP that executes command packets the way FM-PROTOCOL.md describes,
 * checks their order and content, and answers with event packets. No OS or
 * C library dependency, so it runs on the build host and in the ARM64 test
 * image.
 */
#include "../FmCore.h"

#define FM_MOCK_OUT 8192U
#define FM_MOCK_LOG 32768U
#define FM_MOCK_STATIONS 16U
#define FM_MOCK_HOST 48U
#define FM_MOCK_TOP 0x1000U

/* FM_MOCK.Errors bits: protocol faults the receiver noticed. */
#define FM_MOCK_E_FRAME 0x1U       /* bad lead byte, length or unknown command */
#define FM_MOCK_E_STEP 0x2U        /* malformed sequence step */
#define FM_MOCK_E_ORDER 0x4U       /* command not valid in the current state */
#define FM_MOCK_E_DOWNLOAD 0x8U    /* segment order, count or content */
#define FM_MOCK_E_SEARCH 0x10U     /* soft-mute tune while audio is routed */
#define FM_MOCK_E_OVERFLOW 0x20U   /* output or log full */

typedef struct {
    uint16_t Frequency;
    int16_t Rssi, Pamd, Mr;
    uint16_t Atdc, Prx, Atdev, Smg;
    uint8_t Stereo;
} FM_MOCK_STATION;

typedef struct { uint32_t Address, Value; } FM_MOCK_HOST_REG;

typedef struct {
    uint16_t Adie;
    uint16_t RomVersion;            /* reported in register 0x83 bits 15:8 */
    uint32_t ConnHwId;              /* high half of host 0x80021010 */
    uint8_t FileVersion;            /* vN expected in downloads */
    uint32_t PatchLength, CoeffLength;
    /* faults to inject */
    uint8_t WrongChip;              /* register 0x62 answers 0x6632 */
    uint8_t WrongTopId;             /* top 0x024 answers another die */
    uint8_t NoClockAfterDigital;    /* register 0x62 reads 0 after DSP start */
    uint8_t RomNeverReady;          /* register 0x84 never reads 1 */
    uint8_t HopNeverReady;          /* host 0x80021118 bit 27 never set */
    uint8_t Junk;                   /* emit noise bytes before each event */
    uint8_t AnyContent;             /* accept any download bytes (real files) */
    uint32_t SilentAfter;           /* stop answering after this many commands (0: never) */
    /* model */
    uint16_t Fm[256];
    uint32_t Top[FM_MOCK_TOP];
    FM_MOCK_HOST_REG Host[FM_MOCK_HOST];
    uint32_t HostCount;
    uint8_t Clocked, DspStarted, DigitalDone;
    uint16_t Tuned;
    FM_MOCK_STATION Stations[FM_MOCK_STATIONS];
    uint32_t StationCount;
    /* download tracking: [0] patch, [1] coeff */
    uint32_t Received[2];
    uint8_t Segments[2], NextSegment[2], Done[2];
    /* counters */
    uint64_t DelayUs;
    uint32_t Commands, Tunes, SoftMuteTunes, RampDowns, HostWrites;
    uint32_t Errors, ErrorCommand;
    /* receive assembly and output */
    uint8_t In[1024];
    uint32_t InFill;
    uint8_t Out[FM_MOCK_OUT];
    uint32_t OutHead, OutCount;
    uint8_t Log[FM_MOCK_LOG];
    uint32_t LogLength;
} FM_MOCK;

void FmMockInit(FM_MOCK *M, uint16_t Adie);
void FmMockAddStation(FM_MOCK *M, uint16_t Frequency, int16_t Rssi, uint8_t Stereo);
/* Bytes from the driver; packets may arrive split over several writes. */
void FmMockWrite(FM_MOCK *M, const uint8_t *Data, uint32_t Length);
/* Bytes to the driver, at most Capacity. */
uint32_t FmMockRead(FM_MOCK *M, uint8_t *Data, uint32_t Capacity);
uint32_t FmMockPending(const FM_MOCK *M);
/* Queue one RDS event of Count groups {A, B, C, D} with good-block bits. */
void FmMockRds(FM_MOCK *M, const uint16_t (*Groups)[4], const uint8_t *Good, uint32_t Count);
/* Queue raw bytes, for malformed-input tests. */
void FmMockRaw(FM_MOCK *M, const uint8_t *Data, uint32_t Length);
uint32_t FmMockHost(const FM_MOCK *M, uint32_t Address);
/* Content of synthetic firmware: byte Index of vN patch (Coeff 0) or coefficients. */
uint8_t FmMockFirmwareByte(int Coeff, uint32_t Version, uint32_t Index);
/* Count logged command packets with this command byte. */
uint32_t FmMockCount(const FM_MOCK *M, uint8_t Op);
/* Find the Nth (0-based) logged packet with this command byte; returns its offset in Log or -1. */
int32_t FmMockFind(const FM_MOCK *M, uint8_t Op, uint32_t Nth);

#endif
