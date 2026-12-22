// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * Always-on wake timer core shared by the HAL extension and its host tests.
 *
 * The HAL extension registers one timer per CSRT timer descriptor. Two
 * hardware kinds are supported:
 *
 *   SYST_KIND_MTK_SYST  MediaTek system timer one-shot comparator (SYST_CON at
 *                       +0x40, SYST_VAL at +0x44, 13 MHz, level interrupt).
 *                       Same programming order as Linux timer-mediatek.c.
 *   SYST_KIND_ARM_PHYS  Arm EL1 physical timer (CNTP_*). Used only in virtual
 *                       machines, where the HAL drives the virtual timer and
 *                       the physical timer is free and never powered down.
 *
 * Everything that touches hardware goes through SYST_IO so the same code runs
 * against models in the host tests.
 */

#pragma once

#ifdef SYST_HOST_TEST
#include <stdint.h>
typedef uint8_t UINT8;
typedef uint16_t UINT16;
typedef uint32_t UINT32;
typedef uint64_t UINT64;
#endif

#define SYST_CSRT_VENDOR_ID        0x534B544Du   /* "MTKS" */
#define SYST_CSRT_DEVICE_ID        0x0001u
#define SYST_CSRT_REVISION         0x0001u
#define SYST_DESCRIPTOR_VERSION    1u

#define SYST_KIND_MTK_SYST         1u
#define SYST_KIND_ARM_PHYS         2u

#define SYST_IRQ_FLAG_EDGE         0x1u
#define SYST_IRQ_FLAG_ACTIVE_LOW   0x2u

#define SYST_CON_OFFSET            0x40u
#define SYST_VAL_OFFSET            0x44u
#define SYST_CON_EN                0x01u
#define SYST_CON_IRQ_EN            0x02u
#define SYST_CON_IRQ_CLR           0x10u

/* clockevents range of stock timer-mediatek.c: TIMER_SYNC_TICKS..32 bits */
#define SYST_MIN_TICKS             3ull
#define SYST_MAX_TICKS             0xFFFFFFFFull
#define SYST_DIAG_REGION_SIZE      0x100u

/* CNTP_CTL_EL0 bits */
#define SYST_CNT_CTL_ENABLE        0x1ull
#define SYST_CNT_CTL_IMASK         0x2ull

#pragma pack(push, 1)
/*
 * Body of a CSRT timer resource descriptor (type 2, subtype 0) after the
 * 12-byte resource descriptor header.
 */
typedef struct _SYST_CSRT_TIMER {
    UINT32 Version;          /* SYST_DESCRIPTOR_VERSION */
    UINT32 Kind;             /* SYST_KIND_* */
    UINT64 BaseAddress;      /* MMIO block (MTK SYST), 0 for ARM_PHYS */
    UINT32 Size;             /* MMIO size */
    UINT32 Gsiv;             /* global system interrupt */
    UINT32 InterruptFlags;   /* SYST_IRQ_FLAG_* */
    UINT32 Frequency;        /* counter frequency in Hz */
    UINT64 DiagAddress;      /* physical address of the diagnostic page or 0 */
    UINT32 DiagSize;         /* bytes reserved there */
    UINT32 Reserved;
} SYST_CSRT_TIMER;
#pragma pack(pop)

/* Hardware access used by the core. */
typedef struct _SYST_IO {
    void *Context;
    UINT32 (*Read32)(void *Context, UINT32 Offset);
    void (*Write32)(void *Context, UINT32 Offset, UINT32 Value);
    UINT64 (*ReadCounter)(void *Context);          /* CNTPCT/CNTVCT */
    UINT64 (*ReadPhysCtl)(void *Context);
    void (*WritePhysCtl)(void *Context, UINT64 Value);
    void (*WritePhysTval)(void *Context, UINT32 Value);
} SYST_IO;

/*
 * Status record kept by the extension at the start of the deep-idle record
 * page (MtkIdleRecord.h). It is written at HIGH_LEVEL from timer callbacks;
 * the CPU PEP reads it to learn that the always-on timer is in use this boot.
 */
#define SYST_DIAG_MAGIC            0x47444953u   /* "SIDG" */
#define SYST_DIAG_VERSION          1u

typedef struct _SYST_DIAG {
    UINT32 Magic;
    UINT32 Version;
    UINT32 Size;
    UINT32 Kind;
    UINT32 RegisterStatus;      /* NTSTATUS returned by RegisterResourceDescriptor */
    UINT32 InitializeCount;
    UINT32 ArmCount;
    UINT32 AckCount;
    UINT32 StopCount;
    UINT32 ArmRejectCount;      /* mode or tick count refused */
    UINT32 ClampCount;          /* tick count clamped to the counter width */
    UINT32 Reserved0;
    UINT64 LastArmTicks;
    UINT64 MaxArmTicks;
    UINT64 LastArmCounter;      /* system counter when armed */
    UINT64 LastAckCounter;      /* system counter when acknowledged */
    UINT64 MaxLateTicks;        /* ack counter minus programmed deadline */
    UINT64 Sequence;            /* bumped around every update */
    UINT64 BootSequence;        /* firmware boot header Sequence when registered */
} SYST_DIAG;

typedef struct _SYST_TIMER {
    UINT32 Kind;
    UINT32 Frequency;
    UINT32 Armed;
    UINT32 Reserved;
    UINT64 Deadline;            /* system counter value when the arm expires */
    UINT64 CounterScaleNum;     /* system counter ticks per timer tick, numerator */
    UINT64 CounterScaleDen;
    SYST_IO Io;
    SYST_DIAG *Diag;
} SYST_TIMER;

#define SYST_STATUS_SUCCESS          0x00000000u
#define SYST_STATUS_INVALID_PARAM    0xC000000Du
#define SYST_STATUS_NOT_SUPPORTED    0xC00000BBu
#define SYST_STATUS_DEVICE_NOT_READY 0xC00000A3u

UINT32 SystValidateDescriptor(const SYST_CSRT_TIMER *Desc, UINT32 BodyLength);
void SystTimerSetup(SYST_TIMER *Timer, UINT32 Kind, UINT32 Frequency,
                    UINT64 SystemCounterFrequency, const SYST_IO *Io, SYST_DIAG *Diag);
UINT32 SystTimerInitialize(SYST_TIMER *Timer);
UINT32 SystTimerArm(SYST_TIMER *Timer, UINT32 OneShot, UINT64 Ticks);
void SystTimerAcknowledge(SYST_TIMER *Timer);
void SystTimerStop(SYST_TIMER *Timer);
void SystDiagInit(SYST_DIAG *Diag, UINT32 Kind);
