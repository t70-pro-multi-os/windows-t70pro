/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Emulated register model of the SPM/INFRACFG/TOPCKGEN lease pages and the
 * camera blocks for the host tests. The model flags any camera-block access
 * while the CAM domain is not fully on. Include once per test, after
 * defining CHECK. */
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
    unsigned StatusLag;       /* microseconds before PWR status follows PWR_CON */
    unsigned PendingUs;
    int SensorPort, SensorHalf; uint32_t SensorDt, SensorWc;
    unsigned TgBusyUs;        /* TG stays busy this long after VF off */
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
    *V = M.LeaseBusError ? 0xFFFFFFFFu : *L(R, O); return 0;
}
static int LeaseWrite(void *Ctx, unsigned R, unsigned O, uint32_t V)
{
    (void)Ctx; CHECK(R < 3 && O < 0x1000 && !(O & 3));
    if (Fault()) return 1;
    Log(1, R, O, V);
    if (R == MtkCamLeaseSpm) {
        if (O == 0) { CHECK((V & 0xFFFF0000u) == 0x0B160000u); *L(R, O) = V & 0xFFFFu; return 0; }
        CHECK(O == 0x35C);
        *L(R, O) = (V & ~(1u << 12)) | (*L(R, O) & (1u << 12));
        if (M.StatusLag) M.PendingUs = M.StatusLag; else ApplyPower();
        return 0;
    }
    if (R == MtkCamLeaseInfra) {
        CHECK(O == 0x2D4 || O == 0x2D8); CHECK(V && !(V & ~0xFu));
        if (O == 0x2D4) *L(R, 0x2EC) |= V; else *L(R, 0x2EC) &= ~V;
        return 0;
    }
    /* TOPCKGEN: only SET/CLR aliases and the update registers. */
    if (O == 4 || O == 8) return 0;
    CHECK((O & 0xF) == 4 || (O & 0xF) == 8);
    if ((O & 0xF) == 4) *L(R, O & ~0xFu) |= V; else *L(R, O & ~0xFu) &= ~V;
    return 0;
}
static uint32_t PacketCount;
static int CamRead(void *Ctx, unsigned R, unsigned O, uint32_t *V)
{
    (void)Ctx; CHECK(R < MtkCamRegions && O < MtkCamRegionLength[R] && !(O & 3));
    if (!CamDomainOn()) { M.Hang = 1; *V = 0xFFFFFFFFu; return 0; }
    if (R == MtkCamSeninf && (O & 0xFFF) == 0xADC) {
        unsigned Sen = O / 0x1000, Port = Sen / 2, Half = Sen % 2 ? 2 : (M.SensorHalf == 0 ? 0 : 1);
        uint32_t Phy = *Cr(MtkCamPhy, Port * 0x4000 + (Sen % 2 ? 0x1000 : 0));
        if ((int)Port == M.SensorPort && (int)Half == M.SensorHalf && *Cr(R, Sen * 0x1000 + 0xA00) &&
            (*Cr(R, Sen * 0x1000 + 0x210) & 1) && (*Cr(R, Sen * 0x1000 + 0x200) & 1) && (Phy & 3) == 3) {
            PacketCount += 7;
            *Cr(R, Sen * 0x1000 + 0xAC8) |= 0xF00;
            *Cr(R, Sen * 0x1000 + 0xAD4) = M.SensorDt | (M.SensorWc << 16);
        }
        *Cr(R, O) = PacketCount;
    }
    *V = *Cr(R, O);
    if (R == MtkCamCamsv && (O & 0xFFF) == 0x1C) *Cr(R, O) = 0; /* read clears */
    return 0;
}
static int CamWrite(void *Ctx, unsigned R, unsigned O, uint32_t V)
{
    (void)Ctx; CHECK(R < MtkCamRegions && O < MtkCamRegionLength[R] && !(O & 3));
    if (!CamDomainOn()) { M.Hang = 1; return 0; }
    if (Fault()) return 1;
    Log(0, R, O, V);
    if (R == MtkCamCamsys && O == 4) { *Cr(R, 0) |= V; return 0; }
    if (R == MtkCamCamsys && O == 8) { *Cr(R, 0) &= ~V; return 0; }
    if (R == MtkCamSeninf && ((O & 0xFFF) == 0xAC8 || (O & 0xFFF) == 0xD18 || O == 0x4A8)) { *Cr(R, O) &= ~V; return 0; }
    if (R == MtkCamCamsv && (O & 0xFFF) == 0x20) { *Cr(R, O) = V == 1 ? 3 : V; return 0; }
    if (R == MtkCamCamsv && (O & 0xFFF) == 0x134 && !(V & 1) && (*Cr(R, O) & 1)) {
        *Cr(R, (O & ~0xFFFu) + 0x16C) = M.TgBusyUs ? (2u << 8) : (1u << 8);
    }
    *Cr(R, O) = V;
    return 0;
}

static const MTK_CAM_SOC_IO Io = {NULL, CamRead, CamWrite, LeaseRead, LeaseWrite, Delay, NULL};

static void Reset(void)
{
    memset(&M, 0, sizeof(M)); PacketCount = 0;
    *L(MtkCamLeaseSpm, 0x16C) = *L(MtkCamLeaseSpm, 0x170) = 1u << 21;   /* DISP on */
    *L(MtkCamLeaseSpm, 0x35C) = 0x112;                                  /* ISO, CLK_DIS, SRAM_PDN */
    *L(MtkCamLeaseSpm, 0x35C) |= 1u << 12;
    *L(MtkCamLeaseInfra, 0x2EC) = 0xF;
    *L(MtkCamLeaseTopckgen, 0x030) = (1u << 23) | 0x01000000u;          /* CAM_SEL gated, neighbour field */
    *L(MtkCamLeaseTopckgen, 0x050) = 1u << 31;
    *L(MtkCamLeaseTopckgen, 0x060) = (1u << 7) | (1u << 15) | (1u << 23) | 0x40000000u;
    *L(MtkCamLeaseTopckgen, 0x0B0) = (1u << 23) | (1u << 31) | 0x5u;
    *L(MtkCamLeaseTopckgen, 0x0C0) = (1u << 7) | (1u << 15) | 0x00050000u;
    *Cr(MtkCamCamsys, 0) = 0x000FFFFFu;
    for (unsigned P = 0; P < 12; P++) *Cr(MtkCamLarb, 0x380 + 4 * P) = 0x201u;    /* MMU on, bank 2 */
    M.SensorPort = 0; M.SensorHalf = 0; M.SensorDt = 0x2B; M.SensorWc = 2104 * 10 / 8;
}

#endif
