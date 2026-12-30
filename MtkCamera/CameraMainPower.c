/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "CameraMainPower.h"

/* MT6789 scpsys CAM_RAWA/B and the stock mtk-smi domain callbacks.
 * RAWA uses common1 port 2; RAWB uses common0 port 3. */
#define SPM_STATUS 0x16Cu
#define SPM_STATUS_2ND 0x170u
#define SPM_CAM_ON (1u << 23)
#define SPM_RAWA_CONTROL 0x360u
#define SPM_RAWA_ON (1u << 24)
#define SPM_RESET_B (1u << 0)
#define SPM_ISOLATED (1u << 1)
#define SPM_POWER_ON (1u << 2)
#define SPM_POWER_ON_2ND (1u << 3)
#define SPM_CLOCK_DISABLED (1u << 4)
#define SPM_SRAM_PD (1u << 8)
#define SPM_SRAM_PD_ACK (1u << 12)
#define RAW_CLOCK_STATUS 0x000u
#define RAW_CLOCK_SET 0x004u
#define RAW_CLOCK_CLEAR 0x008u
#define RAW_CLOCK_RESET 0x00Cu
#define RAW_CLOCKS 0x7u
#define SMI_CLAMP_STATUS 0x3C0u
#define SMI_CLAMP_SET 0x3C4u
#define SMI_CLAMP_CLEAR 0x3C8u
#define SMI_LARB_MMU_MASK 0xFF01u
#define SMI_LARB_BANK2_MMU 0xAA01u
#define RAW_POLL_STEP_US 10u
#define RAW_POLL_TIMEOUT_US 1000000u

typedef struct {
    uint32_t Control;
    uint32_t StatusMask;
    uint32_t ClampMask;
} RAW_DOMAIN;

static const RAW_DOMAIN Domains[] = {
    [MtkCamMainA] = {SPM_RAWA_CONTROL, SPM_RAWA_ON, 1u << 2},
    [MtkCamMainB] = {SPM_RAWA_CONTROL + 4u, SPM_RAWA_ON << 1, 1u << 3}
};

/* LARB16/17 descriptors in mt6789-larb-port.h and SMI_LARB_NONSEC_CON
 * in mtk-smi.c. Port 1 is RRZO and remains untouched by IMGO-only capture. */
static const uint32_t DmaPort[] = {0x380u, 0x388u};

static MTK_CAM_STATUS Read(const MTK_CAM_MAIN_POWER *Power, MTK_CAM_MAIN_POWER_REGION Region,
    uint32_t Offset, uint32_t *Value)
{
    return Power->Io.Read(Power->Io.Context, Region, Offset, Value) || *Value == UINT32_MAX ?
        MtkCamIoError : MtkCamOk;
}

static MTK_CAM_STATUS Write(const MTK_CAM_MAIN_POWER *Power, MTK_CAM_MAIN_POWER_REGION Region,
    uint32_t Offset, uint32_t Value)
{
    return Power->Io.Write(Power->Io.Context, Region, Offset, Value) ? MtkCamIoError : MtkCamOk;
}

static MTK_CAM_STATUS WaitFor(const MTK_CAM_MAIN_POWER *Power, MTK_CAM_MAIN_POWER_REGION Region,
    uint32_t Offset, uint32_t Mask, uint32_t Expected)
{
    for (unsigned Wait = 0; ; Wait += RAW_POLL_STEP_US) {
        uint32_t Value;
        MTK_CAM_STATUS Status = Read(Power, Region, Offset, &Value);
        if (Status != MtkCamOk) return Status;
        if ((Value & Mask) == Expected) return MtkCamOk;
        if (Wait >= RAW_POLL_TIMEOUT_US) return MtkCamTimeout;
        Power->Io.DelayUs(Power->Io.Context, RAW_POLL_STEP_US);
    }
}

static MTK_CAM_STATUS SetDomain(const MTK_CAM_MAIN_POWER *Power, uint32_t Clear, uint32_t Set)
{
    uint32_t Control;
    MTK_CAM_STATUS Status = Read(Power, MtkCamMainSpm, Domains[Power->Engine].Control, &Control);
    if (Status != MtkCamOk) return Status;
    return Power->Io.WriteDomain(Power->Io.Context, Power->Engine, (Control & ~Clear) | Set) ?
        MtkCamIoError : MtkCamOk;
}

static MTK_CAM_STATUS SetClamp(const MTK_CAM_MAIN_POWER *Power, int Clamp)
{
    uint32_t Mask = Domains[Power->Engine].ClampMask;
    MTK_CAM_STATUS Status = Write(Power, MtkCamMainSmiCommon, Clamp ? SMI_CLAMP_SET : SMI_CLAMP_CLEAR, Mask);
    if (Status != MtkCamOk) return Status;
    return WaitFor(Power, MtkCamMainSmiCommon, SMI_CLAMP_STATUS, Mask, Clamp ? Mask : 0);
}

MTK_CAM_STATUS MtkCamMainPowerInitialize(MTK_CAM_MAIN_POWER *Power, MTK_CAM_MAIN_ENGINE Engine,
    const MTK_CAM_MAIN_POWER_IO *Io)
{
    if (!Power || (Engine != MtkCamMainA && Engine != MtkCamMainB) ||
        !Io || !Io->Read || !Io->Write || !Io->WriteDomain || !Io->DelayUs)
        return MtkCamInvalid;
    *Power = (MTK_CAM_MAIN_POWER){.Io = *Io, .Engine = Engine};
    return MtkCamOk;
}

static MTK_CAM_STATUS EnableDomain(MTK_CAM_MAIN_POWER *Power)
{
    const RAW_DOMAIN *Domain = &Domains[Power->Engine];
    MTK_CAM_STATUS Status = SetDomain(Power, 0, SPM_POWER_ON);
    if (Status == MtkCamOk)
        Status = WaitFor(Power, MtkCamMainSpm, SPM_STATUS, Domain->StatusMask, Domain->StatusMask);
    if (Status != MtkCamOk) return Status;
    Power->Io.DelayUs(Power->Io.Context, 50);
    Status = SetDomain(Power, 0, SPM_POWER_ON_2ND);
    if (Status == MtkCamOk)
        Status = WaitFor(Power, MtkCamMainSpm, SPM_STATUS_2ND, Domain->StatusMask, Domain->StatusMask);
    if (Status == MtkCamOk) Status = SetDomain(Power, SPM_CLOCK_DISABLED, 0);
    if (Status == MtkCamOk) Status = SetDomain(Power, SPM_ISOLATED, 0);
    if (Status == MtkCamOk) Status = SetDomain(Power, 0, SPM_RESET_B);
    if (Status != MtkCamOk) return Status;

    Power->ClockTouched = 1;
    Status = Write(Power, MtkCamMainRawClock, RAW_CLOCK_CLEAR, RAW_CLOCKS);
    if (Status == MtkCamOk) Status = WaitFor(Power, MtkCamMainRawClock, RAW_CLOCK_STATUS, RAW_CLOCKS, 0);
    if (Status == MtkCamOk) Status = SetDomain(Power, SPM_SRAM_PD, 0);
    if (Status == MtkCamOk) Status = WaitFor(Power, MtkCamMainSpm, Domain->Control, SPM_SRAM_PD_ACK, 0);
    if (Status == MtkCamOk) Status = Write(Power, MtkCamMainRawClock, RAW_CLOCK_RESET, 1);
    if (Status == MtkCamOk) Status = Write(Power, MtkCamMainRawClock, RAW_CLOCK_RESET, 0);
    if (Status == MtkCamOk) Status = WaitFor(Power, MtkCamMainRawClock, RAW_CLOCK_RESET, 1, 0);
    if (Status == MtkCamOk) Status = SetClamp(Power, 0);
    return Status;
}

MTK_CAM_STATUS MtkCamMainPowerOn(MTK_CAM_MAIN_POWER *Power)
{
    uint32_t Status1, Status2, Control;
    if (!Power || !Power->Io.Read || Power->Owned) return MtkCamInvalid;
    const RAW_DOMAIN *Domain = &Domains[Power->Engine];
    if (Read(Power, MtkCamMainSpm, SPM_STATUS, &Status1) != MtkCamOk ||
        Read(Power, MtkCamMainSpm, SPM_STATUS_2ND, &Status2) != MtkCamOk ||
        Read(Power, MtkCamMainSpm, Domain->Control, &Control) != MtkCamOk)
        return MtkCamIoError;
    if (!(Status1 & Status2 & SPM_CAM_ON) || ((Status1 | Status2) & Domain->StatusMask) ||
        (Control & (SPM_POWER_ON | SPM_POWER_ON_2ND)))
        return MtkCamInvalid;

    MTK_CAM_STATUS Status = SetClamp(Power, 1);
    if (Status != MtkCamOk) return Status;
    Power->Owned = 1;
    Status = EnableDomain(Power);
    if (Status == MtkCamOk) Power->Online = 1;
    else (void)MtkCamMainPowerOff(Power, 1);
    return Status;
}

MTK_CAM_STATUS MtkCamMainRouteDma(MTK_CAM_MAIN_POWER *Power)
{
    if (!Power || !Power->Online || !Power->Owned || Power->PortsModified)
        return MtkCamInvalid;
    for (unsigned I = 0; I < sizeof(DmaPort) / sizeof(DmaPort[0]); ++I) {
        uint32_t Old, Readback;
        MTK_CAM_STATUS Status = Read(Power, MtkCamMainLarb, DmaPort[I], &Old);
        if (Status != MtkCamOk) return Status;
        Power->OriginalPorts[I] = Old & SMI_LARB_MMU_MASK;
        Power->PortsModified |= (uint8_t)(1u << I);
        uint32_t New = (Old & ~SMI_LARB_MMU_MASK) | SMI_LARB_BANK2_MMU;
        if (Write(Power, MtkCamMainLarb, DmaPort[I], New) != MtkCamOk ||
            Read(Power, MtkCamMainLarb, DmaPort[I], &Readback) != MtkCamOk ||
            (Readback & SMI_LARB_MMU_MASK) != SMI_LARB_BANK2_MMU)
            return MtkCamIoError;
    }
    return MtkCamOk;
}

static MTK_CAM_STATUS RestorePorts(MTK_CAM_MAIN_POWER *Power)
{
    for (unsigned I = 0; I < sizeof(DmaPort) / sizeof(DmaPort[0]); ++I) {
        if (!(Power->PortsModified & (1u << I))) continue;
        uint32_t Old, Readback;
        if (Read(Power, MtkCamMainLarb, DmaPort[I], &Old) != MtkCamOk ||
            Write(Power, MtkCamMainLarb, DmaPort[I], (Old & ~SMI_LARB_MMU_MASK) |
                  Power->OriginalPorts[I]) != MtkCamOk ||
            Read(Power, MtkCamMainLarb, DmaPort[I], &Readback) != MtkCamOk ||
            (Readback & SMI_LARB_MMU_MASK) != Power->OriginalPorts[I])
            return MtkCamIoError;
        Power->PortsModified &= (uint8_t)~(1u << I);
    }
    return MtkCamOk;
}

MTK_CAM_STATUS MtkCamMainPowerOff(MTK_CAM_MAIN_POWER *Power, int DmaRetired)
{
    if (!Power || !Power->Io.Read || !DmaRetired) return MtkCamInvalid;
    if (!Power->Owned) return MtkCamOk;
    const RAW_DOMAIN *Domain = &Domains[Power->Engine];
    MTK_CAM_STATUS Status = SetClamp(Power, 1);
    if (Status != MtkCamOk) return Status;
    Power->Online = 0;
    Status = RestorePorts(Power);
    if (Status != MtkCamOk) return Status;

    if (Power->ClockTouched) {
        Status = SetDomain(Power, 0, SPM_SRAM_PD);
        if (Status == MtkCamOk)
            Status = WaitFor(Power, MtkCamMainSpm, Domain->Control, SPM_SRAM_PD_ACK, SPM_SRAM_PD_ACK);
        if (Status == MtkCamOk) Status = Write(Power, MtkCamMainRawClock, RAW_CLOCK_SET, RAW_CLOCKS);
        if (Status == MtkCamOk)
            Status = WaitFor(Power, MtkCamMainRawClock, RAW_CLOCK_STATUS, RAW_CLOCKS, RAW_CLOCKS);
        if (Status != MtkCamOk) return Status;
        Power->ClockTouched = 0;
    }
    Status = SetDomain(Power, 0, SPM_ISOLATED);
    if (Status == MtkCamOk) Status = SetDomain(Power, SPM_RESET_B, 0);
    if (Status == MtkCamOk) Status = SetDomain(Power, 0, SPM_CLOCK_DISABLED);
    if (Status == MtkCamOk) Status = SetDomain(Power, SPM_POWER_ON, 0);
    if (Status == MtkCamOk) Status = WaitFor(Power, MtkCamMainSpm, SPM_STATUS, Domain->StatusMask, 0);
    if (Status == MtkCamOk) Status = SetDomain(Power, SPM_POWER_ON_2ND, 0);
    if (Status == MtkCamOk) Status = WaitFor(Power, MtkCamMainSpm, SPM_STATUS_2ND, Domain->StatusMask, 0);
    if (Status == MtkCamOk) Power->Owned = 0;
    return Status;
}
