/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "CameraSoc.h"

/* Register facts: MT6789 scpsys/clock/smi/camera-isp sources of the vendor
 * kernel and the stock device tree. The stock HAL programs SENINF, the CSI PHY
 * and CAMSV from user space: those values and their order come from
 * vendor/lib64/mt6789, SENINF and PHY from SeninfDrvImp in
 * libcam.halsensor.so, CAMSV from libimageio_plat_drv.so as NormalSvIOPipe in
 * libimageio_plat_pipe.so drives it. The function addresses are given below. */

#define SOC_SIGNATURE 0x4d43534fu

/* SPM */
#define SPM_KEY 0x0b160000u
#define PWR_STATUS 0x16Cu
#define PWR_STATUS_2ND 0x170u
#define DISP_BIT (1u << 21)
#define CAM_BIT (1u << 23)
#define CAM_RAW_BITS ((1u << 24) | (1u << 25))
#define CAM_PWR_CON 0x35Cu
#define PWR_RST_B (1u << 0)
#define PWR_ISO (1u << 1)
#define PWR_ON (1u << 2)
#define PWR_ON_2ND (1u << 3)
#define PWR_CLK_DIS (1u << 4)
#define PWR_SRAM_PDN (1u << 8)
#define PWR_SRAM_ACK (1u << 12)
/* INFRACFG_AO bus protection for the CAM domain */
#define PROT_EN 0x2D0u
#define PROT_SET 0x2D4u
#define PROT_CLR 0x2D8u
#define PROT_STA 0x2ECu
/* TOPCKGEN */
#define TOP_UPDATE 0x004u
#define TOP_UPDATE1 0x008u
/* CAMSYS_MAIN gates: STA 0, SET 4 (gate), CLR 8 (ungate) */
#define CG_LARB13 (1u << 0)
#define CG_LARB14 (1u << 2)
#define CG_CAM (1u << 6)
#define CG_CAMTG (1u << 7)
#define CG_SENINF (1u << 8)
#define CG_CAMSV1 (1u << 10) /* CAMSV2/3 instances */
#define CG_CAMSV2 (1u << 11) /* CAMSV4/5 instances */
#define CG_GALS (1u << 19)
#define CG_SHARED_CAPTURE (CG_CAM | CG_CAMTG | CG_SENINF | CG_GALS)
#define CG_CAPTURE (CG_SHARED_CAPTURE | CG_CAMSV1 | CG_CAMSV2)
/* SENINF block, offsets inside the 24 KiB region */
#define TOP_MUX_CTRL 0x010u
#define TOP_PHY_CTRL 0x060u
#define CAM_MUX_CTRL 0x400u
#define CAM_MUX_EN 0x410u
#define CAM_MUX_OPT 0x420u
#define CAM_MUX_IRQ_STATUS 0x4A8u
#define CAM_MUX_CHK_CTL_0 0x500u
#define CAM_MUX_CHK_RES 0x508u
#define SENINF_CTRL 0x200u
#define CSI2_CTRL 0x210u
#define CSI2_EN 0xA00u
#define CSI2_OPT 0xA04u
#define CSI2_HDR_MODE_0 0xA08u
#define CSI2_RESYNC_MERGE 0xA10u
#define CSI2_S0_DI_CTRL 0xA20u
#define CSI2_CH0_CTRL 0xA60u
#define CSI2_IRQ_STATUS 0xAC8u
#define CSI2_LAST_PACKET 0xAD4u
#define CSI2_PACKET_COUNT 0xADCu
#define CSI2_DBG_CTRL 0xAE0u
#define MUX_CTRL_0 0xD00u
#define MUX_CTRL_1 0xD04u
#define MUX_OPT 0xD08u
#define MUX_IRQ_STATUS 0xD18u
#define MUX_CROP_PIX_CTRL 0xD28u
#define MUX_CROP_EN (1u << 28)
#define MUX_SIZE 0xD30u
/* CSI analog PHY, per 16 KiB port */
#define ANA_0 0x00u
#define ANA_1 0x04u
#define ANA_2 0x08u
#define ANA_3 0x0Cu
#define ANA_4 0x10u
#define ANA_5 0x14u
#define ANA_6 0x18u
#define ANA_7 0x1Cu
#define ANA_8 0x20u
#define ANA_9 0x24u
#define ANA_SETTING_0 0xF0u
#define ANA_HALF_B 0x1000u
#define DPHY_LANE_EN 0x2000u
#define DPHY_LANE_SELECT 0x2004u
#define DPHY_CLOCK_LANE0 0x2010u
#define DPHY_DATA_LANE0 0x2020u
/* CAMSV2 and CAMSV4 share the legacy register layout. */
#define SV_MODULE_EN 0x010u
#define SV_FMT_SEL 0x014u
#define SV_INT_EN 0x018u
#define SV_INT_STATUS 0x01Cu
#define SV_SW_CTL 0x020u
#define SV_RCNT_INC 0x02Cu
#define SV_CLK_EN 0x030u
#define SV_PAK 0x04Cu
#define SV_TG_SEN_MODE 0x130u
#define SV_TG_VF_CON 0x134u
#define SV_TG_GRAB_PXL 0x138u
#define SV_TG_GRAB_LIN 0x13Cu
#define SV_TG_FRMSIZE_ST 0x168u
#define SV_TG_INTER_ST 0x16Cu
#define SV_TG_SUB_PERIOD 0x1A4u
#define SV_IMGO_BASE 0x420u
#define SV_IMGO_OFST 0x428u
#define SV_IMGO_XSIZE 0x430u
#define SV_IMGO_YSIZE 0x434u
#define SV_IMGO_STRIDE 0x438u
#define SV_IMGO_CON 0x43Cu
#define SV_IMGO_CON2 0x440u
#define SV_IMGO_CON3 0x444u
#define SV_IMGO_CROP 0x448u
#define SV_FH_EN 0x800u
#define SV_IMGO_FH_BASE 0x804u
#define SV_FBC_CTL1 0xA00u
#define SV_FBC_CTL2 0xA04u
#define SV_FBC_RESET (1u << 8)
#define SV_FBC_MODE (1u << 11)
#define SV_FBC_EN (1u << 15)
#define SV_FBC_IMGO_FIELD (1u << 10) /* bit set by NORMALSV_BUF_CTRL::_enable */
#define SV_EN_TG (1u << 0)
#define SV_EN_PAK (1u << 2)
#define SV_EN_IMGO (1u << 4)
#define SV_EN_DB (1u << 30)
#define SV_INT_ENABLE 0x31871u
#define SV_INT_SOF (1u << 6)
#define SV_INT_DONE (1u << 12)   /* SW pass1 done, the one stock waits for (waitBufReady, 0x10f930) */
#define SV_INT_ERROR ((1u << 4) | (1u << 5) | MTK_CAM_SV_IMGO_ERROR)
#define SV_INT_OVERRUN (1u << 17)
#define SV_INT_FAULTS (SV_INT_ERROR | SV_INT_OVERRUN)
/* larb13 */
#define LARB_CMD_THRT_CON 0x024u
#define LARB_SW_FLAG 0x040u
#define LARB_OSTDL 0x200u
#define LARB_NONSEC_CON 0x380u
#define LARB_CAMSV_PORT 6u

/* Address, GSIV and SMI port are from the board DT. The stock
 * libcam.halsensor.so maps CAMSV2/4 to mux 5/7. NormalSV _config
 * uses a larger IMGO FIFO and thresholds on CAMSV4 (module 7). */
const MTK_CAMSV_CONFIG MtkCamsvConfig[MtkCamsvCount] = {
    {0x1A092000u, 0x3000u, 391u, 5u, 6u, {0x80000080u, 0x00400030u, 0x00200010u}},
    {0x1A094000u, 0x1000u, 393u, 7u, 8u, {0x80000500u, 0x028001E0u, 0x014000A0u}}
};

#define POLL_STEP_US 10u
#define SCPSYS_POLL_US 1000000u   /* MTK_POLL_TIMEOUT, mtk-scpsys.c:35 */

static int Ready(const MTK_CAM_SOC *C) { return C && C->Signature == SOC_SIGNATURE; }

static MTK_CAM_STATUS Fail(MTK_CAM_SOC *C, MTK_CAM_STATUS S, uint32_t Value)
{
    if (S != MtkCamOk && C->FailedStatus == MtkCamOk) {
        C->FailedStage = C->Stage; C->FailedStatus = S; C->FailedValue = Value;
    }
    return S;
}
static void Stage(MTK_CAM_SOC *C, MTK_CAM_STAGE S) { C->Stage = S; }

static MTK_CAM_STATUS Rd(MTK_CAM_SOC *C, unsigned Region, unsigned Offset, uint32_t *V)
{
    if (C->Io.Read(C->Io.Context, Region, Offset, V)) return MtkCamIoError;
    return *V == 0xFFFFFFFFu ? MtkCamIoError : MtkCamOk;
}
static MTK_CAM_STATUS Wr(MTK_CAM_SOC *C, unsigned Region, unsigned Offset, uint32_t V)
{
    return C->Io.Write(C->Io.Context, Region, Offset, V) ? MtkCamIoError : MtkCamOk;
}
static MTK_CAM_STATUS Rmw(MTK_CAM_SOC *C, unsigned Region, unsigned Offset, uint32_t Clear, uint32_t Set)
{
    uint32_t V; MTK_CAM_STATUS S = Rd(C, Region, Offset, &V);
    if (S != MtkCamOk) return S;
    return Wr(C, Region, Offset, (V & ~Clear) | Set);
}
static MTK_CAM_STATUS LRd(MTK_CAM_SOC *C, unsigned Region, unsigned Offset, uint32_t *V)
{
    if (C->Io.LeaseRead(C->Io.Context, Region, Offset, V)) return MtkCamIoError;
    return *V == 0xFFFFFFFFu ? MtkCamIoError : MtkCamOk;
}
static MTK_CAM_STATUS LWr(MTK_CAM_SOC *C, unsigned Region, unsigned Offset, uint32_t V)
{
    return C->Io.LeaseWrite(C->Io.Context, Region, Offset, V) ? MtkCamIoError : MtkCamOk;
}
/* One field write; Clear ~0 replaces the register without reading it. */
typedef struct { uint16_t Offset; uint32_t Clear, Set; } FIELD;
static MTK_CAM_STATUS Apply(MTK_CAM_SOC *C, unsigned Region, unsigned Base, const FIELD *F, unsigned Count)
{
    MTK_CAM_STATUS S = MtkCamOk; unsigned I;
    for (I = 0; S == MtkCamOk && I < Count; I++)
        S = Fail(C, F[I].Clear == ~0u ? Wr(C, Region, Base + F[I].Offset, F[I].Set)
                                      : Rmw(C, Region, Base + F[I].Offset, F[I].Clear, F[I].Set), Base + F[I].Offset);
    return S;
}
#define APPLY(C, Region, Base, F) Apply(C, Region, Base, F, sizeof(F) / sizeof((F)[0]))

static MTK_CAM_STATUS VerifyFields(MTK_CAM_SOC *C, unsigned Region, unsigned Base, const FIELD *F, unsigned Count)
{
    for (unsigned I = 0; I < Count; ++I) {
        uint32_t V;
        const unsigned Offset = Base + F[I].Offset;
        MTK_CAM_STATUS S = Rd(C, Region, Offset, &V);
        if (S != MtkCamOk) return Fail(C, S, Offset);
        if ((V & F[I].Clear) != F[I].Set) return Fail(C, MtkCamIoError, Offset);
    }
    return MtkCamOk;
}
#define VERIFY(C, Region, Base, F) VerifyFields(C, Region, Base, F, sizeof(F) / sizeof((F)[0]))
/* Polls until (value & Mask) == Want. */
static MTK_CAM_STATUS Poll(MTK_CAM_SOC *C, int Lease, unsigned Region, unsigned Offset,
    uint32_t Mask, uint32_t Want, unsigned TimeoutUs)
{
    uint32_t V = 0; unsigned Waited = 0; MTK_CAM_STATUS S;
    for (;;) {
        S = Lease ? LRd(C, Region, Offset, &V) : Rd(C, Region, Offset, &V);
        if (S != MtkCamOk) return Fail(C, S, V);
        if ((V & Mask) == Want) return MtkCamOk;
        if (Waited >= TimeoutUs) return Fail(C, MtkCamTimeout, V);
        C->Io.DelayUs(C->Io.Context, POLL_STEP_US); Waited += POLL_STEP_US;
    }
}

/* TOPCKGEN mux with a gate bit: select Parent, then ungate; read back. */
typedef struct { uint16_t Cfg; uint8_t Shift, Width, Pdn; uint16_t Update; uint8_t UpdateBit; } TOP_MUX;
static const TOP_MUX CamSel = {0x030, 16, 4, 23, TOP_UPDATE, 10};
static const TOP_MUX SeninfSel[4] = {
    {0x0B0, 16, 3, 23, TOP_UPDATE1, 11}, {0x0B0, 24, 3, 31, TOP_UPDATE1, 12},
    {0x0C0, 0, 3, 7, TOP_UPDATE1, 13}, {0x0C0, 8, 3, 15, TOP_UPDATE1, 14}
};
static const TOP_MUX CamTg[4] = {
    {0x050, 24, 3, 31, TOP_UPDATE, 19}, {0x060, 0, 3, 7, TOP_UPDATE, 20},
    {0x060, 8, 3, 15, TOP_UPDATE, 21}, {0x060, 16, 3, 23, TOP_UPDATE, 22}
};
#define CAM_SEL_273M 8u     /* mainpll_d4_d2: below the lowest CAM DVFS point */
#define SENINF_SEL_208M 2u  /* univpll_d6_d2 */
#define CAMTG_24M 1u        /* univpll_192m_d8 */

static MTK_CAM_STATUS TopMux(MTK_CAM_SOC *C, const TOP_MUX *M, uint32_t Parent)
{
    uint32_t V, Mask = ((1u << M->Width) - 1u) << M->Shift; MTK_CAM_STATUS S;
    S = LRd(C, MtkCamLeaseTopckgen, M->Cfg, &V); if (S != MtkCamOk) return Fail(C, S, V);
    if (((V & Mask) >> M->Shift) != Parent) {
        S = LWr(C, MtkCamLeaseTopckgen, M->Cfg + 8u, Mask);
        if (S == MtkCamOk && Parent) S = LWr(C, MtkCamLeaseTopckgen, M->Cfg + 4u, Parent << M->Shift);
        if (S == MtkCamOk) S = LWr(C, MtkCamLeaseTopckgen, M->Update, 1u << M->UpdateBit);
        if (S != MtkCamOk) return Fail(C, S, V);
    }
    if (V & (1u << M->Pdn)) {
        S = LWr(C, MtkCamLeaseTopckgen, M->Cfg + 8u, 1u << M->Pdn);
        if (S != MtkCamOk) return Fail(C, S, V);
    }
    S = LRd(C, MtkCamLeaseTopckgen, M->Cfg, &V); if (S != MtkCamOk) return Fail(C, S, V);
    if (((V & Mask) >> M->Shift) != Parent || (V & (1u << M->Pdn))) return Fail(C, MtkCamIoError, V);
    return MtkCamOk;
}
static MTK_CAM_STATUS TopGate(MTK_CAM_SOC *C, const TOP_MUX *M)
{
    return LWr(C, MtkCamLeaseTopckgen, M->Cfg + 4u, 1u << M->Pdn);
}

MTK_CAM_STATUS MtkCamSocInitialize(MTK_CAM_SOC *C, const MTK_CAM_SOC_IO *Io)
{
    unsigned I;
    if (!C || !Io || !Io->Read || !Io->Write || !Io->LeaseRead || !Io->LeaseWrite || !Io->DelayUs ||
        (unsigned)Io->Camsv >= MtkCamsvCount)
        return MtkCamInvalid;
    C->Io = *Io; C->Powered = C->Streaming = C->PowerStarted = 0;
    C->MainIsp = C->MainParentReady = 0;
    C->MainPeer = 0;
    C->ReceiverMux = (uint8_t)MtkCamsvConfig[Io->Camsv].Mux;
    C->DmaPhase = MtkCamDmaIdle;
    C->DmaMayWrite = 0;
    C->StartFbcValid = 0;
    for (I = 0; I < 5; I++) C->MclkOn[I] = 0;
    for (I = 0; I < 3; I++) C->CsiTrim[I] = 0;
    C->Stage = C->FailedStage = MtkCamStageNone; C->FailedStatus = MtkCamOk;
    C->FailedValue = C->CamsvStatus = 0;
    C->Stream.Route.Port = 0xFF;
    C->Signature = SOC_SIGNATURE;
    return MtkCamOk;
}

int MtkCamSocSetCsiTrim(MTK_CAM_SOC *C, const uint8_t *Data, uint32_t Bytes)
{
    if (!Ready(C) || C->PowerStarted || C->Powered || C->Streaming ||
        !Data || Bytes != MTK_CAM_CSI_TRIM_BYTES) return 0;
    for (unsigned Port = 0; Port < 3; ++Port) {
        const uint8_t *Word = Data + Port * 4u;
        C->CsiTrim[Port] = (uint32_t)Word[0] | (uint32_t)Word[1] << 8 |
                           (uint32_t)Word[2] << 16 | (uint32_t)Word[3] << 24;
    }
    return 1;
}

static MTK_CAM_STATUS PwrCon(MTK_CAM_SOC *C, uint32_t *Value, uint32_t Clear, uint32_t Set)
{
    *Value = (*Value & ~Clear) | Set;
    return LWr(C, MtkCamLeaseSpm, CAM_PWR_CON, *Value);
}

/* larb13 settings applied by the stock SMI driver on CAM power-on, then the
 * CAMSV ports in physical bypass (MMU_EN clear, bank fields kept). */
static const uint8_t LarbOstdl[12] = {2, 0xc, 0xc, 1, 1, 1, 6, 6, 6, 0x12, 6, 1};

static MTK_CAM_STATUS PowerOn(MTK_CAM_SOC *C, unsigned MainTg)
{
    uint32_t V = 0, S1, S2, Pwr; unsigned I; MTK_CAM_STATUS S;
    if (!Ready(C) || C->Powered || C->PowerStarted) return MtkCamInvalid;
    C->FailedStatus = MtkCamOk;
    C->MainIsp = MainTg != 0;
    C->MainParentReady = 0;
    /* SeninfDrvImp::convertTgEnum2CamMux maps TG1/TG2 to 0/1. */
    C->ReceiverMux = (uint8_t)(MainTg ? MainTg - 1u : MtkCamsvConfig[C->Io.Camsv].Mux);
    uint32_t Clocks = C->MainIsp ? CG_SHARED_CAPTURE : CG_CAPTURE;

    Stage(C, MtkCamStageSpmKey);
    S = LRd(C, MtkCamLeaseSpm, 0, &V); if (S != MtkCamOk) return Fail(C, S, V);
    if (!(V & 1u)) {
        S = LWr(C, MtkCamLeaseSpm, 0, SPM_KEY | (V & 0xFFFFu) | 1u);
        if (S != MtkCamOk) return Fail(C, S, V);
    }
    /* SMI common and the M4U sit in DISP; the display owner keeps it on. */
    Stage(C, MtkCamStageDisplayDomain);
    S = LRd(C, MtkCamLeaseSpm, PWR_STATUS, &S1); if (S != MtkCamOk) return Fail(C, S, S1);
    S = LRd(C, MtkCamLeaseSpm, PWR_STATUS_2ND, &S2); if (S != MtkCamOk) return Fail(C, S, S2);
    if (!(S1 & S2 & DISP_BIT)) return Fail(C, MtkCamNoDisplay, S1);

    Stage(C, MtkCamStageCamClock);
    C->PowerStarted = 1;
    S = TopMux(C, &CamSel, CAM_SEL_273M); if (S != MtkCamOk) return S;

    Stage(C, MtkCamStageCamOn);
    S = LRd(C, MtkCamLeaseSpm, CAM_PWR_CON, &Pwr); if (S != MtkCamOk) return Fail(C, S, Pwr);
    S = PwrCon(C, &Pwr, 0, PWR_ON); if (S != MtkCamOk) return Fail(C, S, Pwr);
    S = Poll(C, 1, MtkCamLeaseSpm, PWR_STATUS, CAM_BIT, CAM_BIT, SCPSYS_POLL_US); if (S != MtkCamOk) return S;
    C->Io.DelayUs(C->Io.Context, 50);
    Stage(C, MtkCamStageCamOn2nd);
    S = PwrCon(C, &Pwr, 0, PWR_ON_2ND); if (S != MtkCamOk) return Fail(C, S, Pwr);
    S = Poll(C, 1, MtkCamLeaseSpm, PWR_STATUS_2ND, CAM_BIT, CAM_BIT, SCPSYS_POLL_US); if (S != MtkCamOk) return S;
    Stage(C, MtkCamStageCamIsolation);
    S = PwrCon(C, &Pwr, PWR_CLK_DIS, 0);
    if (S == MtkCamOk) S = PwrCon(C, &Pwr, PWR_ISO, 0);
    if (S == MtkCamOk) S = PwrCon(C, &Pwr, 0, PWR_RST_B);
    if (S != MtkCamOk) return Fail(C, S, Pwr);
    /* From here the camera blocks are reachable. */
    C->Powered = 1;

    Stage(C, MtkCamStageLarbClock);
    S = Wr(C, MtkCamCamsys, 8, CG_LARB13 | CG_LARB14); if (S != MtkCamOk) return Fail(C, S, 0);
    Stage(C, MtkCamStageSram);
    S = PwrCon(C, &Pwr, PWR_SRAM_PDN, 0); if (S != MtkCamOk) return Fail(C, S, Pwr);
    S = Poll(C, 1, MtkCamLeaseSpm, CAM_PWR_CON, PWR_SRAM_ACK, 0, SCPSYS_POLL_US); if (S != MtkCamOk) return S;
    Stage(C, MtkCamStageBusProtect);
    /* Release in reverse order of the two protection steps. The stock table
     * ignores the acknowledge for this domain. */
    S = LWr(C, MtkCamLeaseInfra, PROT_CLR, 0xAu);
    if (S == MtkCamOk) S = LWr(C, MtkCamLeaseInfra, PROT_CLR, 0x5u);
    if (S != MtkCamOk) return Fail(C, S, 0);

    Stage(C, MtkCamStageCamsysClocks);
    S = Wr(C, MtkCamCamsys, 8, Clocks); if (S != MtkCamOk) return Fail(C, S, 0);
    S = Rd(C, MtkCamCamsys, 0, &V); if (S != MtkCamOk) return Fail(C, S, V);
    if (V & (Clocks | CG_LARB13 | CG_LARB14)) return Fail(C, MtkCamIoError, V);

    Stage(C, MtkCamStageSeninfClock);
    for (I = 0; I < 4; I++) { S = TopMux(C, &SeninfSel[I], SENINF_SEL_208M); if (S != MtkCamOk) return S; }

    /* RAW CAM A/B use the selected LARB16/17's translated ports. */
    if (C->MainIsp) {
        C->MainParentReady = 1;
        return MtkCamOk;
    }
    Stage(C, MtkCamStageSmi);
    for (I = 0; I < 12; I++) {
        S = Wr(C, MtkCamLarb, LARB_OSTDL + 4u * I, LarbOstdl[I]); if (S != MtkCamOk) return Fail(C, S, I);
    }
    S = Wr(C, MtkCamLarb, LARB_CMD_THRT_CON, 0x370256u);
    if (S == MtkCamOk) S = Wr(C, MtkCamLarb, LARB_SW_FLAG, 1u);
    for (I = LARB_CAMSV_PORT; S == MtkCamOk && I < LARB_CAMSV_PORT + 3u; I++) {
        S = Rmw(C, MtkCamLarb, LARB_NONSEC_CON + 4u * I, 1u, 0);
        if (S == MtkCamOk) S = Rd(C, MtkCamLarb, LARB_NONSEC_CON + 4u * I, &V);
        if (S == MtkCamOk && (V & 1u)) S = MtkCamIoError;
    }
    if (S != MtkCamOk) return Fail(C, S, V);
    return MtkCamOk;
}

MTK_CAM_STATUS MtkCamSocPowerOn(MTK_CAM_SOC *C)
{
    if (!Ready(C) || C->MainPeer) return MtkCamInvalid;
    return PowerOn(C, 0);
}

MTK_CAM_STATUS MtkCamSocPowerOnMain(MTK_CAM_SOC *C, unsigned Tg)
{
    if (!Ready(C) || Tg < 1 || Tg > 2 || C->Powered || C->PowerStarted)
        return MtkCamInvalid;
    const MTK_CAM_SOC *Peer = C->MainPeer;
    if (!Peer || !Peer->PowerStarted) return PowerOn(C, Tg);
    if (!Peer->MainParentReady || Peer->ReceiverMux == Tg - 1u) return MtkCamInvalid;

    uint32_t S1 = 0, S2 = 0;
    Stage(C, MtkCamStageCamOn);
    MTK_CAM_STATUS Status = LRd(C, MtkCamLeaseSpm, PWR_STATUS, &S1);
    if (Status == MtkCamOk) Status = LRd(C, MtkCamLeaseSpm, PWR_STATUS_2ND, &S2);
    if (Status != MtkCamOk) return Fail(C, Status, S1 | S2);
    if (!(S1 & S2 & CAM_BIT)) return Fail(C, MtkCamIoError, S1 | S2);

    C->MainIsp = C->MainParentReady = 1;
    C->ReceiverMux = (uint8_t)(Tg - 1u);
    C->Powered = C->PowerStarted = 1;
    C->FailedStatus = MtkCamOk;
    return MtkCamOk;
}

MTK_CAM_STATUS MtkCamSocLinkMain(MTK_CAM_SOC *A, MTK_CAM_SOC *B)
{
    if (!Ready(A) || !Ready(B) || A == B || A->Powered || B->Powered ||
        A->PowerStarted || B->PowerStarted || A->Streaming || B->Streaming ||
        A->MainPeer || B->MainPeer || A->DmaMayWrite || B->DmaMayWrite ||
        A->Stream.Route.Port != 0xFF || B->Stream.Route.Port != 0xFF ||
        A->Io.Read != B->Io.Read || A->Io.Write != B->Io.Write ||
        A->Io.LeaseRead != B->Io.LeaseRead || A->Io.LeaseWrite != B->Io.LeaseWrite)
        return MtkCamInvalid;
    A->MainPeer = B;
    B->MainPeer = A;
    return MtkCamOk;
}

/* set_bus_protection (mtk-scpsys.c:427): set until the enable reads back, at
 * most 11 times, then the acknowledge. */
static MTK_CAM_STATUS Protect(MTK_CAM_SOC *C, uint32_t Mask)
{
    uint32_t V = 0; unsigned Try; MTK_CAM_STATUS S;
    for (Try = 0; Try <= 10; Try++) {
        S = LWr(C, MtkCamLeaseInfra, PROT_SET, Mask);
        if (S == MtkCamOk) S = LRd(C, MtkCamLeaseInfra, PROT_EN, &V);
        if (S != MtkCamOk) return Fail(C, S, V);
        if ((V & Mask) == Mask) break;
    }
    return Poll(C, 1, MtkCamLeaseInfra, PROT_STA, Mask, Mask, SCPSYS_POLL_US);
}

/* The clocks of the camera blocks, then scpsys_power_off (mtk-scpsys.c:792):
 * bus protection (825), SRAM (835), the larb clocks (840), isolation, reset
 * and clock disable (879-889), power (892, 905), the domain clock (919).
 * Like stock it ends at the first step that fails, and a protection step
 * that a running domain does not acknowledge releases what was set
 * (scpsys_bus_protect_enable, 566). PowerStarted then stays set for a later
 * call. That call begins with the status of the domain, because the camera
 * blocks answer only while it is fully on, and the lease is refused while
 * its provider sleeps. */
MTK_CAM_STATUS MtkCamSocPowerOff(MTK_CAM_SOC *C)
{
    uint32_t Pwr = 0, S1 = 0, S2 = 0; unsigned I; int On; MTK_CAM_STATUS S;
    if (!Ready(C) || C->Streaming || C->Stream.Route.Port != 0xFF) return MtkCamInvalid;
    if (!C->PowerStarted) return MtkCamOk;
    Stage(C, MtkCamStagePowerOff);
    if (C->MainPeer && C->MainPeer->PowerStarted) {
        S = LRd(C, MtkCamLeaseSpm, PWR_STATUS, &S1);
        if (S == MtkCamOk) S = LRd(C, MtkCamLeaseSpm, PWR_STATUS_2ND, &S2);
        if (S != MtkCamOk) return Fail(C, S, S1 | S2);
        const uint32_t Raw = (1u << 24) << C->ReceiverMux;
        if ((S1 | S2) & Raw) return Fail(C, MtkCamInvalid, S1 | S2);
        C->Powered = C->PowerStarted = C->MainParentReady = 0;
        return MtkCamOk;
    }
    C->MainParentReady = 0;
    S = LRd(C, MtkCamLeaseSpm, PWR_STATUS, &S1);
    if (S == MtkCamOk) S = LRd(C, MtkCamLeaseSpm, PWR_STATUS_2ND, &S2);
    if (S != MtkCamOk) return Fail(C, S, S1);
    /* The raw domains are children of CAM. Their owner must finish
     * retiring DMA and power both acknowledgements down first. */
    if (C->MainIsp && ((S1 | S2) & CAM_RAW_BITS)) return Fail(C, MtkCamInvalid, S1 | S2);
    if (!((S1 | S2) & CAM_BIT)) {
        C->Powered = 0;
        C->DmaMayWrite = 0;
    }
    On = C->Powered && (S1 & S2 & CAM_BIT);
    if (On) S = Wr(C, MtkCamCamsys, 4, C->MainIsp ? CG_SHARED_CAPTURE : CG_CAPTURE);
    for (I = 0; S == MtkCamOk && I < 4; I++) S = TopGate(C, &SeninfSel[I]);
    if (S != MtkCamOk) return Fail(C, S, I);

    S = Protect(C, 0x5u);
    if (S == MtkCamOk && (S = Protect(C, 0xAu)) != MtkCamOk && On) LWr(C, MtkCamLeaseInfra, PROT_CLR, 0xAu);
    if (S != MtkCamOk) {
        if (On) LWr(C, MtkCamLeaseInfra, PROT_CLR, 0x5u);
        return S;
    }
    S = LRd(C, MtkCamLeaseSpm, CAM_PWR_CON, &Pwr);
    if (S == MtkCamOk) S = PwrCon(C, &Pwr, 0, PWR_SRAM_PDN);
    if (S != MtkCamOk) return Fail(C, S, Pwr);
    S = Poll(C, 1, MtkCamLeaseSpm, CAM_PWR_CON, PWR_SRAM_ACK, PWR_SRAM_ACK, SCPSYS_POLL_US); if (S != MtkCamOk) return S;
    if (On) S = Wr(C, MtkCamCamsys, 4, CG_LARB13 | CG_LARB14);
    if (S == MtkCamOk) S = LRd(C, MtkCamLeaseSpm, CAM_PWR_CON, &Pwr);
    if (S != MtkCamOk) return Fail(C, S, Pwr);
    C->Powered = 0;
    S = PwrCon(C, &Pwr, 0, PWR_ISO);
    if (S == MtkCamOk) S = PwrCon(C, &Pwr, PWR_RST_B, 0);
    if (S == MtkCamOk) S = PwrCon(C, &Pwr, 0, PWR_CLK_DIS);
    if (S == MtkCamOk) S = PwrCon(C, &Pwr, PWR_ON, 0);
    if (S != MtkCamOk) return Fail(C, S, Pwr);
    S = Poll(C, 1, MtkCamLeaseSpm, PWR_STATUS, CAM_BIT, 0, SCPSYS_POLL_US); if (S != MtkCamOk) return S;
    S = PwrCon(C, &Pwr, PWR_ON_2ND, 0); if (S != MtkCamOk) return Fail(C, S, Pwr);
    S = Poll(C, 1, MtkCamLeaseSpm, PWR_STATUS_2ND, CAM_BIT, 0, SCPSYS_POLL_US); if (S != MtkCamOk) return S;
    C->DmaMayWrite = 0;
    S = TopGate(C, &CamSel); if (S != MtkCamOk) return Fail(C, S, Pwr);
    C->PowerStarted = 0;
    return MtkCamOk;
}

MTK_CAM_STATUS MtkCamSocMclk(MTK_CAM_SOC *C, unsigned Tg, int On)
{
    MTK_CAM_STATUS S;
    if (!Ready(C) || Tg < 1 || Tg > 4) return MtkCamInvalid;
    Stage(C, MtkCamStageMclk);
    S = On ? TopMux(C, &CamTg[Tg - 1], CAMTG_24M) : TopGate(C, &CamTg[Tg - 1]);
    if (S == MtkCamOk) C->MclkOn[Tg] = On != 0;
    return Fail(C, S, Tg);
}

/* Bytes of a line as IMGO writes it (_queryXsize_imgo, 0x1b61ac). */
static uint32_t LineBytes(const MTK_CAM_STREAM *T) { return (T->Width * 10u / 8u + 7u) & ~7u; }

MTK_CAM_STATUS MtkCamSocValidate(const MTK_CAM_STREAM *T)
{
    const MTK_CAM_ROUTE *R;
    if (!T) return MtkCamInvalid;
    R = &T->Route;
    if (R->Port > 2 || (R->Lanes != 1 && R->Lanes != 2 && R->Lanes != 4)) return MtkCamInvalid;
    if (T->Width < 64 || T->Width > 8192 || T->Height < 64 || T->Height > 8192 || (T->Width & 7)) return MtkCamInvalid;
    /* The SENINF horizontal crop has 8-pixel granularity. */
    if ((T->GrabX & 7u) || T->GrabX > 8192u - T->Width || T->TwoPixels > 1 ||
        T->SkipLeader > 1 || T->Height + T->SkipLeader > 8192u) return MtkCamInvalid;
    if (T->Stride & 15u || T->Stride < LineBytes(T) || T->Stride > 0xFFF0u) return MtkCamInvalid;
    if (T->DataType != 0x2B || !T->LaneMbps || T->LaneMbps > 2500) return MtkCamInvalid;
    return MtkCamOk;
}

typedef struct {
    uint32_t MuxMode, TgMode, Packer, StrideMode;
} CAM_PIXEL_CLOCK;

/* One set of hardware values for each SENINF/CAMSV bus width. The CAM
 * mux checker, TG input and RAW10 packer must all use that same width. */
static const CAM_PIXEL_CLOCK PixelClock[] = {
    [0] = { 2u, 0x00012000u, 0x49u, 0x08070000u },
    [1] = { 1u, 0x00010002u, 0x29u, 0x08030000u }
};

/* One half of the port's analog PHY before power-on: phyA_init (0x5c3a0),
 * then phyA_setting (0x5cda0) for one 4-lane port. ANA_2..4 carry the
 * termination trim of a part without one in its eFuse. */
static const FIELD PhyInit[] = {
    {ANA_1, 0x00070F77u, 0x00020844u}, {ANA_5, 0x0000FF7Fu, 0x00000077u}, {ANA_9, 0xFFFF0000u, 0x30030000u},
    {ANA_SETTING_0, 0x00030000u, 0x00020000u}, {ANA_2, 0x77031F1Fu, 0x44001010u}, {ANA_3, 0x00001F1Fu, 0x00001010u},
    {ANA_4, 0x00001F1Fu, 0x00001010u}, {ANA_0, 0x00600000u, 0}, {ANA_6, 0x3F3F3F3Fu, 0x00090909u},
    {ANA_7, 0x3F3F3F3Fu, 0x00090909u}
};
static const FIELD PhySetting[] = {
    {ANA_0, 0x00107700u, 0x00000700u}, {ANA_5, 0x0000FF7Fu, 0x00000045u}
};
/* dphy_setting (0x5d980): lanes of a 4-lane port, also with fewer in use. */
static const FIELD LaneSetting[] = {
    {DPHY_LANE_SELECT, 0x00777707u, 0x00403102u}, {DPHY_LANE_EN, 0x00000F03u, 0x00000F01u}, {DPHY_LANE_SELECT, 0, 1u << 31}
};
/* SeninfDrvImp::Efuse (0x5af70), which phyA_init ends with (0x5c620): the
 * trim word of the port holds six 5-bit codes, for ANA_2, ANA_3 and ANA_4 of
 * half A from bit 27 down and of half B from bit 12 down; each goes into both
 * fields of its register. A zero word is not applied. */
static MTK_CAM_STATUS PhyTrim(MTK_CAM_SOC *C, unsigned B, uint32_t Word)
{
    MTK_CAM_STATUS S = MtkCamOk; unsigned I;
    for (I = 0; Word && S == MtkCamOk && I < 6; I++) {
        uint32_t Code = (Word >> (27u - 5u * I)) & 0x1Fu;
        S = Rmw(C, MtkCamPhy, B + (I / 3u) * ANA_HALF_B + ANA_2 + 4u * (I % 3u), 0x1F1Fu, Code | (Code << 8));
    }
    return S;
}
/* phyA_power_on (0x5a080) */
static MTK_CAM_STATUS PhyPower(MTK_CAM_SOC *C, unsigned B)
{
    MTK_CAM_STATUS S = Rmw(C, MtkCamPhy, B + ANA_8, 0x3Fu << 16, 0);
    if (S == MtkCamOk) S = Rmw(C, MtkCamPhy, B + ANA_0, 3u, 0);
    if (S != MtkCamOk) return S;
    C->Io.DelayUs(C->Io.Context, 200);
    S = Rmw(C, MtkCamPhy, B + ANA_0, 0, 1u); if (S != MtkCamOk) return S;
    C->Io.DelayUs(C->Io.Context, 30);
    S = Rmw(C, MtkCamPhy, B + ANA_0, 0, 2u); if (S != MtkCamOk) return S;
    C->Io.DelayUs(C->Io.Context, 1);
    S = Rmw(C, MtkCamPhy, B + ANA_8, 0, 0x3Fu << 16);
    C->Io.DelayUs(C->Io.Context, 1);
    return S;
}
static MTK_CAM_STATUS PhyOff(MTK_CAM_SOC *C, unsigned B)
{
    MTK_CAM_STATUS S = Rmw(C, MtkCamPhy, B + ANA_8, 0x3Fu << 16, 0);
    if (S == MtkCamOk) S = Rmw(C, MtkCamPhy, B + ANA_0, 3u, 0);
    return S;
}

/* Data lanes: settle, trail and prepare time. The stock HAL writes 0x20, 0x17
 * and 2 (dphy_init, 0x5e240) for SENINF at 286 MHz: the preloader puts its
 * muxes on NPUPLL (CLK_CFG_10/11, clk-mt6789.c seninf_parents). SENINF runs
 * from a 208 MHz tap of UNIVPLL here, which the sensor clock needs anyway,
 * so settle and trail are the same 112 ns and 80 ns in 208 MHz clocks. Bit 29
 * (trail enable) is set below 800 Mbps. */
#define DATA_LANE_TIMING ((0x17u << 16) | (0x11u << 8) | 2u)
#define DATA_LANE_TRAIL_EN (1u << 29)

typedef struct {
    unsigned Port, Seninf, CsiBase, PhyBase, Mux;
    uint32_t LaneMask, DataType, PhyTiming;
    const CAM_PIXEL_CLOCK *Clock;
} CAM_RECEIVER_PATH;

static MTK_CAM_STATUS AcknowledgeReceiver(MTK_CAM_SOC *C, unsigned Offset)
{
    uint32_t Status;
    MTK_CAM_STATUS S = Rd(C, MtkCamSeninf, Offset, &Status);
    if (S == MtkCamOk && Status) S = Wr(C, MtkCamSeninf, Offset, Status);
    return Fail(C, S, Offset);
}

/* Keep the port detached while resetting the CSI packet engine and filters.
 * CSI2_IRQ_STATUS and MUX_IRQ_STATUS use write-one-to-clear (vendor
 * imgsensor seninf.c debug dump); leave other ports' status alone. */
static MTK_CAM_STATUS ResetReceiver(MTK_CAM_SOC *C, const CAM_RECEIVER_PATH *P)
{
    const FIELD Isolate[] = {
        {MUX_CTRL_0, 1u, 0}, {CSI2_EN, ~0u, 0}, {SENINF_CTRL, 1u, 0}, {CSI2_CTRL, 1u, 1u << 4}
    };
    MTK_CAM_STATUS S;
    unsigned Base = P->CsiBase;

    Stage(C, MtkCamStageCsiReset);
    S = Rmw(C, MtkCamSeninf, CAM_MUX_EN, 1u << P->Mux, 0);
    if (S == MtkCamOk) S = APPLY(C, MtkCamSeninf, Base, Isolate);
    if (S == MtkCamOk) {
        C->Io.DelayUs(C->Io.Context, 1);
        S = Rmw(C, MtkCamSeninf, Base + CSI2_CTRL, 1u << 4, 0);
    }
    if (S == MtkCamOk) S = AcknowledgeReceiver(C, Base + CSI2_IRQ_STATUS);
    if (S == MtkCamOk) S = AcknowledgeReceiver(C, Base + MUX_IRQ_STATUS);
    for (unsigned I = 0; S == MtkCamOk && I < 8; ++I)
        S = Fail(C, Wr(C, MtkCamSeninf, Base + CSI2_S0_DI_CTRL + 4u * I, 0), Base + CSI2_S0_DI_CTRL + 4u * I);
    for (unsigned I = 0; S == MtkCamOk && I < 4; ++I)
        S = Fail(C, Wr(C, MtkCamSeninf, Base + CSI2_CH0_CTRL + 4u * I, 0), Base + CSI2_CH0_CTRL + 4u * I);
    /* Stock CSI setup: VC0 with the selected RAW type, group S0 on channel 0. */
    if (S == MtkCamOk) S = Wr(C, MtkCamSeninf, Base + CSI2_S0_DI_CTRL, 0x11u | (P->DataType << 16));
    if (S == MtkCamOk) S = Wr(C, MtkCamSeninf, Base + CSI2_CH0_CTRL, 1u << 8);
    return Fail(C, S, Base);
}

static MTK_CAM_STATUS LoadPhySettings(MTK_CAM_SOC *C, const CAM_RECEIVER_PATH *P)
{
    unsigned Phy = P->PhyBase;
    MTK_CAM_STATUS S;

    Stage(C, MtkCamStagePhy);
    S = APPLY(C, MtkCamPhy, Phy, PhyInit);
    if (S == MtkCamOk) S = APPLY(C, MtkCamPhy, Phy + ANA_HALF_B, PhyInit);
    if (S == MtkCamOk) S = PhyTrim(C, Phy, C->CsiTrim[P->Port]);
    for (unsigned I = 0; S == MtkCamOk && I < 4; ++I)
        S = Rmw(C, MtkCamPhy, Phy + DPHY_DATA_LANE0 + 4u * I, DATA_LANE_TRAIL_EN | 0xFFFFFFu, P->PhyTiming);
    for (unsigned I = 0; S == MtkCamOk && I < 2; ++I)
        S = Rmw(C, MtkCamPhy, Phy + DPHY_CLOCK_LANE0 + 4u * I, 0xFFu << 16, 0);
    if (S == MtkCamOk) S = Rmw(C, MtkCamPhy, Phy + 0x3018u, 0, 1u << 4);
    return Fail(C, S, Phy);
}

static MTK_CAM_STATUS EnableReceiver(MTK_CAM_SOC *C, const CAM_RECEIVER_PATH *P)
{
    /* csi2_setting (0x5ba00), top_setting (0x5bc70). Select D-PHY before
     * releasing the lane and packet logic. The sensor is still in standby. */
    static const FIELD CsiInit[] = {
        {CSI2_DBG_CTRL, 0, 1u << 17}, {CSI2_RESYNC_MERGE, 0, 1u << 8},
        {CSI2_OPT, 1u, 0}, {CSI2_HDR_MODE_0, 0x7FFu, 0}
    };
    static const FIELD CsiEnable[] = {{CSI2_CTRL, 0, 1u}, {SENINF_CTRL, 0, 1u}};
    MTK_CAM_STATUS S;
    unsigned Base = P->CsiBase, Phy = P->PhyBase;

    Stage(C, MtkCamStageCsi);
    S = APPLY(C, MtkCamSeninf, Base, CsiInit);
    if (S == MtkCamOk) S = Rmw(C, MtkCamSeninf, TOP_PHY_CTRL + 4u * P->Port, 3u, 1u);
    if (S == MtkCamOk) S = Wr(C, MtkCamSeninf, Base + CSI2_EN, P->LaneMask);
    if (S == MtkCamOk) S = APPLY(C, MtkCamSeninf, Base, CsiEnable);
    if (S != MtkCamOk) return Fail(C, S, Base);

    Stage(C, MtkCamStagePhy);
    S = APPLY(C, MtkCamPhy, Phy, PhySetting);
    if (S == MtkCamOk) S = Rmw(C, MtkCamPhy, Phy + ANA_0, 0, 1u << 14);
    if (S == MtkCamOk) S = APPLY(C, MtkCamPhy, Phy + ANA_HALF_B, PhySetting);
    if (S == MtkCamOk) S = PhyPower(C, Phy);
    if (S == MtkCamOk) S = PhyPower(C, Phy + ANA_HALF_B);
    if (S == MtkCamOk) S = APPLY(C, MtkCamPhy, Phy, LaneSetting);
    return Fail(C, S, Phy);
}

static MTK_CAM_STATUS AttachReceiver(MTK_CAM_SOC *C, const CAM_RECEIVER_PATH *P, const MTK_CAM_STREAM *T)
{
    static const FIELD MuxInit[] = {
        {MUX_OPT, 3u << 16, 0}, {MUX_CTRL_0, 0, 6u}, {MUX_CTRL_0, 6u, 0}
    };
    unsigned Base = P->CsiBase, N = P->Mux, Sen = P->Seninf;
    unsigned Step = 8u * (Sen % 4u);
    MTK_CAM_STATUS S;

    Stage(C, MtkCamStageSeninfMux);
    S = Rmw(C, MtkCamSeninf, Base + MUX_CTRL_1, 0x30Fu | MUX_CROP_EN,
            8u | (P->Clock->MuxMode << 8));
    if (S == MtkCamOk) S = APPLY(C, MtkCamSeninf, Base, MuxInit);
    /* setSeninfMuxCrop uses inclusive eight-pixel groups. Program and
     * check the window after the reset so the TG sees the DMA line width. */
    if (S == MtkCamOk && T->GrabX) {
        uint32_t First = T->GrabX / 8u;
        uint32_t Last = First + T->Width / 8u - 1u;
        const FIELD Crop[] = {
            {MUX_CROP_PIX_CTRL, 0x0FFF0FFFu, First | (Last << 16)},
            {MUX_CTRL_1, MUX_CROP_EN, MUX_CROP_EN}
        };
        S = APPLY(C, MtkCamSeninf, Base, Crop);
        if (S == MtkCamOk) S = VERIFY(C, MtkCamSeninf, Base, Crop);
    }
    if (S == MtkCamOk) S = Rmw(C, MtkCamSeninf, TOP_MUX_CTRL + 4u * (Sen / 4u), 0xFu << Step, Sen << Step);
    if (S == MtkCamOk) S = Rmw(C, MtkCamSeninf, Base + MUX_CTRL_0, 0, 1u);
    if (S != MtkCamOk) return Fail(C, S, Base);

    Stage(C, MtkCamStageCamMux);
    Step = 8u * (N % 4u);
    S = Rmw(C, MtkCamSeninf, CAM_MUX_CTRL + 4u * (N / 4u), 0xFu << Step, Sen << Step);
    if (S == MtkCamOk) S = Wr(C, MtkCamSeninf, CAM_MUX_OPT + 4u * N, 3u | (P->DataType << 16));
    /* setCamMuxChkPixelMode (0x5b510): use the same pixel clock width. */
    if (S == MtkCamOk) S = Rmw(C, MtkCamSeninf, CAM_MUX_CHK_CTL_0 + 0x10u * N, 3u, P->Clock->MuxMode);
    if (S == MtkCamOk) S = Wr(C, MtkCamSeninf, CAM_MUX_IRQ_STATUS, 3u << (2u * N));
    if (S == MtkCamOk) S = Rmw(C, MtkCamSeninf, CAM_MUX_EN, 0, 1u << N);
    if (S != MtkCamOk) return Fail(C, S, CAM_MUX_CTRL);

    /* These route fields are readable with the sensor stopped. A write
     * dropped by a clock-gated block must not reach the DMA setup. */
    const FIELD CsiProof[] = {
        {CSI2_EN, 0xFu, P->LaneMask}, {CSI2_CTRL, 1u, 1u}, {SENINF_CTRL, 1u, 1u},
        {MUX_CTRL_0, 1u, 1u},
        {MUX_CTRL_1, 0x30Fu | MUX_CROP_EN, 8u | (P->Clock->MuxMode << 8) | (T->GrabX ? MUX_CROP_EN : 0u)}
    };
    const FIELD MuxProof[] = {
        {CAM_MUX_CTRL + 4u * (N / 4u), 0xFu << Step, Sen << Step},
        {CAM_MUX_EN, 1u << N, 1u << N},
        {CAM_MUX_OPT + 4u * N, 0x003F0003u, 3u | (P->DataType << 16)},
        {CAM_MUX_CHK_CTL_0 + 0x10u * N, 3u, P->Clock->MuxMode}
    };
    S = VERIFY(C, MtkCamSeninf, Base, CsiProof);
    if (S == MtkCamOk) S = VERIFY(C, MtkCamSeninf, 0, MuxProof);
    return S;
}

MTK_CAM_STATUS MtkCamSocStartReceiver(MTK_CAM_SOC *C, const MTK_CAM_STREAM *T)
{
    if (!Ready(C) || !C->Powered || C->DmaMayWrite || C->DmaPhase != MtkCamDmaIdle ||
        C->Stream.Route.Port != 0xFF || MtkCamSocValidate(T) != MtkCamOk) return MtkCamInvalid;
    if (C->MainPeer && C->MainPeer->Stream.Route.Port != 0xFF &&
        (C->MainPeer->Stream.Route.Port == T->Route.Port ||
         C->MainPeer->ReceiverMux == C->ReceiverMux))
        return MtkCamInvalid;

    const CAM_RECEIVER_PATH P = {
        .Port = T->Route.Port,
        .Seninf = T->Route.Port * 2u,
        .CsiBase = T->Route.Port * 0x2000u,
        .PhyBase = T->Route.Port * 0x4000u,
        .Mux = C->ReceiverMux,
        .LaneMask = (1u << T->Route.Lanes) - 1u,
        .DataType = T->DataType,
        .PhyTiming = DATA_LANE_TIMING | (T->LaneMbps < 800u ? DATA_LANE_TRAIL_EN : 0u),
        .Clock = &PixelClock[T->TwoPixels]
    };
    C->FailedStatus = MtkCamOk;
    C->Stream = *T; /* Stop can now unwind even a partial receiver setup. */
    MTK_CAM_STATUS S = ResetReceiver(C, &P);
    if (S == MtkCamOk) S = LoadPhySettings(C, &P);
    if (S == MtkCamOk) S = EnableReceiver(C, &P);
    if (S == MtkCamOk) S = AttachReceiver(C, &P, T);
    return S;
}

static MTK_CAM_STATUS CamsvReset(MTK_CAM_SOC *C)
{
    MTK_CAM_STATUS S, Idle;
    Stage(C, MtkCamStageCamsvReset);
    S = Wr(C, MtkCamCamsv, SV_SW_CTL, 0);
    if (S == MtkCamOk) S = Wr(C, MtkCamCamsv, SV_SW_CTL, 1);
    if (S != MtkCamOk) return Fail(C, S, 0);
    /* The reset follows even when the DMA does not report idle within 3 ms
     * (isp_6s/camera_isp.c ISP_StopSVHW). */
    Idle = Poll(C, 0, MtkCamCamsv, SV_SW_CTL, 3u, 3u, 3000);
    S = Wr(C, MtkCamCamsv, SV_SW_CTL, 4);
    if (S == MtkCamOk) S = Wr(C, MtkCamCamsv, SV_SW_CTL, 0);
    return S != MtkCamOk ? Fail(C, S, 0) : Idle;
}

static int BufferFits(const MTK_CAM_STREAM *T, uint32_t Address)
{
    return Address && !(Address & 15u) &&
        (uint64_t)Address + (uint64_t)T->Stride * T->Height + MTK_CAM_FRAME_HEADER_BYTES <= 0x100000000ull;
}

static MTK_CAM_STATUS ReadCaptureRegister(MTK_CAM_SOC *C, unsigned Offset, uint32_t *Value)
{
    return Fail(C, Rd(C, MtkCamCamsv, Offset, Value), Offset);
}

static MTK_CAM_STATUS WriteCaptureRegister(MTK_CAM_SOC *C, unsigned Offset, uint32_t Value)
{
    return Fail(C, Wr(C, MtkCamCamsv, Offset, Value), Offset);
}

static MTK_CAM_STATUS EnableCaptureClocks(MTK_CAM_SOC *C)
{
    /* NORMALSV_TOP_CTRL::_enable enables TG, PAK and IMGO separately.
     * The clocks must be running for the reset and FBC checks. */
    static const FIELD Clocks[] = {
        {SV_CLK_EN, 0, 1u}, {SV_CLK_EN, 0, 1u << 2}, {SV_CLK_EN, 0, 1u << 15}
    };
    return APPLY(C, MtkCamCamsv, 0, Clocks);
}

static MTK_CAM_STATUS CaptureLayout(MTK_CAM_SOC *C, int ReadBack)
{
    const MTK_CAM_STREAM *T = &C->Stream;
    const CAM_PIXEL_CLOCK *Clock = &PixelClock[T->TwoPixels];
    const FIELD Layout[] = {
        {SV_TG_GRAB_PXL, ~0u, T->Width << 16},
        {SV_TG_GRAB_LIN, ~0u, T->SkipLeader | ((T->Height + T->SkipLeader) << 16)},
        {SV_FMT_SEL, ~0u, 1u}, {SV_PAK, 0x7Fu, Clock->Packer},
        {SV_IMGO_OFST, ~0u, 0}, {SV_IMGO_CROP, ~0u, 0},
        {SV_IMGO_XSIZE, ~0u, LineBytes(T) - 1u}, {SV_IMGO_YSIZE, ~0u, T->Height - 1u},
        {SV_IMGO_STRIDE, ~0u, T->Stride | Clock->StrideMode}
    };
    if (ReadBack) return VERIFY(C, MtkCamCamsv, 0, Layout);
    return APPLY(C, MtkCamCamsv, 0, Layout);
}

/* CAMSV registers, timing and stride all describe the same RAW10 window.
 * Program the whole window with the viewfinder, interrupt and IMGO closed. */
static MTK_CAM_STATUS ConfigureCapture(MTK_CAM_SOC *C)
{
    const CAM_PIXEL_CLOCK *Clock = &PixelClock[C->Stream.TwoPixels];
    const MTK_CAMSV_CONFIG *Dma = &MtkCamsvConfig[C->Io.Camsv];
    const FIELD Quiescent[] = {
        {SV_MODULE_EN, 0x31FF0048u | SV_EN_DB | SV_EN_IMGO | SV_EN_PAK | SV_EN_TG, 0},
        {SV_TG_SEN_MODE, 0x00062003u, Clock->TgMode},
        {SV_TG_SUB_PERIOD, ~0u, 0}, {SV_TG_VF_CON, 3u, 0},
        {0x05Cu, 1u, 0}, {0x058u, 0x80u, 0}, {0x2D0u, 0x1F0000u, 0x0E0000u},
        {SV_FH_EN, ~0u, 0}, {0x7B0u, 1u << 31, 0}, {0x7C4u, ~0u, ~0u},
        {0x418u, 0, 0x61000000u},
        {SV_IMGO_CON, ~0u, Dma->ImgoCon[0]},
        {SV_IMGO_CON2, ~0u, Dma->ImgoCon[1]},
        {SV_IMGO_CON3, ~0u, Dma->ImgoCon[2]}
    };
    MTK_CAM_STATUS S = APPLY(C, MtkCamCamsv, 0, Quiescent);
    if (S == MtkCamOk) S = CaptureLayout(C, 0);
    if (S != MtkCamOk) return S;

    /* The FBC counter reset has its own pulse (isp_6s FBC_CTRL_1).
     * Start from the observed zero register, before supplying an address.
     * CAMSV can accept the strobe only with its internal clocks running. */
    Stage(C, MtkCamStageCamsvPrime);
    S = WriteCaptureRegister(C, SV_FBC_CTL1, SV_FBC_MODE | SV_FBC_RESET);
    if (S == MtkCamOk) S = WriteCaptureRegister(C, SV_FBC_CTL1, SV_FBC_MODE);
    if (S == MtkCamOk) S = ReadCaptureRegister(C, SV_FBC_CTL2, &C->StartFbc[MtkCamFbcAfterReset]);
    if (S != MtkCamOk) return S;
    C->StartFbcValid |= 1u << MtkCamFbcAfterReset;
    if (C->StartFbc[MtkCamFbcAfterReset]) return Fail(C, MtkCamIoError, C->StartFbc[MtkCamFbcAfterReset]);

    /* Make the writers available with the viewfinder still disabled.
     * Address registers are written and checked before enabling shadowing. */
    static const FIELD Writers[] = {
        {SV_TG_SEN_MODE, 0, 1u},
        {SV_FBC_CTL1, 0, SV_FBC_EN},
        {SV_FBC_CTL1, 0, SV_FBC_IMGO_FIELD},
        {SV_FH_EN, ~0u, 1u},
        {SV_MODULE_EN, 0, SV_EN_TG | SV_EN_PAK | SV_EN_IMGO}
    };
    S = APPLY(C, MtkCamCamsv, 0, Writers);
    return S == MtkCamOk ? CaptureLayout(C, 1) : S;
}

/* Power and reset the DMA engine, set the static register bank, then submit
 * the first buffer with the sensor in standby and the viewfinder disabled. */
MTK_CAM_STATUS MtkCamSocPrepareCapture(MTK_CAM_SOC *C, uint32_t Address, MTK_CAM_DMA_SAMPLE *Sample)
{
    if (!Ready(C)) return MtkCamInvalid;
    const MTK_CAM_STREAM *T = &C->Stream;
    if (C->MainIsp || !C->Powered || C->DmaPhase != MtkCamDmaIdle || MtkCamSocValidate(T) != MtkCamOk ||
        !Sample || !BufferFits(T, Address)) return MtkCamInvalid;

    C->DmaPhase = MtkCamDmaProgramming;
    C->DmaMayWrite = 1;
    C->MaskedErrors = C->CaptureErrors = C->CamsvStatus = 0;
    C->FirstDmaFault = (MTK_CAM_DMA_FAULT){0};
    C->ExtraInputLine = 0;
    C->StartFbcValid = 0;
    Stage(C, MtkCamStageCamsv);
    MTK_CAM_STATUS S = WriteCaptureRegister(C, SV_INT_EN, 0);
    if (S == MtkCamOk) S = Fail(C, Rmw(C, MtkCamCamsv, SV_TG_VF_CON, 3u, 0), SV_TG_VF_CON);
    if (S == MtkCamOk) S = EnableCaptureClocks(C);
    if (S == MtkCamOk) S = CamsvReset(C);
    if (S != MtkCamOk) return S;

    Stage(C, MtkCamStageCamsv);
    S = EnableCaptureClocks(C);
    if (S == MtkCamOk) S = ConfigureCapture(C);
    if (S != MtkCamOk) return S;

    C->DmaPhase = MtkCamDmaArmed;
    return MtkCamSocArm(C, Address, Sample);
}

static int FirstBufferState(uint32_t Fbc)
{
    /* Some controllers account for the address immediately; others wait for
     * the first SOF. Neither can have retired a buffer before the gate. */
    const uint32_t Submitted = MtkCamFbcReadCount(Fbc);
    return Submitted <= 1u && !MtkCamFbcWriteCount(Fbc) &&
        MtkCamFbcQueued(Fbc) <= Submitted && !(Fbc >> 25);
}

MTK_CAM_STATUS MtkCamSocEnableCapture(MTK_CAM_SOC *C)
{
    uint32_t Latched;
    if (!Ready(C) || !C->Powered || C->DmaPhase != MtkCamDmaArmed ||
        !(C->StartFbcValid & (1u << MtkCamFbcAfterArm))) return MtkCamInvalid;

    Stage(C, MtkCamStageCamsvPrime);
    MTK_CAM_STATUS S = ReadCaptureRegister(C, SV_FBC_CTL2, &C->StartFbc[MtkCamFbcBeforeView]);
    if (S == MtkCamOk) {
        const uint32_t Armed = C->StartFbc[MtkCamFbcAfterArm];
        const uint32_t BeforeView = C->StartFbc[MtkCamFbcBeforeView];
        C->StartFbcValid |= 1u << MtkCamFbcBeforeView;
        if (!FirstBufferState(BeforeView) || MtkCamFbcReadCount(BeforeView) < MtkCamFbcReadCount(Armed) ||
            MtkCamFbcQueued(BeforeView) < MtkCamFbcQueued(Armed))
            S = Fail(C, MtkCamIoError, BeforeView);
    }
    if (S == MtkCamOk) S = ReadCaptureRegister(C, SV_INT_STATUS, &Latched);
    if (S != MtkCamOk) {
        C->DmaPhase = MtkCamDmaPoisoned;
        return S;
    }

    /* The caller has published the only submitted address. The FBC, TG,
     * header writer and clocks are live before the viewfinder can run. */
    C->DmaPhase = MtkCamDmaRunning;
    C->Streaming = 1;
    S = WriteCaptureRegister(C, SV_INT_EN, SV_INT_ENABLE);
    if (S == MtkCamOk) S = Fail(C, Rmw(C, MtkCamCamsv, SV_TG_VF_CON, 0, 1u), SV_TG_VF_CON);
    if (S != MtkCamOk) {
        C->DmaPhase = MtkCamDmaPoisoned;
        return S;
    }
    Stage(C, MtkCamStageFrame);
    return MtkCamOk;
}

MTK_CAM_STATUS MtkCamSocStartCapture(MTK_CAM_SOC *C, uint32_t Address, MTK_CAM_DMA_SAMPLE *Sample)
{
    MTK_CAM_STATUS S = MtkCamSocPrepareCapture(C, Address, Sample);
    return S == MtkCamOk ? MtkCamSocEnableCapture(C) : S;
}

/* IMGO and its header share a submission. Write both addresses before the
 * RCNT command. The command register receives one pulse while the hardware
 * and the CPU agree which address is next. */
MTK_CAM_STATUS MtkCamSocArm(MTK_CAM_SOC *C, uint32_t Address, MTK_CAM_DMA_SAMPLE *Sample)
{
    if (!Ready(C) || !Sample || (C->DmaPhase != MtkCamDmaArmed && C->DmaPhase != MtkCamDmaRunning) ||
        !BufferFits(&C->Stream, Address)) return MtkCamInvalid;
    const int First = C->DmaPhase == MtkCamDmaArmed;
    if (First && (C->StartFbcValid & (1u << MtkCamFbcAfterArm))) return MtkCamInvalid;
    /* Stock enqueue gates every submission on FBC_EN. Live callers hold
     * the ring lock across the address pair and the single RCNT operation. */
    uint32_t Control;
    MTK_CAM_STATUS S = ReadCaptureRegister(C, SV_FBC_CTL1, &Control);
    if (S == MtkCamOk && !(Control & SV_FBC_EN)) S = Fail(C, MtkCamIoError, SV_FBC_CTL1);
    uint32_t Header = Address + C->Stream.Stride * C->Stream.Height;
    if (S == MtkCamOk) S = WriteCaptureRegister(C, SV_IMGO_BASE, Address);
    if (S == MtkCamOk) S = WriteCaptureRegister(C, SV_IMGO_FH_BASE, Header);
    if (S == MtkCamOk && First) {
        uint32_t Seen;
        /* Commit the static bank and first address pair while there is
         * no submit command to replay. Check the bank the DMA will use. */
        S = Fail(C, Rmw(C, MtkCamCamsv, SV_MODULE_EN, 0, SV_EN_DB), SV_MODULE_EN);
        if (S == MtkCamOk) S = CaptureLayout(C, 1);
        if (S == MtkCamOk) S = ReadCaptureRegister(C, SV_IMGO_BASE, &Seen);
        if (S == MtkCamOk && Seen != Address) S = Fail(C, MtkCamIoError, SV_IMGO_BASE);
        if (S == MtkCamOk) S = ReadCaptureRegister(C, SV_IMGO_FH_BASE, &Seen);
        if (S == MtkCamOk && Seen != Header) S = Fail(C, MtkCamIoError, SV_IMGO_FH_BASE);
        if (S == MtkCamOk) S = ReadCaptureRegister(C, SV_FBC_CTL2, &C->StartFbc[MtkCamFbcBeforeArm]);
        if (S == MtkCamOk) {
            C->StartFbcValid |= 1u << MtkCamFbcBeforeArm;
            if (C->StartFbc[MtkCamFbcBeforeArm])
                S = Fail(C, MtkCamIoError, C->StartFbc[MtkCamFbcBeforeArm]);
        }
    }
    if (S == MtkCamOk) S = Fail(C, Rmw(C, MtkCamCamsv, SV_RCNT_INC, 0, 1u), SV_RCNT_INC);
    if (S == MtkCamOk) S = MtkCamSocQueue(C, Sample);
    if (S == MtkCamOk && First) {
        C->StartFbc[MtkCamFbcAfterArm] = Sample->Fbc;
        C->StartFbcValid |= 1u << MtkCamFbcAfterArm;
        if (!FirstBufferState(Sample->Fbc)) S = Fail(C, MtkCamIoError, Sample->Fbc);
    }
    /* A partial address pair or a failed read after the command can leave
     * DMA ownership unresolved. Stop is responsible for revoking it. */
    if (S != MtkCamOk) C->DmaPhase = MtkCamDmaPoisoned;
    return S;
}

MTK_CAM_STATUS MtkCamSocQueue(MTK_CAM_SOC *C, MTK_CAM_DMA_SAMPLE *Sample)
{
    uint32_t Fbc, Tg;
    if (!Ready(C) || (!C->Streaming && C->DmaPhase != MtkCamDmaArmed) || !Sample) return MtkCamInvalid;
    MTK_CAM_STATUS S = Rd(C, MtkCamCamsv, SV_FBC_CTL2, &Fbc);
    if (S == MtkCamOk) S = Rd(C, MtkCamCamsv, SV_TG_INTER_ST, &Tg);
    if (S == MtkCamOk) *Sample = (MTK_CAM_DMA_SAMPLE){Fbc, (uint8_t)(Tg >> 16)};
    return S;
}

MTK_CAM_STATUS MtkCamSocSampleProgress(MTK_CAM_SOC *C, MTK_CAM_DMA_SAMPLE *Sample)
{
    if (!Ready(C) || !C->Streaming || !Sample) return MtkCamInvalid;
    for (unsigned Attempt = 0; Attempt < 2; ++Attempt) {
        uint32_t Before, Fbc, After;
        MTK_CAM_STATUS S = Rd(C, MtkCamCamsv, SV_TG_INTER_ST, &Before);
        if (S == MtkCamOk) S = Rd(C, MtkCamCamsv, SV_FBC_CTL2, &Fbc);
        if (S == MtkCamOk) S = Rd(C, MtkCamCamsv, SV_TG_INTER_ST, &After);
        if (S != MtkCamOk) return S;
        if ((uint8_t)(Before >> 16) == (uint8_t)(After >> 16)) {
            *Sample = (MTK_CAM_DMA_SAMPLE){Fbc, (uint8_t)(After >> 16)};
            return MtkCamOk;
        }
    }
    return MtkCamTimeout;
}

/* The registers SeninfDrvImp::debug (0x562b0) logs. */
MTK_CAM_STATUS MtkCamSocNoFrame(MTK_CAM_SOC *C)
{
    uint32_t Packets, V; unsigned Base; MTK_CAM_STATUS S;
    if (!Ready(C) || !C->Powered || C->Stream.Route.Port == 0xFF) return MtkCamInvalid;
    Base = C->Stream.Route.Port * 0x2000u;
    Stage(C, MtkCamStageSignal);
    S = Rd(C, MtkCamSeninf, Base + CSI2_PACKET_COUNT, &Packets);
    if (S == MtkCamOk) S = Rd(C, MtkCamSeninf, Base + (Packets ? CSI2_LAST_PACKET : CSI2_IRQ_STATUS), &V);
    if (S != MtkCamOk) return Fail(C, S, Base);
    if (!Packets) return Fail(C, MtkCamNoSignal, V);
    Stage(C, MtkCamStageFrame);
    /* An IMGO error alone cannot tell whether the sensor sent one extra
     * line. Claim the skew only when the packet counters, the mux raster
     * and the timing generator all agree on Height + 1 on this port, and
     * while the grab still starts on line zero. */
    if ((C->CaptureErrors & MTK_CAM_SV_IMGO_ERROR) && !C->Stream.SkipLeader) {
        uint32_t Mux, Tg;
        const uint32_t Height = C->Stream.Height, Width = C->Stream.Width;
        if ((Packets & 0xffffu) == Height + 1u && (Packets >> 16) == Height + 1u &&
            Rd(C, MtkCamSeninf, Base + MUX_SIZE, &Mux) == MtkCamOk && Mux == ((Height << 16) | Width) &&
            Rd(C, MtkCamCamsv, SV_TG_FRMSIZE_ST, &Tg) == MtkCamOk && Tg == ((Width << 16) | (Height + 1u)))
            C->ExtraInputLine = 1;
    }
    return Fail(C, MtkCamNoFrame, V);
}

static void CaptureFirstDmaFault(MTK_CAM_SOC *C, uint32_t Status)
{
    static const uint16_t Offset[MtkCamDmaFaultFields] = {
        [MtkCamDmaFaultTgSize] = SV_TG_FRMSIZE_ST,
        [MtkCamDmaFaultTgState] = SV_TG_INTER_ST,
        [MtkCamDmaFaultFbc] = SV_FBC_CTL2,
        [MtkCamDmaFaultImageAddress] = SV_IMGO_BASE,
        [MtkCamDmaFaultHeaderAddress] = SV_IMGO_FH_BASE
    };
    MTK_CAM_DMA_FAULT *F = &C->FirstDmaFault;
    if (F->InterruptStatus) return;
    F->InterruptStatus = Status;
    for (unsigned I = 0; I < MtkCamDmaFaultFields; ++I)
        if (Rd(C, MtkCamCamsv, Offset[I], &F->Value[I]) == MtkCamOk)
            F->ReadMask |= 1u << I;
}

/* The CAMSV line is level triggered and exclusive. Streaming is the only
 * proof that the CAMSV is clocked; Stop masks and acknowledges the interrupt
 * before it clears Streaming, then fences this routine. Any status read is an
 * acknowledged interrupt, even a bit with no event (VS1, bit 0). */
uint32_t MtkCamSocInterrupt(MTK_CAM_SOC *C)
{
    uint32_t V = 0, Out = MTK_CAM_IRQ_CLAIMED;
    if (!Ready(C) || !C->Streaming) return 0;
    if (Rd(C, MtkCamCamsv, SV_INT_STATUS, &V) != MtkCamOk) goto Mask;
    C->CamsvStatus = V;
    if (!V) return 0;
    /* SV_IMGO_ERR (bit 16) can relatch as soon as INT_STATUS is read.
     * Like ISP_Irq_CAMSV in the platform driver, bound repeat delivery
     * at the source. Keep SOF, DONE and independent errors enabled. A
     * new, clean SOF is the first safe point to restore these bits. */
    {
        uint32_t Faults = V & SV_INT_FAULTS;
        uint32_t Gate = Faults & ~C->MaskedErrors;
        uint32_t Restore = !Faults && (V & SV_INT_SOF) ? C->MaskedErrors : 0;
        C->CaptureErrors |= Faults;
        if (Faults & MTK_CAM_SV_IMGO_ERROR) CaptureFirstDmaFault(C, V);
        if (Gate || Restore) {
            uint32_t En, Seen;
            if (Rd(C, MtkCamCamsv, SV_INT_EN, &En) != MtkCamOk) goto Mask;
            /* Stop owns a zero mask. Never bring a stopped source back. */
            if (!(En & SV_INT_SOF)) Restore = 0;
            Gate &= En;
            if ((Gate || Restore) && C->Streaming) {
                if (Wr(C, MtkCamCamsv, SV_INT_EN, (En & ~Gate) | Restore) != MtkCamOk ||
                    Rd(C, MtkCamCamsv, SV_INT_EN, &Seen) != MtkCamOk || (Seen & Gate))
                    goto Mask;
                C->MaskedErrors = (C->MaskedErrors | Gate) & ~(Restore & Seen);
            }
        }
    }
    if (V & SV_INT_SOF) Out |= MTK_CAM_IRQ_SOF;
    if (V & SV_INT_DONE) Out |= MTK_CAM_IRQ_DONE;
    if (V & SV_INT_ERROR) Out |= MTK_CAM_IRQ_ERROR;
    if (V & SV_INT_OVERRUN) Out |= MTK_CAM_IRQ_OVERRUN;
    return Out;
Mask:
    /* A failed read or write cannot acknowledge a level source safely. */
    (void)Wr(C, MtkCamCamsv, SV_INT_EN, 0);
    C->DmaPhase = MtkCamDmaPoisoned;
    return MTK_CAM_IRQ_CLAIMED | MTK_CAM_IRQ_ERROR | MTK_CAM_IRQ_PROGRESS_LOST;
}

MTK_CAM_STATUS MtkCamSocSampleInterrupt(MTK_CAM_SOC *C, uint32_t *Flags, MTK_CAM_DMA_SAMPLE *Sample)
{
    uint32_t Before, Fbc, After;
    if (!Flags || !Sample) return MtkCamInvalid;
    *Flags = 0;
    if (!Ready(C) || !C->Streaming) return MtkCamInvalid;

    /* Bracket the status acknowledgement as well as the FBC read. A
     * second sample after a TG change could belong to a different IRQ. */
    MTK_CAM_STATUS S = Rd(C, MtkCamCamsv, SV_TG_INTER_ST, &Before);
    *Flags = MtkCamSocInterrupt(C);
    if (!(*Flags & ~MTK_CAM_IRQ_CLAIMED) || (*Flags & MTK_CAM_IRQ_PROGRESS_LOST)) return S;
    if (S == MtkCamOk) S = Rd(C, MtkCamCamsv, SV_FBC_CTL2, &Fbc);
    if (S == MtkCamOk) S = Rd(C, MtkCamCamsv, SV_TG_INTER_ST, &After);
    if (S != MtkCamOk) return S;
    if ((uint8_t)(Before >> 16) != (uint8_t)(After >> 16)) return MtkCamTimeout;
    *Sample = (MTK_CAM_DMA_SAMPLE){Fbc, (uint8_t)(After >> 16)};
    return MtkCamOk;
}

unsigned MtkCamSocFrameSizes(MTK_CAM_SOC *C, uint32_t Sizes[2])
{
    if (!Ready(C) || !(C->Streaming || (C->MainIsp && C->Powered)) ||
        C->Stream.Route.Port > 2u || !Sizes) return 0;
    Sizes[0] = Sizes[1] = 0;
    unsigned Valid = Rd(C, MtkCamSeninf, C->Stream.Route.Port * 0x2000u + MUX_SIZE, &Sizes[0]) == MtkCamOk;
    if (!C->MainIsp && Rd(C, MtkCamCamsv, SV_TG_FRMSIZE_ST, &Sizes[1]) == MtkCamOk) Valid |= 2u;
    return Valid;
}

MTK_CAM_STATUS MtkCamSocStop(MTK_CAM_SOC *C)
{
    unsigned Port, Base; MTK_CAM_STATUS S, First = MtkCamOk;
    if (!Ready(C)) return MtkCamInvalid;
    Port = C->Stream.Route.Port; Base = Port * 0x2000u;
    if (Port == 0xFF) return MtkCamOk;
    if (!C->Powered) return MtkCamInvalid;
    Stage(C, MtkCamStageStop);
#define KEEP(X) do { S = (X); if (S != MtkCamOk && First == MtkCamOk) First = Fail(C, S, 0); } while (0)
    if (C->DmaPhase != MtkCamDmaIdle) {
        KEEP(Rmw(C, MtkCamCamsv, SV_TG_VF_CON, 1u, 0));
        /* The TG finishes the current frame and returns to idle (CS 0 or 1).
         * A timeout is recorded only: reset, CMOS off and the clock and
         * power steps still follow (isp_6s/camera_isp.c ISP_StopSVHW). */
        if (C->Streaming) {
            uint32_t V = 0; unsigned Waited = 0;
            for (;;) {
                S = Rd(C, MtkCamCamsv, SV_TG_INTER_ST, &V);
                if (S != MtkCamOk) { KEEP(S); break; }
                if (((V >> 8) & 0x3Fu) <= 1u) break;
                if (Waited >= 100000u) { KEEP(MtkCamTimeout); break; }
                C->Io.DelayUs(C->Io.Context, 100); Waited += 100;
            }
        }
        KEEP(Wr(C, MtkCamCamsv, SV_INT_EN, 0));
        {
            /* Acknowledge what latched before the mask (read clears). */
            uint32_t V = 0;
            KEEP(Rd(C, MtkCamCamsv, SV_INT_STATUS, &V));
        }
        /* Drain the outgoing capture before resetting the block. This
         * also covers a partially programmed start and a late first DONE. */
        C->Streaming = 0;
        if (C->Io.Fence) C->Io.Fence(C->Io.Context);
        /* A clean SOF could have been restoring enables at the first
         * mask write. No ISR can touch these registers after the fence. */
        KEEP(Wr(C, MtkCamCamsv, SV_INT_EN, 0));
        C->MaskedErrors = 0;
        const MTK_CAM_STATUS Reset = CamsvReset(C);
        KEEP(Reset);
        Stage(C, MtkCamStageStop);
        KEEP(Rmw(C, MtkCamCamsv, SV_TG_SEN_MODE, 1u, 0));
        KEEP(Wr(C, MtkCamCamsv, SV_MODULE_EN, 0));
        KEEP(Rmw(C, MtkCamCamsv, SV_FH_EN, 1u, 0));   /* DMAO_NORMALSV_B::_disable, 0x10dcb0 */
        KEEP(Wr(C, MtkCamCamsv, SV_FBC_CTL1, 0));
        /* A successful register write alone does not return a DMA buffer.
         * Verify the writer and queue actually went off. PowerOff can still
         * prove retirement if an MMIO read or reset here failed. */
        uint32_t Module = 0, Fbc = 0;
        MTK_CAM_STATUS ModuleRead = Rd(C, MtkCamCamsv, SV_MODULE_EN, &Module);
        MTK_CAM_STATUS FbcRead = Rd(C, MtkCamCamsv, SV_FBC_CTL1, &Fbc);
        KEEP(ModuleRead);
        KEEP(FbcRead);
        if (Reset != MtkCamOk || ModuleRead != MtkCamOk || FbcRead != MtkCamOk ||
            (Module & SV_EN_IMGO) || (Fbc & (1u << 15))) {
            KEEP(MtkCamIoError);
        } else {
            C->DmaMayWrite = 0;
        }
        C->DmaPhase = MtkCamDmaIdle;
    }
    KEEP(Rmw(C, MtkCamSeninf, CAM_MUX_EN, 1u << C->ReceiverMux, 0));
    KEEP(Rmw(C, MtkCamSeninf, Base + MUX_CTRL_0, 1u, 0));
    if (C->Stream.GrabX) KEEP(Rmw(C, MtkCamSeninf, Base + MUX_CTRL_1, MUX_CROP_EN, 0));
    KEEP(Wr(C, MtkCamSeninf, Base + CSI2_EN, 0));
    KEEP(PhyOff(C, Port * 0x4000u));
    KEEP(PhyOff(C, Port * 0x4000u + ANA_HALF_B));
    KEEP(Rmw(C, MtkCamSeninf, Base + CSI2_CTRL, 1u, 0));
    KEEP(Rmw(C, MtkCamSeninf, Base + SENINF_CTRL, 1u, 0));
    KEEP(Rmw(C, MtkCamSeninf, TOP_PHY_CTRL + 4u * Port, 1u, 0));
#undef KEEP
    /* Keep an uncertain route reserved until Stop can retry it. */
    if (!C->MainPeer || First == MtkCamOk) C->Stream.Route.Port = 0xFF;
    return First;
}

void MtkCamSocSnapshot(MTK_CAM_SOC *C, MTK_CAM_REGISTER R[MTK_CAM_SNAPSHOT_ENTRIES])
{
    static const uint32_t LeaseBase[] = {0x10006000u, 0x10001000u, 0x10000000u};
    /* Lease page or camera block, offset on CSI port 0 and step per port.
     * The CAMSV interrupt status clears on read and is not in the list. Keep
     * the original 44 entries stable; append packing, FIFO, size, stride and
     * frame-header state for IMGO failures. */
    /* Both supported outputs share the same CAM_MUX_CTRL word. */
    static const struct { uint8_t Lease, Region; uint16_t Offset, Step; } List[] = {
        {1, MtkCamLeaseSpm, PWR_STATUS, 0}, {1, MtkCamLeaseSpm, PWR_STATUS_2ND, 0}, {1, MtkCamLeaseSpm, CAM_PWR_CON, 0},
        {1, MtkCamLeaseInfra, PROT_STA, 0}, {1, MtkCamLeaseTopckgen, 0x030, 0}, {1, MtkCamLeaseTopckgen, 0x050, 0},
        {1, MtkCamLeaseTopckgen, 0x060, 0}, {1, MtkCamLeaseTopckgen, 0x0B0, 0}, {1, MtkCamLeaseTopckgen, 0x0C0, 0},
        {0, MtkCamCamsys, 0, 0}, {0, MtkCamLarb, 0, 0}, {0, MtkCamLarb, LARB_NONSEC_CON + 4u * LARB_CAMSV_PORT, 0},
        {0, MtkCamPhy, ANA_0, 0x4000}, {0, MtkCamPhy, ANA_8, 0x4000}, {0, MtkCamPhy, ANA_HALF_B + ANA_0, 0x4000},
        {0, MtkCamPhy, DPHY_LANE_EN, 0x4000}, {0, MtkCamPhy, DPHY_LANE_SELECT, 0x4000},
        {0, MtkCamPhy, DPHY_DATA_LANE0, 0x4000}, {0, MtkCamSeninf, TOP_PHY_CTRL, 4},
        {0, MtkCamSeninf, SENINF_CTRL, 0x2000}, {0, MtkCamSeninf, CSI2_CTRL, 0x2000}, {0, MtkCamSeninf, CSI2_EN, 0x2000},
        {0, MtkCamSeninf, CSI2_IRQ_STATUS, 0x2000}, {0, MtkCamSeninf, CSI2_LAST_PACKET, 0x2000},
        {0, MtkCamSeninf, CSI2_PACKET_COUNT, 0x2000}, {0, MtkCamSeninf, MUX_CTRL_0, 0x2000},
        {0, MtkCamSeninf, MUX_CTRL_1, 0x2000}, {0, MtkCamSeninf, MUX_IRQ_STATUS, 0x2000}, {0, MtkCamSeninf, MUX_SIZE, 0x2000},
        {0, MtkCamSeninf, TOP_MUX_CTRL, 0}, {0, MtkCamSeninf, TOP_MUX_CTRL + 4, 0},
        {0, MtkCamSeninf, CAM_MUX_CTRL + 4u, 0}, {0, MtkCamSeninf, CAM_MUX_EN, 0},
        {0, MtkCamSeninf, CAM_MUX_IRQ_STATUS, 0}, {0, MtkCamSeninf, CAM_MUX_CHK_RES, 0},
        {0, MtkCamCamsv, SV_MODULE_EN, 0}, {0, MtkCamCamsv, SV_TG_SEN_MODE, 0}, {0, MtkCamCamsv, SV_TG_VF_CON, 0},
        {0, MtkCamCamsv, SV_TG_FRMSIZE_ST, 0}, {0, MtkCamCamsv, SV_TG_INTER_ST, 0}, {0, MtkCamCamsv, SV_IMGO_BASE, 0},
        {0, MtkCamCamsv, SV_IMGO_XSIZE, 0}, {0, MtkCamCamsv, SV_FBC_CTL1, 0}, {0, MtkCamCamsv, SV_FBC_CTL2, 0},
        {0, MtkCamCamsv, SV_FMT_SEL, 0}, {0, MtkCamCamsv, SV_INT_EN, 0}, {0, MtkCamCamsv, SV_PAK, 0},
        {0, MtkCamCamsv, SV_TG_GRAB_PXL, 0}, {0, MtkCamCamsv, SV_TG_GRAB_LIN, 0},
        {0, MtkCamCamsv, SV_IMGO_OFST, 0}, {0, MtkCamCamsv, SV_IMGO_YSIZE, 0}, {0, MtkCamCamsv, SV_IMGO_STRIDE, 0},
        {0, MtkCamCamsv, SV_IMGO_CON, 0}, {0, MtkCamCamsv, SV_IMGO_CON2, 0}, {0, MtkCamCamsv, SV_IMGO_CON3, 0},
        {0, MtkCamCamsv, SV_IMGO_CROP, 0}, {0, MtkCamCamsv, SV_FH_EN, 0}, {0, MtkCamCamsv, SV_IMGO_FH_BASE, 0},
        {0, MtkCamSeninf, MUX_CROP_PIX_CTRL, 0x2000}, {0, MtkCamSeninf, CAM_MUX_CHK_CTL_0, 0},
        {0, MtkCamSeninf, CAM_MUX_OPT, 0},
        /* NORMALSV_PIPE_CHECK::TG_CHECK (0x10ef30) reads these with FRMSIZE_ST. */
        {0, MtkCamCamsv, 0x1A8u, 0}, {0, MtkCamCamsv, 0x1ACu, 0}
    };
    unsigned I, Port;
    _Static_assert(sizeof(List) / sizeof(List[0]) == MTK_CAM_SNAPSHOT_ENTRIES, "snapshot entries");
    if (!Ready(C)) return;
    Port = C->Stream.Route.Port == 0xFF ? 0 : C->Stream.Route.Port;
    const MTK_CAMSV_CONFIG *Config = &MtkCamsvConfig[C->Io.Camsv];
    for (I = 0; I < MTK_CAM_SNAPSHOT_ENTRIES; I++) {
        const unsigned Region = List[I].Region;
        unsigned Offset = List[I].Offset + Port * List[I].Step;
        int (*Read)(void *, unsigned, unsigned, uint32_t *) = List[I].Lease ? C->Io.LeaseRead : C->Io.Read;
        uint32_t Base = List[I].Lease ? LeaseBase[Region] : (uint32_t)MtkCamRegionBase[Region];
        if (!List[I].Lease) {
            if (Region == MtkCamCamsv) Base = Config->Base;
            if (Region == MtkCamLarb && Offset == LARB_NONSEC_CON + 4u * LARB_CAMSV_PORT)
                Offset = LARB_NONSEC_CON + 4u * Config->LarbPort;
            if (Region == MtkCamSeninf) {
                if (Offset == CAM_MUX_CHK_RES || Offset == CAM_MUX_CHK_CTL_0) Offset += C->ReceiverMux * 0x10u;
                else if (Offset == CAM_MUX_OPT) Offset += C->ReceiverMux * 4u;
            }
        }
        R[I].Address = Base + Offset;
        if ((!List[I].Lease && !C->Powered) || (C->MainIsp && !List[I].Lease && Region == MtkCamCamsv) ||
            Read(C->Io.Context, List[I].Region, Offset, &R[I].Value))
            R[I].Value = 0xFFFFFFFFu;
    }
}
