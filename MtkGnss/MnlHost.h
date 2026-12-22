// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef MNL_HOST_H
#define MNL_HOST_H
/*
 * Host for the stock MediaTek MNL engine (libmnl.so: AArch64 ELF built for
 * bionic) inside a Windows ARM64 user-mode process, or inside a Linux
 * AArch64 test process.
 *
 * The library is never in a repository. The caller passes the bytes of a
 * staged copy; MnlHostCreate accepts only MNL_HOST_LIBMNL_SHA256.
 *
 * Boundary:
 *   engine side (MnlHost*.c): ELF loader, bionic-ABI shim, the callback
 *     table that stock mnld registers with mtk_gps_sys_function_register,
 *     and the engine thread that drives libmnl;
 *   provider side (MtkGnss driver): MNL_HOST_LOWER over MtkConnRadioIo.h,
 *     NMEA to GNSS_FIXDATA, Windows GNSS DDI, diagnostics.
 *
 * Threading:
 *   - Every MnlHost* call is made from one provider thread at a time, never
 *     from an MNL_HOST_OUTPUT or MNL_HOST_LOWER callback.
 *   - Output callbacks run on engine threads. They must not block for long
 *     and must not call MnlHost*.
 *   - Lower callbacks run on engine threads and block for at most their
 *     timeout.
 *   - No MnlHost* call blocks longer than the bound stated for it.
 */
#include <stddef.h>
#include <stdint.h>

#define MNL_HOST_VERSION 1u
#define MNL_HOST_LIBMNL_SHA256 "ae71dc763ef0f69ee2be01fde6dd7c48e4c4ddd2aab4cd3eeaa868d0abb3c319"
#define MNL_HOST_CONFIG_SHA256_PREFIX "e7ec51bf" /* stock /vendor/etc/MNL_Config.xml */

/* Results: 0 or a byte count on success, negative MNL_E_* on failure. */
#define MNL_OK 0
#define MNL_E_INVALID (-1)    /* bad argument or call order */
#define MNL_E_IMAGE (-2)      /* not the stock image, or malformed ELF */
#define MNL_E_MEMORY (-3)
#define MNL_E_EXEC (-4)       /* the process refused executable memory */
#define MNL_E_SYMBOL (-5)     /* an import has no shim */
#define MNL_E_TIMEOUT (-6)
#define MNL_E_LOWER (-7)      /* a lower callback failed */
#define MNL_E_RESET (-8)      /* lower channel reported a CONN reset */
#define MNL_E_ENGINE (-9)     /* libmnl reported failure */
#define MNL_E_POISONED (-10)  /* engine threads did not stop; reload needs a new process */

/* Channel functions: MTK_RADIO_FUNCTION_GPS (2) and _GPS_L5 (6). */
typedef struct {
    void *Context;
    /* Fills an MTK_RADIO_INFO (MtkConnRadioIo.h); Size is sizeof that struct. */
    int (*Query)(void *Context, void *Info, uint32_t Size);
    int (*Open)(void *Context, uint32_t Function);
    int (*Close)(void *Context, uint32_t Function);
    /* Returns bytes accepted, or MNL_E_*; MNL_E_TIMEOUT when STP had no window. */
    long (*Write)(void *Context, uint32_t Function, const void *Data, uint32_t Length, uint32_t TimeoutMs);
    /* Returns bytes read, 0 when TimeoutMs passed without data, or MNL_E_*. */
    long (*Read)(void *Context, uint32_t Function, void *Data, uint32_t Length, uint32_t TimeoutMs);
    int (*McuCommand)(void *Context, uint32_t Function, const void *Tx, uint32_t TxLength,
                      void *Rx, uint32_t RxMax, uint32_t *RxLength);
    int (*SetSuspend)(void *Context, uint32_t Function, int Suspend);
    int (*SetLna)(void *Context, uint32_t Function, int On);
    int (*EmiInit)(void *Context, uint32_t *AdcCaptureAddress);
} MNL_HOST_LOWER;

/* MNL_HOST_OUTPUT.Event codes. */
#define MNL_EVENT_LOADED 1u        /* image mapped, relocated, imports bound */
#define MNL_EVENT_DSP_BOOTED 2u    /* Detail: DSP index (1 = L1, 2 = L5) */
#define MNL_EVENT_DSP_BOOT_FAILED 3u
#define MNL_EVENT_RUNNING 4u
#define MNL_EVENT_STOPPED 5u
#define MNL_EVENT_RESET_NEEDED 6u  /* the channel was reset; provider stops and restarts */
#define MNL_EVENT_ASSERT 7u        /* libmnl aborted or asserted; Detail: shim reason */
#define MNL_EVENT_EPOCH 8u         /* libmnl finished a positioning epoch; Detail: callback
                                      code 0 (fix ready) or 7 (fix prohibited) */

/* MNL_EVENT_RESET_NEEDED.Detail */
#define MNL_RESET_CHANNEL 0u       /* a lower call returned MNL_E_RESET */
#define MNL_RESET_ASSERT 0x100u    /* libmnl asked for a CONN assert (stock TRIGGER_WMT_ASSERT);
                                      low byte: libmnl reason. The provider triggers the
                                      assert, then stops and restarts the engine. */
#define MNL_RESET_ENGINE 0x200u    /* libmnl asked mnld to restart it (callback code 0xd) */

/* MNL_EVENT_ASSERT.Detail */
#define MNL_ASSERT_ABORT 1u        /* abort() */
#define MNL_ASSERT_EXIT 2u         /* exit() */
#define MNL_ASSERT_STACK_GUARD 3u  /* __stack_chk_fail */
#define MNL_ASSERT_FORTIFY 4u      /* a bionic _chk function failed */
#define MNL_ASSERT_HEAP 5u         /* free() of a pointer malloc did not return */

typedef struct {
    void *Context;
    /* One complete NMEA sentence as libmnl emitted it, without CR LF. */
    void (*Nmea)(void *Context, const char *Sentence, uint32_t Length);
    void (*Event)(void *Context, uint32_t Code, uint32_t Detail);
    /* Optional bounded debug text from libmnl; may be NULL. */
    void (*Log)(void *Context, const char *Line, uint32_t Length);
} MNL_HOST_OUTPUT;

#define MNL_HOST_ENABLE_L5 0x1u

typedef struct {
    uint32_t Size;                /* sizeof(MNL_HOST_CONFIG) */
    uint32_t Flags;               /* MNL_HOST_* */
    const char *DataDirectory;    /* UTF-8, writable; stands for /data/vendor/gps */
    const char *ConfigDirectory;  /* UTF-8, read-only; holds the stock MNL_Config.xml */
    uint32_t StartTimeoutMs;      /* bound for MnlHostStart */
    uint32_t StopTimeoutMs;       /* bound for MnlHostStop and MnlHostDestroy */
} MNL_HOST_CONFIG;

typedef struct MNL_HOST MNL_HOST;

/* Diagnostic snapshot; the provider writes it into its flushed record. */
typedef struct {
    uint32_t Size;
    uint32_t Stage;               /* last MNL_EVENT_* reached */
    int32_t LastError;            /* last MNL_E_* */
    uint32_t MissingImports;      /* imports without a shim (should be 0) */
    uint32_t Threads;             /* engine threads alive */
    uint32_t BootAttempts;
    uint64_t BytesWritten[2];     /* [0] L1, [1] L5 */
    uint64_t BytesRead[2];
    uint64_t NmeaSentences;
    char LastAbort[64];           /* shim reason text when libmnl aborted */
} MNL_HOST_DIAG;

/* Map, relocate and bind the image. Bounded by CPU work only. */
int MnlHostCreate(const void *Image, size_t ImageSize, const MNL_HOST_CONFIG *Config,
                  const MNL_HOST_LOWER *Lower, const MNL_HOST_OUTPUT *Output, MNL_HOST **Host);
/* Open the channels, boot the DSP and start positioning. Bounded by StartTimeoutMs. */
#define MNL_START_HOT 0u
#define MNL_START_WARM 1u
#define MNL_START_COLD 2u
#define MNL_START_FULL 3u
int MnlHostStart(MNL_HOST *Host, uint32_t StartType);
/* Stop positioning, power the functions down. Bounded by StopTimeoutMs. */
int MnlHostStop(MNL_HOST *Host);
/* Time and location aiding, bounded by 2 s. UtcMilliseconds was valid at
 * ReferenceMonotonicMs on the engine's monotonic clock (milliseconds of
 * QueryPerformanceCounter on Windows, CLOCK_MONOTONIC on Linux); 0 means
 * now. Both are kept and given again whenever libmnl asks for aiding, also
 * when injected before MnlHostStart. */
int MnlHostInjectTime(MNL_HOST *Host, int64_t UtcMilliseconds, int64_t ReferenceMonotonicMs, uint32_t UncertaintyMs);
int MnlHostInjectLocation(MNL_HOST *Host, double LatitudeDeg, double LongitudeDeg, double AccuracyM);
#define MNL_AIDING_EPHEMERIS 0x1u
#define MNL_AIDING_ALMANAC 0x2u
#define MNL_AIDING_POSITION 0x4u
#define MNL_AIDING_TIME 0x8u
#define MNL_AIDING_ALL 0xffffffffu
/* Applied as stock mnld does (a restart of the given kind); bounded by 2 s.
 * Before MnlHostStart it replaces the start type of the next start. */
int MnlHostDeleteAidingData(MNL_HOST *Host, uint32_t Flags);
void MnlHostGetDiag(const MNL_HOST *Host, MNL_HOST_DIAG *Diag);
/* Stops if needed and unmaps. Returns MNL_E_POISONED and keeps the
 * mapping when engine threads do not exit within StopTimeoutMs. */
int MnlHostDestroy(MNL_HOST *Host);

#endif
