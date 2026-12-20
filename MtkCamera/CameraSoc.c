/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "CameraSoc.h"

/* Register facts: MT6789 scpsys/clock/smi/camera-isp sources of the vendor
 * kernel and the stock device tree; CSI receiver and CAMSV programming order
 * follow the MediaTek ISP7 (MT8188/MT8195) open drivers, whose offsets match
 * every isp6s offset the vendor kernel touches. */

#define SOC_SIGNATURE 0x4d43534fu

/* SPM */
#define SPM_KEY 0x0b160000u
#define PWR_STATUS 0x16Cu
#define PWR_STATUS_2ND 0x170u
#define DISP_BIT (1u << 21)
#define CAM_BIT (1u << 23)
#define CAM_PWR_CON 0x35Cu
#define PWR_RST_B (1u << 0)
#define PWR_ISO (1u << 1)
#define PWR_ON (1u << 2)
#define PWR_ON_2ND (1u << 3)
#define PWR_CLK_DIS (1u << 4)
#define PWR_SRAM_PDN (1u << 8)
#define PWR_SRAM_ACK (1u << 12)
/* INFRACFG_AO bus protection for the CAM domain */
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
#define CG_CAPTURE (CG_CAM | CG_CAMTG | CG_SENINF | CG_CAMSV1 | CG_CAMSV2 | CG_GALS)
/* SENINF block, offsets inside the 24 KiB region */
#define TOP_MUX_CTRL 0x010u
#define TOP_PHY_CTRL 0x060u
#define CAM_MUX_CTRL 0x400u
#define CAM_MUX_EN 0x410u
#define CAM_MUX_OPT 0x420u
#define CAM_MUX_IRQ_STATUS 0x4A8u
#define CAM_MUX_CHK_CTL_0 0x500u
#define CAM_MUX_CHK_CTL_1 0x504u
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
#define MUX_SIZE 0xD30u
/* CSI analog PHY, per 16 KiB port */
#define ANA_0 0x00u
#define ANA_1 0x04u
#define ANA_2 0x08u
#define ANA_3 0x0Cu
#define ANA_4 0x10u
#define ANA_5 0x14u
#define ANA_8 0x20u
#define ANA_9 0x24u
#define ANA_SETTING_0 0xF0u
#define DPHY_TOP 0x2000u
#define DPHY_LANE_EN 0x00u
#define DPHY_LANE_SELECT 0x04u
#define DPHY_CLOCK_LANE0 0x10u
#define DPHY_DATA_LANE0 0x20u
/* CAMSV, per 4 KiB instance */
#define SV_MODULE_EN 0x010u
#define SV_FMT_SEL 0x014u
#define SV_INT_EN 0x018u
#define SV_INT_STATUS 0x01Cu
#define SV_SW_CTL 0x020u
#define SV_CLK_EN 0x030u
#define SV_PAK 0x04Cu
#define SV_TG_SEN_MODE 0x130u
#define SV_TG_VF_CON 0x134u
#define SV_TG_GRAB_PXL 0x138u
#define SV_TG_GRAB_LIN 0x13Cu
#define SV_TG_FRMSIZE_ST 0x168u
#define SV_TG_INTER_ST 0x16Cu
#define SV_TG_TIME_STAMP 0x1A0u
#define SV_DMA_SOFT_RST 0x400u
#define SV_IMGO_BASE 0x420u
#define SV_IMGO_XSIZE 0x42Cu
#define SV_FBC_CTL1 0xA00u
#define SV_FBC_CTL2 0xA04u
#define SV_EN_TG (1u << 0)
#define SV_EN_PAK (1u << 2)
#define SV_EN_IMGO (1u << 4)
#define SV_EN_DB (1u << 30)
#define SV_INT_ENABLE 0x31871u
#define SV_INT_SOF (1u << 6)
#define SV_INT_DONE ((1u << 11) | (1u << 12))
#define SV_INT_ERROR ((1u << 4) | (1u << 5) | (1u << 16))
#define SV_INT_OVERRUN (1u << 17)
/* larb13 */
#define LARB_CMD_THRT_CON 0x024u
#define LARB_SW_FLAG 0x040u
#define LARB_OSTDL 0x200u
#define LARB_NONSEC_CON 0x380u
#define LARB_CAMSV_PORT 6u

#define POLL_STEP_US 10u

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
    if (!C || !Io || !Io->Read || !Io->Write || !Io->LeaseRead || !Io->LeaseWrite || !Io->DelayUs)
        return MtkCamInvalid;
    C->Io = *Io; C->Powered = C->Streaming = C->PowerStarted = 0;
    for (I = 0; I < 5; I++) C->MclkOn[I] = 0;
    C->Stage = C->FailedStage = MtkCamStageNone; C->FailedStatus = MtkCamOk;
    C->FailedValue = C->CamsvStatus = 0;
    C->Stream.Route.Port = 0xFF;
    C->Signature = SOC_SIGNATURE;
    return MtkCamOk;
}

static MTK_CAM_STATUS PwrCon(MTK_CAM_SOC *C, uint32_t *Value, uint32_t Clear, uint32_t Set)
{
    *Value = (*Value & ~Clear) | Set;
    return LWr(C, MtkCamLeaseSpm, CAM_PWR_CON, *Value);
}

/* larb13 settings applied by the stock SMI driver on CAM power-on, then the
 * CAMSV ports in physical bypass (MMU_EN clear, bank fields kept). */
static const uint8_t LarbOstdl[12] = {2, 0xc, 0xc, 1, 1, 1, 6, 6, 6, 0x12, 6, 1};

MTK_CAM_STATUS MtkCamSocPowerOn(MTK_CAM_SOC *C)
{
    uint32_t V = 0, S1, S2, Pwr; unsigned I; MTK_CAM_STATUS S;
    if (!Ready(C) || C->Powered || C->PowerStarted) return MtkCamInvalid;
    C->FailedStatus = MtkCamOk;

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
    S = Poll(C, 1, MtkCamLeaseSpm, PWR_STATUS, CAM_BIT, CAM_BIT, 1000); if (S != MtkCamOk) return S;
    C->Io.DelayUs(C->Io.Context, 50);
    Stage(C, MtkCamStageCamOn2nd);
    S = PwrCon(C, &Pwr, 0, PWR_ON_2ND); if (S != MtkCamOk) return Fail(C, S, Pwr);
    S = Poll(C, 1, MtkCamLeaseSpm, PWR_STATUS_2ND, CAM_BIT, CAM_BIT, 1000); if (S != MtkCamOk) return S;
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
    S = Poll(C, 1, MtkCamLeaseSpm, CAM_PWR_CON, PWR_SRAM_ACK, 0, 1000); if (S != MtkCamOk) return S;
    Stage(C, MtkCamStageBusProtect);
    /* Release in reverse order of the two protection steps. The stock table
     * ignores the acknowledge for this domain. */
    S = LWr(C, MtkCamLeaseInfra, PROT_CLR, 0xAu);
    if (S == MtkCamOk) S = LWr(C, MtkCamLeaseInfra, PROT_CLR, 0x5u);
    if (S != MtkCamOk) return Fail(C, S, 0);

    Stage(C, MtkCamStageCamsysClocks);
    S = Wr(C, MtkCamCamsys, 8, CG_CAPTURE); if (S != MtkCamOk) return Fail(C, S, 0);
    S = Rd(C, MtkCamCamsys, 0, &V); if (S != MtkCamOk) return Fail(C, S, V);
    if (V & (CG_CAPTURE | CG_LARB13 | CG_LARB14)) return Fail(C, MtkCamIoError, V);

    Stage(C, MtkCamStageSeninfClock);
    for (I = 0; I < 4; I++) { S = TopMux(C, &SeninfSel[I], SENINF_SEL_208M); if (S != MtkCamOk) return S; }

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

MTK_CAM_STATUS MtkCamSocPowerOff(MTK_CAM_SOC *C)
{
    uint32_t Pwr = 0; unsigned I; MTK_CAM_STATUS S, First = MtkCamOk;
    if (!Ready(C) || C->Streaming || C->Stream.Route.Port != 0xFF) return MtkCamInvalid;
    if (!C->PowerStarted) return MtkCamOk;
    Stage(C, MtkCamStagePowerOff);
    C->FailedStatus = MtkCamOk;
#define KEEP(X) do { S = (X); if (S != MtkCamOk && First == MtkCamOk) First = Fail(C, S, Pwr); } while (0)
    /* Camera blocks are reachable only while the domain is fully on. */
    if (C->Powered) KEEP(Wr(C, MtkCamCamsys, 4, CG_CAPTURE | CG_LARB13 | CG_LARB14));
    for (I = 0; I < 4; I++) KEEP(TopGate(C, &SeninfSel[I]));
    KEEP(LWr(C, MtkCamLeaseInfra, PROT_SET, 0x5u));
    KEEP(Poll(C, 1, MtkCamLeaseInfra, PROT_STA, 0x5u, 0x5u, 1000));
    KEEP(LWr(C, MtkCamLeaseInfra, PROT_SET, 0xAu));
    KEEP(Poll(C, 1, MtkCamLeaseInfra, PROT_STA, 0xAu, 0xAu, 1000));
    S = LRd(C, MtkCamLeaseSpm, CAM_PWR_CON, &Pwr);
    if (S != MtkCamOk) { if (First == MtkCamOk) First = Fail(C, S, Pwr); return First; }
    KEEP(PwrCon(C, &Pwr, 0, PWR_SRAM_PDN));
    KEEP(Poll(C, 1, MtkCamLeaseSpm, CAM_PWR_CON, PWR_SRAM_ACK, PWR_SRAM_ACK, 1000));
    C->Powered = 0;
    KEEP(PwrCon(C, &Pwr, 0, PWR_ISO));
    KEEP(PwrCon(C, &Pwr, 0, PWR_CLK_DIS));
    KEEP(PwrCon(C, &Pwr, PWR_RST_B, 0));
    KEEP(PwrCon(C, &Pwr, PWR_ON | PWR_ON_2ND, 0));
    KEEP(Poll(C, 1, MtkCamLeaseSpm, PWR_STATUS, CAM_BIT, 0, 1000));
    KEEP(Poll(C, 1, MtkCamLeaseSpm, PWR_STATUS_2ND, CAM_BIT, 0, 1000));
    KEEP(TopGate(C, &CamSel));
#undef KEEP
    C->PowerStarted = 0;
    return First;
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

uint32_t MtkCamSocSeninf(const MTK_CAM_ROUTE *R) { return R->Port * 2u + (R->Half == 2 ? 1u : 0u); }

MTK_CAM_STATUS MtkCamSocValidate(const MTK_CAM_STREAM *T)
{
    const MTK_CAM_ROUTE *R;
    if (!T) return MtkCamInvalid;
    R = &T->Route;
    if (R->Port > 2 || R->Half > 2 || R->PixelMode > 2) return MtkCamInvalid;
    if (R->Half == 0 ? R->Lanes != 4 : (R->Lanes != 1 && R->Lanes != 2)) return MtkCamInvalid;
    if (T->Width < 64 || T->Width > 8192 || T->Height < 64 || T->Height > 8192 || (T->Width & 7)) return MtkCamInvalid;
    if (T->Stride & 15u || T->Stride < T->Width * 10u / 8u || T->Stride > 0x10000u) return MtkCamInvalid;
    if (T->DataType != 0x2B || T->CamMux < 3 || T->CamMux > 12 || T->Camsv > 2 || T->ImgoLayout > 1) return MtkCamInvalid;
    if (!T->LaneMbps || T->LaneMbps > 2500) return MtkCamInvalid;
    return MtkCamOk;
}

/* Analog PHY half: initial analog settings from the family driver. */
static MTK_CAM_STATUS PhyInit(MTK_CAM_SOC *C, unsigned B)
{
    MTK_CAM_STATUS S = Rmw(C, MtkCamPhy, B + ANA_1, 0x70777u, (4u << 0) | (4u << 4) | (8u << 8) | (2u << 16));
    if (S == MtkCamOk) S = Rmw(C, MtkCamPhy, B + ANA_2, 0x77031F1Fu, (4u << 28) | (4u << 24) | 0x10u | (0x10u << 8));
    if (S == MtkCamOk) S = Rmw(C, MtkCamPhy, B + ANA_3, 0x1F1Fu, 0x10u | (0x10u << 8));
    if (S == MtkCamOk) S = Rmw(C, MtkCamPhy, B + ANA_4, 0x1F1Fu, 0x10u | (0x10u << 8));
    if (S == MtkCamOk) S = Rmw(C, MtkCamPhy, B + ANA_5, 0xFF7Fu, 3u | (1u << 2) | (1u << 4) | (1u << 5) | (1u << 6));
    if (S == MtkCamOk) S = Rmw(C, MtkCamPhy, B + ANA_9, 0xFFFF0000u, 0x3003u << 16);
    if (S == MtkCamOk) S = Rmw(C, MtkCamPhy, B + ANA_SETTING_0, 3u << 16, 2u << 16);
    if (S == MtkCamOk) S = Rmw(C, MtkCamPhy, B + ANA_0, (1u << 21) | (1u << 22), 0);
    return S;
}
static MTK_CAM_STATUS PhyRoute(MTK_CAM_SOC *C, unsigned B, int FourLane, int HalfA)
{
    uint32_t Set = FourLane ? (0x7u << 8) | (HalfA ? (1u << 14) : 0) : (1u << 13);
    MTK_CAM_STATUS S = Rmw(C, MtkCamPhy, B + ANA_0, (1u << 20) | (0x7u << 8) | (0x7u << 12), Set);
    if (S == MtkCamOk) S = Rmw(C, MtkCamPhy, B + ANA_5, 0xFu << 8, 1u << 8);
    return S;
}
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
static void Halves(const MTK_CAM_ROUTE *R, unsigned *Base, unsigned *Count)
{
    Base[0] = R->Port * 0x4000u + (R->Half == 2 ? 0x1000u : 0);
    Base[1] = R->Port * 0x4000u + 0x1000u;
    *Count = R->Half == 0 ? 2u : 1u;
}

#define SETTLE_DATA 0x15u  /* at the 208 MHz SENINF clock */
#define SETTLE_CLOCK 0x09u
#define HS_TRAIL 0x08u
#define TRAIL_LIMIT_MBPS 1450u

MTK_CAM_STATUS MtkCamSocStartReceiver(MTK_CAM_SOC *C, const MTK_CAM_STREAM *T, unsigned SignalUs)
{
    const MTK_CAM_ROUTE *R; unsigned Sen, Mux, N, Base, Half[2], Halfs, I, Waited;
    uint32_t V = 0, Count0, Irq, Last, Lane; MTK_CAM_STATUS S;
    if (!Ready(C) || !C->Powered || C->Streaming || C->Stream.Route.Port != 0xFF) return MtkCamInvalid;
    if (MtkCamSocValidate(T) != MtkCamOk) return MtkCamInvalid;
    C->FailedStatus = MtkCamOk;
    R = &T->Route; Sen = MtkCamSocSeninf(R); Mux = Sen; N = T->CamMux; Base = Sen * 0x1000u;
    Halves(R, Half, &Halfs);
    /* From here Stop undoes whatever was programmed. */
    C->Stream = *T;

    Stage(C, MtkCamStageCsiReset);
    S = Rmw(C, MtkCamSeninf, Base + CSI2_CTRL, 0, 1u << 4);
    if (S == MtkCamOk) { C->Io.DelayUs(C->Io.Context, 1); S = Rmw(C, MtkCamSeninf, Base + CSI2_CTRL, 1u << 4, 0); }
    if (S == MtkCamOk) S = Rmw(C, MtkCamSeninf, Mux * 0x1000u + MUX_CTRL_0, 0, 1u << 2);
    if (S == MtkCamOk) S = Rmw(C, MtkCamSeninf, Mux * 0x1000u + MUX_CTRL_0, 1u << 2, 0);
    for (I = 0; S == MtkCamOk && I < 8; I++) S = Wr(C, MtkCamSeninf, Base + CSI2_S0_DI_CTRL + 4u * I, 0);
    for (I = 0; S == MtkCamOk && I < 4; I++) S = Wr(C, MtkCamSeninf, Base + CSI2_CH0_CTRL + 4u * I, 0);
    /* VC0, the stream's data type, interleave mode 1; group S0 on channel 0. */
    if (S == MtkCamOk) S = Wr(C, MtkCamSeninf, Base + CSI2_S0_DI_CTRL, 0x11u | ((uint32_t)T->DataType << 16));
    if (S == MtkCamOk) S = Wr(C, MtkCamSeninf, Base + CSI2_CH0_CTRL, 1u << 8);
    if (S != MtkCamOk) return Fail(C, S, 0);

    Stage(C, MtkCamStagePhy);
    for (I = 0; I < Halfs; I++) { S = PhyInit(C, Half[I]); if (S != MtkCamOk) return Fail(C, S, Half[I]); }
    Lane = (SETTLE_DATA << 16) | (HS_TRAIL << 8) | 2u | (T->LaneMbps < TRAIL_LIMIT_MBPS ? (1u << 29) : 0);
    for (I = 0; I < 4; I++) {
        S = Wr(C, MtkCamPhy, R->Port * 0x4000u + DPHY_TOP + DPHY_DATA_LANE0 + 4u * I, Lane);
        if (S != MtkCamOk) return Fail(C, S, I);
    }
    for (I = 0; I < 2; I++) {
        S = Rmw(C, MtkCamPhy, R->Port * 0x4000u + DPHY_TOP + DPHY_CLOCK_LANE0 + 4u * I, 0xFFu << 16, SETTLE_CLOCK << 16);
        if (S != MtkCamOk) return Fail(C, S, I);
    }

    Stage(C, MtkCamStageCsi);
    S = Rmw(C, MtkCamSeninf, Base + CSI2_DBG_CTRL, 0, 1u << 17);
    if (S == MtkCamOk) S = Rmw(C, MtkCamSeninf, Base + CSI2_RESYNC_MERGE, 0, 1u << 8);
    if (S == MtkCamOk) S = Rmw(C, MtkCamSeninf, Base + CSI2_OPT, 1u, 0);
    if (S == MtkCamOk) S = Wr(C, MtkCamSeninf, Base + CSI2_EN, (1u << R->Lanes) - 1u);
    if (S == MtkCamOk) S = Rmw(C, MtkCamSeninf, Base + CSI2_HDR_MODE_0, 0x7FFu, 0);
    if (S == MtkCamOk) S = Rmw(C, MtkCamSeninf, Base + CSI2_CTRL, 0, 1u);
    if (S == MtkCamOk) S = Rmw(C, MtkCamSeninf, Base + SENINF_CTRL, 0, 1u);
    /* D-PHY on this port, split A/B mode unless the port runs as one 4-lane port. */
    if (S == MtkCamOk) S = Rmw(C, MtkCamSeninf, TOP_PHY_CTRL + 4u * R->Port, (3u << 8) | 3u,
                               (R->Half == 0 ? 0u : 2u << 8) | 1u);
    if (S != MtkCamOk) return Fail(C, S, 0);

    Stage(C, MtkCamStagePhy);
    for (I = 0; I < Halfs; I++) {
        S = PhyRoute(C, Half[I], R->Half == 0, I == 0 && R->Half != 2);
        if (S == MtkCamOk) S = PhyPower(C, Half[I]);
        if (S != MtkCamOk) return Fail(C, S, Half[I]);
    }
    S = Wr(C, MtkCamPhy, R->Port * 0x4000u + DPHY_TOP + DPHY_LANE_SELECT, R->Half == 0 ? 0x80403102u : 0x80532041u);
    if (S == MtkCamOk) S = Wr(C, MtkCamPhy, R->Port * 0x4000u + DPHY_TOP + DPHY_LANE_EN, R->Half == 0 ? 0xF01u : 0xF03u);
    if (S != MtkCamOk) return Fail(C, S, 0);

    Stage(C, MtkCamStageSeninfMux);
    S = Rmw(C, MtkCamSeninf, Mux * 0x1000u + MUX_CTRL_0, 0, 1u);
    if (S == MtkCamOk) S = Rmw(C, MtkCamSeninf, Mux * 0x1000u + MUX_CTRL_1, 0x30Fu, 8u | ((uint32_t)R->PixelMode << 8));
    if (S == MtkCamOk) S = Rmw(C, MtkCamSeninf, Mux * 0x1000u + MUX_OPT, 3u << 16, 0);
    if (S == MtkCamOk) S = Rmw(C, MtkCamSeninf, Mux * 0x1000u + MUX_CTRL_0, 0, 6u);
    if (S == MtkCamOk) S = Rmw(C, MtkCamSeninf, Mux * 0x1000u + MUX_CTRL_0, 6u, 0);
    if (S == MtkCamOk) S = Rmw(C, MtkCamSeninf, TOP_MUX_CTRL + 4u * (Mux / 4u), 0xFu << (8u * (Mux % 4u)), Sen << (8u * (Mux % 4u)));
    if (S != MtkCamOk) return Fail(C, S, Mux);

    Stage(C, MtkCamStageCamMux);
    S = Wr(C, MtkCamSeninf, CAM_MUX_OPT + 4u * N, 3u | ((uint32_t)T->DataType << 16));
    if (S == MtkCamOk) S = Rmw(C, MtkCamSeninf, CAM_MUX_CTRL + 4u * (N / 4u), 0xFu << (8u * (N % 4u)), Mux << (8u * (N % 4u)));
    if (S == MtkCamOk) S = Wr(C, MtkCamSeninf, CAM_MUX_CHK_CTL_1 + 0x10u * N, (T->Height << 16) | T->Width);
    if (S == MtkCamOk) S = Rmw(C, MtkCamSeninf, CAM_MUX_CHK_CTL_0 + 0x10u * N, 3u, R->PixelMode);
    if (S == MtkCamOk) S = Rmw(C, MtkCamSeninf, CAM_MUX_EN, 0, 1u << N);
    if (S == MtkCamOk) S = Wr(C, MtkCamSeninf, CAM_MUX_IRQ_STATUS, 3u << (2u * N));
    if (S != MtkCamOk) return Fail(C, S, N);

    /* Packets of the expected type must arrive on this port. */
    Stage(C, MtkCamStageSignal);
    S = Wr(C, MtkCamSeninf, Base + CSI2_IRQ_STATUS, 0xFFFFFFFFu);
    if (S == MtkCamOk) S = Rd(C, MtkCamSeninf, Base + CSI2_PACKET_COUNT, &Count0);
    if (S != MtkCamOk) return Fail(C, S, 0);
    for (Waited = 0;; Waited += 1000u) {
        S = Rd(C, MtkCamSeninf, Base + CSI2_PACKET_COUNT, &V);
        if (S == MtkCamOk) S = Rd(C, MtkCamSeninf, Base + CSI2_IRQ_STATUS, &Irq);
        if (S == MtkCamOk) S = Rd(C, MtkCamSeninf, Base + CSI2_LAST_PACKET, &Last);
        if (S != MtkCamOk) return Fail(C, S, V);
        if (V != Count0 && (Irq & (0xFu << 8)) && (Last & 0xFFu) == T->DataType &&
            (Last >> 16) == T->Width * 10u / 8u) return MtkCamOk;
        if (Waited >= SignalUs) return Fail(C, MtkCamNoSignal, Irq);
        C->Io.DelayUs(C->Io.Context, 1000);
    }
}

static unsigned SvBase(const MTK_CAM_SOC *C) { return C->Stream.Camsv * 0x1000u; }
static unsigned ImgoReg(const MTK_CAM_SOC *C, unsigned Index)
{
    /* XSIZE, YSIZE, STRIDE, CON, CON2, CON3 */
    return SvBase(C) + SV_IMGO_XSIZE + (C->Stream.ImgoLayout ? 4u : 0u) + 4u * Index;
}

static MTK_CAM_STATUS CamsvReset(MTK_CAM_SOC *C)
{
    unsigned B = SvBase(C); MTK_CAM_STATUS S;
    Stage(C, MtkCamStageCamsvReset);
    S = Wr(C, MtkCamCamsv, B + SV_SW_CTL, 0);
    if (S == MtkCamOk) S = Wr(C, MtkCamCamsv, B + SV_SW_CTL, 1);
    if (S != MtkCamOk) return Fail(C, S, 0);
    S = Poll(C, 0, MtkCamCamsv, B + SV_SW_CTL, 3u, 3u, 5000); if (S != MtkCamOk) return S;
    S = Wr(C, MtkCamCamsv, B + SV_SW_CTL, 4);
    if (S == MtkCamOk) S = Wr(C, MtkCamCamsv, B + SV_SW_CTL, 0);
    return Fail(C, S, 0);
}

MTK_CAM_STATUS MtkCamSocStartCapture(MTK_CAM_SOC *C, uint32_t Address)
{
    const MTK_CAM_STREAM *T = &C->Stream; unsigned B; uint32_t Bytes, V; MTK_CAM_STATUS S;
    if (!Ready(C) || !C->Powered || C->Streaming || C->Stream.Route.Port == 0xFF) return MtkCamInvalid;
    if (!Address || (Address & 15u) || (uint64_t)Address + (uint64_t)T->Stride * T->Height > 0x100000000ull)
        return MtkCamInvalid;
    B = SvBase(C); Bytes = T->Width * 10u / 8u;
    S = CamsvReset(C); if (S != MtkCamOk) return S;
    Stage(C, MtkCamStageCamsv);
    C->Streaming = 1; /* Stop must undo the TG from here */
    S = Wr(C, MtkCamCamsv, B + SV_MODULE_EN, SV_EN_TG);
    if (S == MtkCamOk) S = Wr(C, MtkCamCamsv, B + SV_TG_SEN_MODE, (1u << 16) | ((uint32_t)T->Route.PixelMode << 4));
    if (S == MtkCamOk) S = Wr(C, MtkCamCamsv, B + SV_TG_VF_CON, 0);
    if (S == MtkCamOk) S = Wr(C, MtkCamCamsv, B + SV_TG_GRAB_PXL, T->Width << 16);
    if (S == MtkCamOk) S = Wr(C, MtkCamCamsv, B + SV_TG_GRAB_LIN, T->Height << 16);
    if (S == MtkCamOk) S = Wr(C, MtkCamCamsv, B + SV_FMT_SEL, 1u);  /* RAW10 */
    if (S == MtkCamOk) S = Wr(C, MtkCamCamsv, B + SV_PAK, 6u);      /* packed RAW10 */
    if (S == MtkCamOk) S = Wr(C, MtkCamCamsv, B + SV_INT_EN, SV_INT_ENABLE);
    if (S == MtkCamOk) S = Wr(C, MtkCamCamsv, ImgoReg(C, 0), Bytes - 1u);
    if (S == MtkCamOk) S = Wr(C, MtkCamCamsv, ImgoReg(C, 1), T->Height - 1u);
    if (S == MtkCamOk) S = Wr(C, MtkCamCamsv, ImgoReg(C, 2), T->Stride);
    if (S == MtkCamOk) S = Wr(C, MtkCamCamsv, ImgoReg(C, 3), 0x80000100u);
    if (S == MtkCamOk) S = Wr(C, MtkCamCamsv, ImgoReg(C, 4), 0x00400020u);
    if (S == MtkCamOk) S = Wr(C, MtkCamCamsv, ImgoReg(C, 5), 0x00800060u);
    if (S == MtkCamOk) S = Wr(C, MtkCamCamsv, B + SV_IMGO_BASE, Address);
    if (S != MtkCamOk) return Fail(C, S, 0);
    /* The DMA geometry must hold what was written. */
    S = Rd(C, MtkCamCamsv, ImgoReg(C, 0), &V); if (S != MtkCamOk || V != Bytes - 1u) return Fail(C, S ? S : MtkCamIoError, V);
    S = Rd(C, MtkCamCamsv, ImgoReg(C, 2), &V); if (S != MtkCamOk || V != T->Stride) return Fail(C, S ? S : MtkCamIoError, V);
    S = Wr(C, MtkCamCamsv, B + SV_MODULE_EN, SV_EN_TG | SV_EN_PAK | SV_EN_IMGO);
    if (S == MtkCamOk) S = Wr(C, MtkCamCamsv, B + SV_FBC_CTL1, 0);
    if (S == MtkCamOk) S = Wr(C, MtkCamCamsv, B + SV_CLK_EN, 0x8005u);
    if (S == MtkCamOk) S = Wr(C, MtkCamCamsv, B + SV_MODULE_EN, SV_EN_TG | SV_EN_PAK | SV_EN_IMGO | SV_EN_DB);
    if (S == MtkCamOk) S = Rmw(C, MtkCamCamsv, B + SV_TG_SEN_MODE, 0, 1u);
    if (S == MtkCamOk) S = Rmw(C, MtkCamCamsv, B + SV_TG_VF_CON, 0, 1u);
    if (S != MtkCamOk) return Fail(C, S, 0);
    Stage(C, MtkCamStageFrame);
    return MtkCamOk;
}

MTK_CAM_STATUS MtkCamSocArm(MTK_CAM_SOC *C, uint32_t Address)
{
    if (!Ready(C) || !C->Streaming || !Address || (Address & 15u) ||
        (uint64_t)Address + (uint64_t)C->Stream.Stride * C->Stream.Height > 0x100000000ull) return MtkCamInvalid;
    return Wr(C, MtkCamCamsv, SvBase(C) + SV_IMGO_BASE, Address);
}

/* The CAMSV line is level triggered and exclusive. Streaming is the only
 * proof that the CAMSV is clocked; Stop masks and acknowledges the interrupt
 * before it clears Streaming, then fences this routine. Any status read is an
 * acknowledged interrupt, even a bit with no event (VS1, bit 0). */
uint32_t MtkCamSocInterrupt(MTK_CAM_SOC *C)
{
    uint32_t V = 0, Out = MTK_CAM_IRQ_CLAIMED;
    if (!Ready(C) || !C->Streaming) return 0;
    if (C->Io.Read(C->Io.Context, MtkCamCamsv, SvBase(C) + SV_INT_STATUS, &V) || V == 0xFFFFFFFFu) {
        /* The status is unknown, so nothing was acknowledged: stop the
         * source. The error reaches the stream through the DPC. */
        (void)C->Io.Write(C->Io.Context, MtkCamCamsv, SvBase(C) + SV_INT_EN, 0);
        return MTK_CAM_IRQ_CLAIMED | MTK_CAM_IRQ_ERROR;
    }
    C->CamsvStatus = V;
    if (!V) return 0;
    if (V & SV_INT_SOF) Out |= MTK_CAM_IRQ_SOF;
    if (V & SV_INT_DONE) Out |= MTK_CAM_IRQ_DONE;
    if (V & SV_INT_ERROR) Out |= MTK_CAM_IRQ_ERROR;
    if (V & SV_INT_OVERRUN) Out |= MTK_CAM_IRQ_OVERRUN;
    return Out;
}

MTK_CAM_STATUS MtkCamSocStop(MTK_CAM_SOC *C)
{
    const MTK_CAM_STREAM *T = &C->Stream; unsigned B, Sen, Half[2], Halfs, I; MTK_CAM_STATUS S, First = MtkCamOk;
    if (!Ready(C)) return MtkCamInvalid;
    if (C->Stream.Route.Port == 0xFF) return MtkCamOk;
    if (!C->Powered) return MtkCamInvalid;
    Stage(C, MtkCamStageStop);
#define KEEP(X) do { S = (X); if (S != MtkCamOk && First == MtkCamOk) First = Fail(C, S, 0); } while (0)
    if (C->Streaming) {
        B = SvBase(C);
        KEEP(Rmw(C, MtkCamCamsv, B + SV_TG_VF_CON, 1u, 0));
        /* The TG finishes the current frame and returns to idle (CS 0 or 1). */
        {
            uint32_t V = 0; unsigned Waited = 0;
            for (;;) {
                S = Rd(C, MtkCamCamsv, B + SV_TG_INTER_ST, &V);
                if (S != MtkCamOk) { KEEP(S); break; }
                if (((V >> 8) & 0x3Fu) <= 1u) break;
                if (Waited >= 100000u) { KEEP(MtkCamTimeout); break; }
                C->Io.DelayUs(C->Io.Context, 100); Waited += 100;
            }
        }
        KEEP(Wr(C, MtkCamCamsv, B + SV_INT_EN, 0));
        {
            /* Acknowledge what latched before the mask (read clears). */
            uint32_t V = 0;
            KEEP(Rd(C, MtkCamCamsv, B + SV_INT_STATUS, &V));
        }
        KEEP(CamsvReset(C));
        Stage(C, MtkCamStageStop);
        KEEP(Rmw(C, MtkCamCamsv, B + SV_TG_SEN_MODE, 1u, 0));
        KEEP(Wr(C, MtkCamCamsv, B + SV_MODULE_EN, 0));
        /* Until CAMSV has stopped and acknowledged reset, its armed DMA
         * address still belongs to the capture engine. Retain the route
         * and let another stop attempt use the same registers. */
        if (First != MtkCamOk) return First;
        C->Streaming = 0;
        /* No interrupt routine may still be reading the CAMSV once the
         * caller gates its clocks or powers the domain off. */
        if (C->Io.Fence) C->Io.Fence(C->Io.Context);
    }
    Sen = MtkCamSocSeninf(&T->Route); Halves(&T->Route, Half, &Halfs);
    KEEP(Rmw(C, MtkCamSeninf, CAM_MUX_EN, 1u << T->CamMux, 0));
    KEEP(Rmw(C, MtkCamSeninf, Sen * 0x1000u + MUX_CTRL_0, 1u, 0));
    KEEP(Wr(C, MtkCamSeninf, Sen * 0x1000u + CSI2_EN, 0));
    for (I = 0; I < Halfs; I++) KEEP(PhyOff(C, Half[I]));
    KEEP(Rmw(C, MtkCamSeninf, Sen * 0x1000u + CSI2_CTRL, 1u, 0));
    KEEP(Rmw(C, MtkCamSeninf, Sen * 0x1000u + SENINF_CTRL, 1u, 0));
    KEEP(Rmw(C, MtkCamSeninf, TOP_PHY_CTRL + 4u * T->Route.Port, 1u, 0));
#undef KEEP
    if (First == MtkCamOk) C->Stream.Route.Port = 0xFF;
    return First;
}

/* Lease registers first, then camera blocks (read only while powered). The
 * CAMSV interrupt status is read-to-clear and is not in the list. */
const MTK_CAM_SNAPSHOT_ENTRY MtkCamSocSnapshotList[MTK_CAM_SNAPSHOT_ENTRIES] = {
    {1, MtkCamLeaseSpm, PWR_STATUS}, {1, MtkCamLeaseSpm, PWR_STATUS_2ND}, {1, MtkCamLeaseSpm, CAM_PWR_CON},
    {1, MtkCamLeaseInfra, PROT_STA}, {1, MtkCamLeaseTopckgen, 0x030}, {1, MtkCamLeaseTopckgen, 0x050},
    {1, MtkCamLeaseTopckgen, 0x060}, {1, MtkCamLeaseTopckgen, 0x0B0}, {1, MtkCamLeaseTopckgen, 0x0C0},
    {0, MtkCamCamsys, 0x000}, {0, MtkCamLarb, 0x000}, {0, MtkCamLarb, LARB_NONSEC_CON + 4u * LARB_CAMSV_PORT},
    {0, MtkCamSeninf, TOP_MUX_CTRL}, {0, MtkCamSeninf, TOP_MUX_CTRL + 4}, {0, MtkCamSeninf, TOP_PHY_CTRL},
    {0, MtkCamSeninf, TOP_PHY_CTRL + 4}, {0, MtkCamSeninf, TOP_PHY_CTRL + 8},
    {0, MtkCamSeninf, CAM_MUX_CTRL + 4}, {0, MtkCamSeninf, CAM_MUX_CTRL + 8}, {0, MtkCamSeninf, CAM_MUX_EN},
    {0, MtkCamSeninf, CAM_MUX_IRQ_STATUS}, {0, MtkCamSeninf, CAM_MUX_CHK_CTL_0 + 8 + 0x50},
    {0, MtkCamSeninf, CSI2_IRQ_STATUS}, {0, MtkCamSeninf, CSI2_PACKET_COUNT}, {0, MtkCamSeninf, CSI2_LAST_PACKET},
    {0, MtkCamSeninf, 0x2000 + CSI2_IRQ_STATUS}, {0, MtkCamSeninf, 0x2000 + CSI2_PACKET_COUNT},
    {0, MtkCamSeninf, 0x2000 + CSI2_LAST_PACKET}, {0, MtkCamSeninf, 0x4000 + CSI2_IRQ_STATUS},
    {0, MtkCamSeninf, 0x4000 + CSI2_PACKET_COUNT}, {0, MtkCamSeninf, MUX_SIZE},
    {0, MtkCamSeninf, 0x2000 + MUX_SIZE}, {0, MtkCamPhy, ANA_0}, {0, MtkCamPhy, 0x4000 + ANA_0},
    {0, MtkCamCamsv, SV_MODULE_EN}, {0, MtkCamCamsv, SV_TG_INTER_ST}, {0, MtkCamCamsv, SV_TG_FRMSIZE_ST},
    {0, MtkCamCamsv, SV_TG_TIME_STAMP}, {0, MtkCamCamsv, SV_IMGO_BASE}, {0, MtkCamCamsv, SV_FBC_CTL2}
};

unsigned MtkCamSocSnapshot(MTK_CAM_SOC *C, uint32_t *Values, unsigned Count)
{
    unsigned I, Done = 0;
    if (!Ready(C) || !Values) return 0;
    for (I = 0; I < Count && I < MTK_CAM_SNAPSHOT_ENTRIES; I++) {
        const MTK_CAM_SNAPSHOT_ENTRY *E = &MtkCamSocSnapshotList[I]; uint32_t V = 0xFFFFFFFFu;
        if (E->Lease) { if (C->Io.LeaseRead(C->Io.Context, E->Region, E->Offset, &V)) V = 0xFFFFFFFFu; }
        else if (C->Powered) { if (C->Io.Read(C->Io.Context, E->Region, E->Offset, &V)) V = 0xFFFFFFFFu; }
        else V = 0;
        Values[I] = V; Done++;
    }
    return Done;
}
