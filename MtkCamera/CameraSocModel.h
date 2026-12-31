/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Emulated register model of the SPM/INFRACFG/TOPCKGEN lease pages and the
 * camera blocks for the host tests, with the CAMSV frame engine. The
 * model flags any camera-block access while the CAM domain is not fully on.
 * Include once per test, after defining CHECK. */
#ifndef MTK_CAMERA_SOC_MODEL_H
#define MTK_CAMERA_SOC_MODEL_H

#include <string.h>
#include "CameraSoc.h"

typedef struct { int Lease; unsigned Region, Offset; uint32_t Value; } WRITE;
static struct {
    uint32_t Lease[3][0x400];
    uint32_t Cam[MtkCamRegions][0x3000];
    int Hang;                 /* camera access with the domain off */
    int DisplayOff, NeverOn, LeaseBusError;
    int LeaseRefused;         /* the lease provider sleeps: no access reaches a register */
    unsigned ProtectLost;     /* bus protection set writes that do not take */
    uint32_t ProtectNoAck;    /* protection bits that are never acknowledged */
    int Unprotected;          /* the domain was isolated or switched off with its bus open */
    unsigned StatusLag;       /* microseconds before PWR status follows PWR_CON */
    unsigned PendingUs;
    int SensorPort; uint32_t SensorDt, SensorWc;   /* port with a streaming sensor or -1 */
    uint32_t PacketCounters; /* recorded CSI short/long packet counts, or zero for the normal link */
    unsigned TgBusyUs;        /* TG stays busy this long after VF off */
    int DmaBusy;              /* SW_CTL never reports the DMA idle */
    MTK_CAMSV Camsv;           /* independently selected by the simulated board */
    /* TG frame counter, FBC buffer count, and the buffer address the
     * running frame was given at its start (0: the frame is dropped) with the
     * address of its frame header (0: the header is off) */
    uint8_t TgFrame, FbcRead, FbcWrite;
    unsigned Queued, Drops;
    uint32_t Latched, LatchedHeader;
    int DmaActive;
    int DuplicateArm;         /* the controller accepts two buffers on one command */
    int QueueOnEnable;        /* a foreign submission appears before the first address */
    int IgnoreDmaStride;      /* a geometry write succeeds without changing the register */
    int LoseStrideOnCommit;   /* enabling the buffered bank exposes an old stride */
    int ClearCropOnReset;     /* the mux reset clears the previous crop window */
    int IgnoreMuxCrop;        /* a crop write is acknowledged but does not stick */
    int CountAtEnd;           /* the frame counter moves at the end of a frame */
    int QueueAtStart;         /* the count takes in RCNT_INC at the next start of frame */
    unsigned Late;            /* buffers waiting for that */
    int SofOnQueue;           /* a frame starts right after (1) or before (2) the next RCNT_INC */
    unsigned FailWriteAt, Writes;
    WRITE Log[4096]; unsigned LogCount;
    unsigned DelayTotal;
} M;

static uint32_t *L(unsigned R, unsigned O) { return &M.Lease[R][O / 4]; }
static uint32_t *Cr(unsigned R, unsigned O) { return &M.Cam[R][O / 4]; }

static int CamDomainOn(void)
{
    uint32_t P = *L(MtkCamLeaseSpm, 0x35C);
    return (P & 0x1F) == 0xD && (*L(MtkCamLeaseSpm, 0x16C) & (1u << 23));
}
static void ApplyPower(void)
{
    uint32_t P = *L(MtkCamLeaseSpm, 0x35C);
    if (M.NeverOn) return;
    if (P & 4) *L(MtkCamLeaseSpm, 0x16C) |= 1u << 23; else *L(MtkCamLeaseSpm, 0x16C) &= ~(1u << 23);
    if (P & 8) *L(MtkCamLeaseSpm, 0x170) |= 1u << 23; else *L(MtkCamLeaseSpm, 0x170) &= ~(1u << 23);
    if (P & (1u << 8)) *L(MtkCamLeaseSpm, 0x35C) |= 1u << 12; else *L(MtkCamLeaseSpm, 0x35C) &= ~(1u << 12);
}
static void Delay(void *Ctx, unsigned Us)
{
    (void)Ctx; M.DelayTotal += Us;
    if (M.PendingUs) { M.PendingUs = Us >= M.PendingUs ? 0 : M.PendingUs - Us; if (!M.PendingUs) ApplyPower(); }
    if (M.TgBusyUs) { M.TgBusyUs = Us >= M.TgBusyUs ? 0 : M.TgBusyUs - Us; if (!M.TgBusyUs) *Cr(MtkCamCamsv, 0x16C) = 1u << 8; }
}
static void Log(int Lease, unsigned R, unsigned O, uint32_t V)
{
    if (M.LogCount < 4096) M.Log[M.LogCount++] = (WRITE){Lease, R, O, V};
}
static int Fault(void) { return M.FailWriteAt && ++M.Writes == M.FailWriteAt; }

static int LeaseRead(void *Ctx, unsigned R, unsigned O, uint32_t *V)
{
    (void)Ctx; CHECK(R < 3 && O < 0x1000 && !(O & 3));
    if (M.LeaseRefused) return 1;
    *V = M.LeaseBusError ? 0xFFFFFFFFu : *L(R, O); return 0;
}
static int LeaseWrite(void *Ctx, unsigned R, unsigned O, uint32_t V)
{
    (void)Ctx; CHECK(R < 3 && O < 0x1000 && !(O & 3));
    if (M.LeaseRefused || Fault()) return 1;
    Log(1, R, O, V);
    if (R == MtkCamLeaseSpm) {
        uint32_t Old = *L(R, 0x35C);
        if (O == 0) { CHECK((V & 0xFFFF0000u) == 0x0B160000u); *L(R, O) = V & 0xFFFFu; return 0; }
        CHECK(O == 0x35C);
        /* Stock isolates the domain and takes its power only behind the
         * acknowledged bus protection (scpsys_power_off). */
        if ((((V & ~Old) & 2u) || ((Old & ~V) & 0xCu)) && (*L(MtkCamLeaseInfra, 0x2EC) & 0xFu) != 0xFu) M.Unprotected = 1;
        *L(R, O) = (V & ~(1u << 12)) | (Old & (1u << 12));
        if (M.StatusLag) M.PendingUs = M.StatusLag; else ApplyPower();
        return 0;
    }
    if (R == MtkCamLeaseInfra) {
        /* SET and CLR act on the enable (0x2D0); the status (0x2EC) is the
         * acknowledge. */
        CHECK(O == 0x2D4 || O == 0x2D8); CHECK(V && !(V & ~0xFu));
        if (O == 0x2D8) *L(R, 0x2D0) &= ~V;
        else if (M.ProtectLost) M.ProtectLost--;
        else *L(R, 0x2D0) |= V;
        *L(R, 0x2EC) = *L(R, 0x2D0) & ~M.ProtectNoAck;
        return 0;
    }
    /* TOPCKGEN: only SET/CLR aliases and the update registers. */
    if (O == 4 || O == 8) return 0;
    CHECK((O & 0xF) == 4 || (O & 0xF) == 8);
    if ((O & 0xF) == 4) *L(R, O & ~0xFu) |= V; else *L(R, O & ~0xFu) &= ~V;
    return 0;
}
/* CSI port n reaches SENINF 2n once both PHY halves and the lanes are on. */
static int Link(void)
{
    unsigned Sen = (unsigned)M.SensorPort * 0x2000u, Phy = (unsigned)M.SensorPort * 0x4000u;
    return M.SensorPort >= 0 && *Cr(MtkCamSeninf, Sen + 0xA00) && (*Cr(MtkCamSeninf, Sen + 0x210) & 1) &&
        (*Cr(MtkCamSeninf, Sen + 0x200) & 1) && (*Cr(MtkCamPhy, Phy) & 3) == 3 && (*Cr(MtkCamPhy, Phy + 0x1000) & 3) == 3 &&
        (*Cr(MtkCamPhy, Phy + 0x2000) & 0xF00) == 0xF00 && *Cr(MtkCamPhy, Phy + 0x2004) >> 31;
}
static uint32_t PacketCount;
static int CamRead(void *Ctx, unsigned R, unsigned O, uint32_t *V)
{
    (void)Ctx; CHECK(R < MtkCamRegions && O < MtkCamRegionLength[R] && !(O & 3));
    if (!CamDomainOn()) { M.Hang = 1; *V = 0xFFFFFFFFu; return 0; }
    if (R == MtkCamSeninf && (O & 0x1FFF) == 0xADC && Link() && (int)(O / 0x2000) == M.SensorPort) {
        *Cr(R, O) = M.PacketCounters ? M.PacketCounters : (PacketCount += 7);
        *Cr(R, O - 0xADC + 0xAC8) |= 0xF00;
        *Cr(R, O - 0xADC + 0xAD4) = M.SensorDt | (M.SensorWc << 16);
    }
    if (R == MtkCamCamsv && O == 0x16C) *Cr(R, O) = (*Cr(R, O) & ~0xFF0000u) | ((uint32_t)M.TgFrame << 16);
    if (R == MtkCamCamsv && O == 0xA04)
        *Cr(R, O) = M.FbcRead | ((uint32_t)M.FbcWrite << 8) | (M.Queued << 16) | (M.Drops << 25);
    *V = *Cr(R, O);
    if (R == MtkCamCamsv && O == 0x1C) *Cr(R, O) = 0; /* read clears */
    return 0;
}
/* A start of frame latches the queued address, or drops the frame. The end
 * of a frame that was written takes its buffer off the FBC count and raises
 * SW pass1 done, any end HW pass1 done. The stock sources do not show which
 * of the two moves the TG counter, nor when the count takes in a queued
 * buffer. */
static inline void CamsvSof(void)
{
    M.Queued += M.Late; M.Late = 0;
    if (!M.CountAtEnd) M.TgFrame++;
    M.Latched = M.Queued ? *Cr(MtkCamCamsv, 0x420) : 0;
    M.LatchedHeader = M.Latched && (*Cr(MtkCamCamsv, 0x800) & 1u) ? *Cr(MtkCamCamsv, 0x804) : 0;
    M.DmaActive = M.Latched != 0;
    if (!M.Queued) M.Drops = (M.Drops + 1) & 0x7F;
    *Cr(MtkCamCamsv, 0x1C) |= 1u << 6;
}
static inline void CamsvDone(void)
{
    if (M.CountAtEnd) M.TgFrame++;
    *Cr(MtkCamCamsv, 0x1C) |= 1u << 11;
    if (M.DmaActive) {
        M.Queued--;
        M.FbcWrite++;
        M.DmaActive = 0;
        *Cr(MtkCamCamsv, 0x1C) |= 1u << 12;
    }
}
/* Frames flow: packets on the port, its SENINF mux and selected camera mux on, and
 * CAMSV with TG, packer, IMGO, double buffering, clocks and view finder on. */
static inline int CamsvRuns(void)
{
    unsigned Sen = (unsigned)M.SensorPort * 2u;
    unsigned Mux = M.Camsv == MtkCamsv4 ? 7u : 5u;
    if (!Link()) return 0;
    unsigned Mode = (*Cr(MtkCamSeninf, Sen * 0x1000 + 0xD04) >> 8) & 3u;
    if ((*Cr(MtkCamSeninf, 0x500u + Mux * 16u) & 3u) != Mode) return 0;
    if (((*Cr(MtkCamCamsv, 0x4Cu) >> 5) & 3u) != Mode) return 0;
    return (*Cr(MtkCamSeninf, 0x010 + 4 * (Sen / 4)) >> 8 * (Sen % 4) & 0xF) == Sen &&
        (*Cr(MtkCamSeninf, Sen * 0x1000 + 0xD00) & 7) == 1 && (*Cr(MtkCamSeninf, 0x404) >> (8u * (Mux % 4u)) & 0xF) == Sen &&
        *Cr(MtkCamSeninf, 0x420 + 4 * Mux) == (M.SensorDt << 16 | 3u) &&
        (*Cr(MtkCamSeninf, 0x410) >> Mux & 1) && (*Cr(MtkCamCamsv, 0x10) & 0x40000015u) == 0x40000015u &&
        (*Cr(MtkCamCamsv, 0x30) & 0x8005u) == 0x8005u && (*Cr(MtkCamCamsv, 0x130) & 1) && (*Cr(MtkCamCamsv, 0x134) & 1);
}
static int CamWrite(void *Ctx, unsigned R, unsigned O, uint32_t V)
{
    (void)Ctx; CHECK(R < MtkCamRegions && O < MtkCamRegionLength[R] && !(O & 3));
    if (!CamDomainOn()) { M.Hang = 1; return 0; }
    if (Fault()) return 1;
    Log(0, R, O, V);
    if (R == MtkCamCamsv && O == 0x438 && M.IgnoreDmaStride) return 0;
    if (R == MtkCamCamsv && O == 0x10 && (V & (1u << 30)) && M.LoseStrideOnCommit)
        *Cr(R, 0x438) = 0;
    if (R == MtkCamSeninf && (O & 0xFFFu) == 0xD00u && (V & 6u) && M.ClearCropOnReset)
        *Cr(R, O + 0x28u) = 0;
    if (R == MtkCamSeninf && (O & 0xFFFu) == 0xD28u && M.IgnoreMuxCrop) return 0;
    if (R == MtkCamCamsys && O == 4) { *Cr(R, 0) |= V; return 0; }
    if (R == MtkCamCamsys && O == 8) { *Cr(R, 0) &= ~V; return 0; }
    if (R == MtkCamSeninf && ((O & 0xFFF) == 0xAC8 || (O & 0xFFF) == 0xD18 || O == 0x4A8)) { *Cr(R, O) &= ~V; return 0; }
    if (R == MtkCamCamsv && O == 0x20) {
        if (V == 4) {
            M.DmaActive = 0;
            M.Queued = M.Late = M.Drops = 0;
            M.FbcRead = M.FbcWrite = 0;
        }
        *Cr(R, O) = V == 1 && !M.DmaBusy ? 3 : V;
        return 0;
    }
    if (R == MtkCamCamsv && O == 0xA00 && (V & (1u << 8))) {
        M.Queued = M.Late = M.Drops = 0;
        M.FbcRead = M.FbcWrite = 0;
    }
    if (R == MtkCamCamsv && O == 0xA00 && (V & (1u << 15)) &&
        !(*Cr(R, O) & (1u << 15)) && M.QueueOnEnable) {
        M.Queued++;
        M.FbcRead++;
    }
    if (R == MtkCamCamsv && O == 0x2C) {   /* RCNT_INC, taken while the FBC is enabled */
        if (M.SofOnQueue == 2) { M.SofOnQueue = 0; CamsvSof(); }
        if ((V & 1) && (*Cr(R, 0xA00) & (1u << 15))) {
            unsigned Issued = M.DuplicateArm ? 2u : 1u;
            M.FbcRead = (uint8_t)(M.FbcRead + Issued);
            if (M.QueueAtStart) M.Late += Issued;
            else M.Queued += Issued;
        }
        if (M.SofOnQueue) { M.SofOnQueue = 0; CamsvSof(); }
        return 0;
    }
    if (R == MtkCamCamsv && O == 0x134 && !(V & 1) && (*Cr(R, O) & 1)) *Cr(R, 0x16C) = M.TgBusyUs ? (2u << 8) : (1u << 8);
    *Cr(R, O) = V;
    return 0;
}

static const MTK_CAM_SOC_IO Io = {NULL, CamRead, CamWrite, LeaseRead, LeaseWrite, Delay, NULL, MtkCamsv2};

static void Reset(void)
{
    memset(&M, 0, sizeof(M)); PacketCount = 0;
    *L(MtkCamLeaseSpm, 0x16C) = *L(MtkCamLeaseSpm, 0x170) = 1u << 21;   /* DISP on */
    *L(MtkCamLeaseSpm, 0x35C) = 0x112;                                  /* ISO, CLK_DIS, SRAM_PDN */
    *L(MtkCamLeaseSpm, 0x35C) |= 1u << 12;
    *L(MtkCamLeaseInfra, 0x2D0) = *L(MtkCamLeaseInfra, 0x2EC) = 0xF;
    *L(MtkCamLeaseTopckgen, 0x030) = (1u << 23) | 0x01000000u;          /* CAM_SEL gated, neighbour field */
    *L(MtkCamLeaseTopckgen, 0x050) = 1u << 31;
    *L(MtkCamLeaseTopckgen, 0x060) = (1u << 7) | (1u << 15) | (1u << 23) | 0x40000000u;
    *L(MtkCamLeaseTopckgen, 0x0B0) = (1u << 23) | (1u << 31) | 0x5u;
    *L(MtkCamLeaseTopckgen, 0x0C0) = (1u << 7) | (1u << 15) | 0x00050000u;
    *Cr(MtkCamCamsys, 0) = 0x000FFFFFu;
    for (unsigned P = 0; P < 12; P++) *Cr(MtkCamLarb, 0x380 + 4 * P) = 0x201u;    /* MMU on, bank 2 */
    M.SensorPort = 0; M.SensorDt = 0x2B; M.SensorWc = 2104 * 10 / 8;
}

#endif
